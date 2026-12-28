#include "config.h"
#include "CanvasQueue.h"

#if USE(SKIA) && USE(COORDINATED_GRAPHICS) && defined(METROSURF)

#include "ImageBufferSkiaAcceleratedBackend.h"

#include "FontRenderOptions.h"
#include "GLContext.h"
#include "GLFence.h"
#include "GraphicsContextSkia.h"
#include "IntRect.h"
#include "NativeImage.h"
#include "PixelBuffer.h"
#include "PixelBufferConversion.h"
#include "PlatformDisplay.h"
#include "ProcessCapabilities.h"
#include "SkiaRecordingResult.h"
#include "SkiaSwitchableCanvas.h"
#include "SkiaUtilities.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPixmap.h>
#include <skia/gpu/ganesh/GrBackendSurface.h>
#include <skia/gpu/ganesh/SkSurfaceGanesh.h>
#include <skia/utils/SkNWayCanvas.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/TZoneMallocInlines.h>

#include "BitmapTexture.h"
#include "CoordinatedPlatformLayerBufferNativeImage.h"
#include "CoordinatedPlatformLayerBufferRGB.h"
#include "CoordinatedPlatformLayerBufferSkiaImage.h"
#include "GraphicsLayerContentsDisplayDelegateCoordinated.h"
#include "TextureMapperFlags.h"
#include "CoordinatedPlatformLayer.h"
#include "Damage.h"
#include "TextureMapper.h"
#include "Timer.h"
#include "PhoneGraphics.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkBitmap.h>
#include <skia/core/SkPicture.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
#include <skia/gpu/ganesh/SkImageGanesh.h>
#include <skia/private/chromium/GrPromiseImageTexture.h>
#include <skia/private/chromium/SkImageChromium.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <GLES2/gl2.h>
#include <chrono>
#include <wtf/HashMap.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>

namespace WebCore {

enum CanvasStat { CanvasTextures, CanvasBytes, CanvasRecordingsPlayed, CanvasReadbacks, CanvasFailures };
static void count(CanvasStat, size_t = 1) { }

class CanvasSurface final : public ThreadSafeRefCounted<CanvasSurface> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(CanvasSurface);
public:
    static Ref<CanvasSurface> create(CanvasQueue& queue, const IntSize& size, sk_sp<SkColorSpace> colorSpace)
    {
        return adoptRef(*new CanvasSurface(queue, size, WTF::move(colorSpace)));
    }

    ~CanvasSurface()
    {
        m_queue->removeSurface(*this);
        auto gpuObjects = takeGPUObjects();
        if (gpuObjects.first || gpuObjects.second)
            m_queue->releaseGPUObjects(WTF::move(gpuObjects.first), WTF::move(gpuObjects.second));
    }

    const IntSize& size() const LIFETIME_BOUND { return m_size; }
    const sk_sp<SkColorSpace>& colorSpace() const LIFETIME_BOUND { return m_colorSpace; }

    SkSurface* ensureSurface(GrDirectContext& grContext)
    {
        if (m_surface)
            return m_surface.get();
        auto imageInfo = SkImageInfo::Make(m_size.width(), m_size.height(), kRGBA_8888_SkColorType, kPremul_SkAlphaType, m_colorSpace);
        auto properties = FontRenderOptions::singleton().createSurfaceProps();
        auto make = [&] {
            return SkSurfaces::RenderTarget(&grContext, skgpu::Budgeted::kNo, imageInfo, 0, kTopLeft_GrSurfaceOrigin, &properties);
        };
        m_surface = make();
        if (!m_surface) {
            grContext.flushAndSubmit(GrSyncCpu::kYes);
            grContext.purgeUnlockedResources(GrPurgeResourceOptions::kAllResources);
            m_surface = make();
        }
        if (!m_surface) {
            count(CanvasFailures);
            return nullptr;
        }
        count(CanvasTextures);
        count(CanvasBytes, byteSize());
        return m_surface.get();
    }

    const sk_sp<SkImage>& displayedImage() const LIFETIME_BOUND { return m_displayedImage; }
    void forgetDisplayedImage() { m_displayedImage = nullptr; }
    void updateDisplayedImage(SkSurface& surface) { m_displayedImage = surface.makeImageSnapshot(); }

    std::pair<sk_sp<SkSurface>, sk_sp<SkImage>> takeGPUObjects()
    {
        if (m_surface) {
            count(CanvasTextures, -1);
            count(CanvasBytes, -byteSize());
        }
        return { std::exchange(m_surface, nullptr), std::exchange(m_displayedImage, nullptr) };
    }

private:
    CanvasSurface(CanvasQueue& queue, const IntSize& size, sk_sp<SkColorSpace>&& colorSpace)
        : m_queue(queue)
        , m_size(size)
        , m_colorSpace(WTF::move(colorSpace))
    {
        m_queue->addSurface(*this);
    }

    size_t byteSize() const { return static_cast<size_t>(m_size.width()) * m_size.height() * 4; }

    const Ref<CanvasQueue> m_queue;
    const IntSize m_size;
    const sk_sp<SkColorSpace> m_colorSpace;
    sk_sp<SkSurface> m_surface;
    sk_sp<SkImage> m_displayedImage;
};

class CanvasSnapshot final : public ThreadSafeRefCounted<CanvasSnapshot> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(CanvasSnapshot);
public:
    static Ref<CanvasSnapshot> create(CanvasQueue& queue) { return adoptRef(*new CanvasSnapshot(queue)); }

    ~CanvasSnapshot()
    {
        if (m_image)
            m_queue->releaseGPUObjects(nullptr, WTF::move(m_image));
    }

    void take(GrDirectContext& grContext, SkSurface& surface)
    {
        m_image = surface.makeImageSnapshot();
        grContext.flushAndSubmit(GrSyncCpu::kNo);
    }

    sk_sp<SkImage> createImageForRecording(const CanvasSurface& surface)
    {
        const auto& proxy = m_queue->threadSafeGrContext();
        ref();
        return SkImages::PromiseTextureFrom(proxy, proxy->defaultBackendFormat(kRGBA_8888_SkColorType, GrRenderable::kYes),
            SkISize::Make(surface.size().width(), surface.size().height()), skgpu::Mipmapped::kNo, kTopLeft_GrSurfaceOrigin,
            kRGBA_8888_SkColorType, kPremul_SkAlphaType, surface.colorSpace(),
            +[](void* context) -> sk_sp<GrPromiseImageTexture> {
                auto& snapshot = *static_cast<CanvasSnapshot*>(context);
                GrBackendTexture texture;
                if (!snapshot.m_image || !SkImages::GetBackendTextureFromImage(snapshot.m_image.get(), &texture, false))
                    return nullptr;
                return GrPromiseImageTexture::Make(texture);
            },
            +[](void* context) {
                static_cast<CanvasSnapshot*>(context)->deref();
            }, this);
    }

private:
    explicit CanvasSnapshot(CanvasQueue& queue)
        : m_queue(queue)
    {
    }

    const Ref<CanvasQueue> m_queue;
    sk_sp<SkImage> m_image;
};

struct CanvasQueue::Command {
    RefPtr<CanvasSurface> surface;
    Work work;
    bool isDisplay { false };
    NeededByFrame neededByFrame { NeededByFrame::No };
    DrawsCanvases drawsCanvases { DrawsCanvases::No };
};

void CanvasQueue::addWaitingImages(const Images& images)
{
    Locker locker { m_lock };
    for (auto [identifier, bytes] : images) {
        auto& entry = m_waitingImages.add(identifier, std::pair { 0u, bytes }).iterator->value;
        if (!entry.first++)
            m_waitingImageBytes += bytes;
    }
}

void CanvasQueue::removeWaitingImages(const Images& images)
{
    Locker locker { m_lock };
    for (auto [identifier, bytes] : images) {
        auto entry = m_waitingImages.find(identifier);
        if (entry == m_waitingImages.end() || --entry->value.first)
            continue;
        m_waitingImageBytes -= entry->value.second;
        m_waitingImages.remove(entry);
    }
}

static thread_local CanvasQueue* s_compositorCanvasQueue;

Ref<CanvasQueue> CanvasQueue::create(WorkQueue& workQueue, sk_sp<GrContextThreadSafeProxy> threadSafeGrContext, int maxTextureSize, Function<void()>&& didReleaseTextures)
{
    Ref queue = adoptRef(*new CanvasQueue(workQueue, WTF::move(threadSafeGrContext), maxTextureSize, WTF::move(didReleaseTextures)));
    s_compositorCanvasQueue = queue.ptr();
    return queue;
}

CanvasQueue::CanvasQueue(WorkQueue& workQueue, sk_sp<GrContextThreadSafeProxy>&& threadSafeGrContext, int maxTextureSize, Function<void()>&& didReleaseTextures)
    : m_workQueue(workQueue)
    , m_threadSafeGrContext(WTF::move(threadSafeGrContext))
    , m_maxTextureSize(maxTextureSize)
    , m_didReleaseTextures(WTF::move(didReleaseTextures))
{
}

CanvasQueue::~CanvasQueue() = default;

void CanvasQueue::close()
{
    ASSERT(s_compositorCanvasQueue == this);
    Vector<Command> commands;
    Vector<std::pair<sk_sp<SkSurface>, sk_sp<SkImage>>> gpuObjects;
    {
        Locker locker { m_lock };
        m_closed = true;
        commands = std::exchange(m_commands, { });
        for (auto* surface : m_surfaces)
            gpuObjects.append(surface->takeGPUObjects());
    }
    m_didReleaseTextures = nullptr;
    commands.clear();
    gpuObjects.clear();
    s_compositorCanvasQueue = nullptr;
}

void CanvasQueue::addSurface(CanvasSurface& surface)
{
    Locker locker { m_lock };
    m_surfaces.add(&surface);
}

void CanvasQueue::removeSurface(CanvasSurface& surface)
{
    Locker locker { m_lock };
    m_surfaces.remove(&surface);
}

bool CanvasQueue::appendCommand(Command&& command)
{
    Locker locker { m_lock };
    if (m_closed)
        return false;
    m_commands.append(WTF::move(command));
    return true;
}

bool CanvasQueue::append(CanvasSurface& surface, Work&& work, NeededByFrame neededByFrame, DrawsCanvases drawsCanvases)
{
    return appendCommand({ &surface, WTF::move(work), false, neededByFrame, drawsCanvases });
}

bool CanvasQueue::appendDisplay(CanvasSurface& surface)
{
    return appendCommand({ &surface, nullptr, true, NeededByFrame::Yes, DrawsCanvases::No });
}

void CanvasQueue::requireForNextFrame()
{
    appendCommand({ nullptr, nullptr, false, NeededByFrame::Yes, DrawsCanvases::No });
}

bool CanvasQueue::appendAndWait(CanvasSurface& surface, Work&& work)
{
    ASSERT(s_compositorCanvasQueue != this);
    if (!append(surface, WTF::move(work)))
        return false;
    m_workQueue->dispatchSync([this] {
        play(Range::Everything);
    });
    return true;
}

void CanvasQueue::playSoon()
{
    static constexpr unsigned maximumEarlyPlaybacks = 3;
    if (m_earlyPlaybacks.load() >= maximumEarlyPlaybacks) {
        m_workQueue->dispatchSync([this] {
            play(Range::Everything);
        });
        return;
    }
    m_earlyPlaybacks++;
    m_workQueue->dispatch([protectedThis = Ref { *this }] {
        protectedThis->play(Range::Everything);
        protectedThis->m_earlyPlaybacks--;
    });
}

void CanvasQueue::releaseGPUObjects(sk_sp<SkSurface>&& surfaceToRelease, sk_sp<SkImage>&& imageToRelease)
{
    auto surface = WTF::move(surfaceToRelease);
    auto image = WTF::move(imageToRelease);
    if (s_compositorCanvasQueue != this) {
        {
            Locker locker { m_lock };
            if (m_closed)
                return;
        }
        m_workQueue->dispatch([protectedThis = Ref { *this }, surface = WTF::move(surface), image = WTF::move(image)]() mutable {
            protectedThis->releaseGPUObjects(WTF::move(surface), WTF::move(image));
        });
        return;
    }
    size_t bytes = surface ? static_cast<size_t>(surface->width()) * surface->height() * 4 : 0;
    image = nullptr;
    surface = nullptr;
    if (!bytes)
        return;
    g_releasedTileBytes += bytes;
    if (m_didReleaseTextures)
        m_didReleaseTextures();
}

void CanvasQueue::playForFrame()
{
    if (auto* queue = s_compositorCanvasQueue)
        queue->play(Range::ForFrame);
}

void CanvasQueue::play(Range range)
{
    Vector<Command> commands;
    {
        Locker locker { m_lock };
        size_t count = m_commands.size();
        if (range == Range::ForFrame) {
            while (count && m_commands[count - 1].neededByFrame == NeededByFrame::No)
                --count;
        }
        if (count == m_commands.size())
            commands = std::exchange(m_commands, { });
        else if (count) {
            commands.reserveInitialCapacity(count);
            for (size_t i = 0; i < count; ++i)
                commands.append(WTF::move(m_commands[i]));
            m_commands.removeAt(0, count);
        }
    }
    if (commands.isEmpty() || s_compositorCanvasQueue != this)
        return;

    auto& display = PlatformDisplay::sharedDisplay();
    auto* glContext = display.skiaGLContext();
    auto* grContext = display.skiaGrContext();
    if (!glContext || !grContext || !glContext->makeContextCurrent())
        return;

    static constexpr auto unusedResourceLifetime = std::chrono::milliseconds(250);
    phoneBeginSkiaGL(grContext);
    grContext->performDeferredCleanup(unusedResourceLifetime);
    for (auto& command : commands) {
        if (command.isDisplay)
            command.surface->forgetDisplayedImage();
    }
    for (auto& command : commands) {
        if (!command.surface)
            continue;
        if (auto* surface = command.surface->ensureSurface(*grContext)) {
            if (command.work)
                command.work(*grContext, *surface);
            if (command.isDisplay)
                command.surface->updateDisplayedImage(*surface);
        }
        command.work = nullptr;
        if (command.drawsCanvases == DrawsCanvases::Yes) {
            grContext->flushAndSubmit(GrSyncCpu::kNo);
            grContext->performDeferredCleanup(unusedResourceLifetime);
        }
    }
    grContext->flushAndSubmit(GrSyncCpu::kNo);
    commands.clear();
    phoneEndSkiaGL(grContext);
}

class CanvasLayerBuffer final : public CoordinatedPlatformLayerBuffer {
public:
    explicit CanvasLayerBuffer(Ref<CanvasSurface>&& surface)
        : CoordinatedPlatformLayerBuffer(Type::D3DShared, surface->size(), { TextureMapperFlags::ShouldBlend }, nullptr)
        , m_surface(WTF::move(surface))
    {
    }

private:
    void paintToTextureMapper(TextureMapper& textureMapper, const FloatRect& targetRect, const TransformationMatrix& modelViewMatrix, float opacity) final
    {
        const auto& image = m_surface->displayedImage();
        if (!image)
            return;
        auto textureID = SkiaUtilities::retrieveGLTextureID(*image);
        if (!textureID)
            return;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, *textureID);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        textureMapper.drawTexture(*textureID, m_flags, targetRect, modelViewMatrix, opacity);
    }

    const Ref<CanvasSurface> m_surface;
};

class PhoneCanvasBackend;

class CanvasDisplayDelegate final : public GraphicsLayerContentsDisplayDelegate {
public:
    static Ref<CanvasDisplayDelegate> create(PhoneCanvasBackend& backend, CanvasSurface& surface)
    {
        return adoptRef(*new CanvasDisplayDelegate(backend, surface));
    }

    PhoneCanvasBackend* backend() const { return m_backend; }
    void detachBackend() { m_backend = nullptr; }
    void setHasContents() { m_hasContents = true; }

private:
    CanvasDisplayDelegate(PhoneCanvasBackend& backend, CanvasSurface& surface)
        : m_backend(&backend)
        , m_surface(surface)
    {
    }

    void setDisplayBuffer(std::unique_ptr<CoordinatedPlatformLayerBuffer>&&) final { }

    bool display(CoordinatedPlatformLayer& layer, std::optional<Damage>&& dirtyRegion) final
    {
        assertIsHeld(layer.lock());
        if (!m_hasContents)
            return false;
        layer.setContentsBuffer(makeUnique<CanvasLayerBuffer>(m_surface.copyRef()), WTF::move(dirtyRegion));
        return true;
    }

    PhoneCanvasBackend* m_backend;
    const Ref<CanvasSurface> m_surface;
    bool m_hasContents { false };
};

class PhoneCanvasBackend final : public ImageBufferSkiaBackend {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(PhoneCanvasBackend);
public:
    PhoneCanvasBackend(const Parameters& parameters, CanvasQueue& queue)
        : ImageBufferSkiaBackend(parameters)
        , m_queue(queue)
        , m_surface(CanvasSurface::create(queue, parameters.backendSize, parameters.colorSpace.platformColorSpace()))
        , m_displayDelegate(CanvasDisplayDelegate::create(*this, m_surface))
        , m_releasePixelsTimer([this] { releasePixels(); })
    {
    }

    ~PhoneCanvasBackend()
    {
        m_displayDelegate->detachBackend();
        forgetDrawnCanvases();
        for (auto* canvas : m_canvasesDrawingThis)
            canvas->m_canvasesDrawn.remove(this);
        if (m_context) {
            contexts().remove(m_context.get());
            m_context->unwindStateStack();
        }
    }

    static constexpr RenderingMode renderingMode = RenderingMode::Accelerated;
    static size_t calculateMemoryCost(const Parameters& parameters) { return ImageBufferSkiaSurfaceBackend::calculateMemoryCost(parameters); }

    static PhoneCanvasBackend* fromContext(const GraphicsContext& context) { return contexts().get(&context); }

    CanvasQueue& queue() const { return m_queue; }

    void didDrawImage(const SkImage& image)
    {
        size_t bytes = static_cast<size_t>(image.width()) * image.height() * 4;
        static constexpr size_t smallestImageToCount = 64 * KB;
        if (bytes < smallestImageToCount)
            return;
        auto identifier = image.uniqueID();
        if (m_recordedImages.containsIf([&](auto& item) { return item.first == identifier; }))
            return;
        m_recordedImages.append({ identifier, bytes });
        m_recordedImageBytes += bytes;
    }

    RefPtr<NativeImage> imageForRecording(CanvasQueue::NeededByFrame neededByFrame)
    {
        submitRecording();
        if (!m_imageForRecording) {
            Ref snapshot = CanvasSnapshot::create(m_queue);
            bool appended = m_queue->append(m_surface, [snapshot](GrDirectContext& grContext, SkSurface& surface) {
                snapshot->take(grContext, surface);
            }, neededByFrame);
            if (!appended)
                return nullptr;
            m_imageForRecording = snapshot->createImageForRecording(m_surface);
        } else if (neededByFrame == CanvasQueue::NeededByFrame::Yes)
            m_queue->requireForNextFrame();
        if (!m_imageForRecording)
            return nullptr;
        return NativeImage::create(sk_sp<SkImage> { m_imageForRecording });
    }

    void willDrawCanvas(PhoneCanvasBackend& canvas)
    {
        m_recordingDrawsCanvases = true;
        if (&canvas != this) {
            m_canvasesDrawn.add(&canvas);
            canvas.m_canvasesDrawingThis.add(this);
        }
        willDraw();
    }

    RefPtr<NativeImage> createNativeImageReference() final
    {
        auto image = pixels();
        return image ? NativeImage::create(WTF::move(image)) : nullptr;
    }

private:
    struct WaitingImages {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(WaitingImages);
        WaitingImages(Ref<CanvasQueue>&& queue, CanvasQueue::Images&& images)
            : queue(WTF::move(queue))
            , images(WTF::move(images))
        {
            this->queue->addWaitingImages(this->images);
        }
        ~WaitingImages() { queue->removeWaitingImages(images); }

        const Ref<CanvasQueue> queue;
        const CanvasQueue::Images images;
    };

    static HashMap<const GraphicsContext*, PhoneCanvasBackend*>& contexts()
    {
        static NeverDestroyed<HashMap<const GraphicsContext*, PhoneCanvasBackend*>> contexts;
        return contexts;
    }

    GraphicsContext& context() final
    {
        if (!m_context) {
            m_canvas = makeUnique<SkiaSwitchableCanvas>(size());
            m_canvas->switchToCanvas(m_recorder.beginRecording(size().width(), size().height()));
            m_context = makeUnique<GraphicsContextSkia>(static_cast<SkCanvas&>(*m_canvas), RenderingMode::Accelerated, RenderingPurpose::Canvas);
            m_context->applyDeviceScaleFactor(resolutionScale());
            m_context->beginRecording(GraphicsContextSkia::RecordingMode::Canvas);
            contexts().add(m_context.get(), this);
        }
        static constexpr unsigned maximumContextUses = 4000;
        static constexpr size_t maximumImageBytes = 16 * MB;
        bool hasManyImages = m_recordedImageBytes && m_recordedImageBytes + m_queue->waitingImageBytes() >= maximumImageBytes;
        if ((++m_contextUses >= maximumContextUses || hasManyImages) && !m_context->isInTransparencyLayer()) {
            submitRecording();
            m_queue->playSoon();
        }
        willDraw();
        return *m_context;
    }

    void willDraw()
    {
        m_hasRecording = true;
        contentsWillChange();
    }

    void contentsWillChange()
    {
        if (!m_canvasesDrawingThis.isEmpty()) {
            for (auto* canvas : copyToVector(m_canvasesDrawingThis)) {
                if (!canvas->m_context->isInTransparencyLayer())
                    canvas->submitRecording();
            }
        }
        m_imageForRecording = nullptr;
        releasePixels();
        m_wasRead = false;
    }

    void forgetDrawnCanvases()
    {
        for (auto* canvas : m_canvasesDrawn)
            canvas->m_canvasesDrawingThis.remove(this);
        m_canvasesDrawn.clear();
    }

    void submitRecording()
    {
        m_contextUses = 0;
        if (!m_context || !std::exchange(m_hasRecording, false))
            return;

        m_context->endRecording();
        auto picture = m_recorder.finishRecordingAsPicture();
        auto* canvas = m_recorder.beginRecording(size().width(), size().height());
        m_canvas->switchToCanvas(canvas);
        m_context->replayStateOnCanvas(*canvas);
        m_context->beginRecording(GraphicsContextSkia::RecordingMode::Canvas);

        forgetDrawnCanvases();
        auto drawsCanvases = std::exchange(m_recordingDrawsCanvases, false) ? CanvasQueue::DrawsCanvases::Yes : CanvasQueue::DrawsCanvases::No;
        auto images = std::exchange(m_recordedImages, { });
        m_recordedImageBytes = 0;
        if (!picture)
            return;
        std::unique_ptr<WaitingImages> waitingImages;
        if (!images.isEmpty())
            waitingImages = makeUnique<WaitingImages>(m_queue.copyRef(), WTF::move(images));
        m_queue->append(m_surface, [waitingImages = WTF::move(waitingImages), picture = WTF::move(picture)](GrDirectContext&, SkSurface& surface) {
            auto* canvas = surface.getCanvas();
            int saveCount = canvas->save();
            picture->playback(canvas);
            canvas->restoreToCount(saveCount);
            count(CanvasRecordingsPlayed);
        }, CanvasQueue::NeededByFrame::No, drawsCanvases);
    }

    void prepareForDisplay() final
    {
        submitRecording();
        m_queuedPixelBytes = 0;
        if (m_queue->appendDisplay(m_surface))
            m_displayDelegate->setHasContents();
    }

    RefPtr<GraphicsLayerContentsDisplayDelegate> layerContentsDisplayDelegate() const final { return m_displayDelegate.ptr(); }

    bool readPixels(const SkPixmap& destination, int x, int y)
    {
        submitRecording();
        m_queuedPixelBytes = 0;
        bool read = false;
        m_queue->appendAndWait(m_surface, [&](GrDirectContext&, SkSurface& surface) {
            read = surface.readPixels(destination, x, y);
        });
        count(CanvasReadbacks);
        return read;
    }

    sk_sp<SkImage> pixels()
    {
        if (!m_pixels) {
            SkBitmap bitmap;
            if (!bitmap.tryAllocPixels(SkImageInfo::MakeN32Premul(size().width(), size().height(), colorSpace().platformColorSpace())))
                return nullptr;
            if (!readPixels(bitmap.pixmap(), 0, 0))
                bitmap.eraseColor(SK_ColorTRANSPARENT);
            bitmap.setImmutable();
            m_pixels = bitmap.asImage();
        }
        m_releasePixelsTimer.startOneShot(1_s);
        return m_pixels;
    }

    void releasePixels()
    {
        if (!m_pixels)
            return;
        m_releasePixelsTimer.stop();
        m_pixels = nullptr;
    }

    RefPtr<NativeImage> copyNativeImage() final { return createNativeImageReference(); }

    void getPixelBuffer(const IntRect& srcRect, PixelBuffer& destination) final
    {
        const IntRect backendRect { { }, size() };
        const auto sourceRectClipped = intersection(backendRect, srcRect);
        IntRect destinationRect { IntPoint::zero(), sourceRectClipped.size() };
        if (srcRect.x() < 0)
            destinationRect.setX(destinationRect.x() - srcRect.x());
        if (srcRect.y() < 0)
            destinationRect.setY(destinationRect.y() - srcRect.y());

        if (destination.size() != sourceRectClipped.size())
            destination.zeroFill();
        if (sourceRectClipped.isEmpty())
            return;

        const auto colorType = destination.format().pixelFormat == PixelFormat::RGBA8 ? kRGBA_8888_SkColorType : kBGRA_8888_SkColorType;
        const auto alphaType = destination.format().alphaFormat == AlphaPremultiplication::Premultiplied ? kPremul_SkAlphaType : kUnpremul_SkAlphaType;
        auto info = SkImageInfo::Make(destination.size().width(), destination.size().height(), colorType, alphaType, destination.format().colorSpace.platformColorSpace());
        SkPixmap pixmap(info, destination.bytes().data(), destination.size().width() * 4);
        SkPixmap target;
        if (!pixmap.extractSubset(&target, destinationRect)) [[unlikely]]
            return;

        if (std::exchange(m_wasRead, true)) {
            if (auto image = pixels(); image && image->readPixels(nullptr, target, sourceRectClipped.x(), sourceRectClipped.y()))
                return;
        }
        if (!readPixels(target, sourceRectClipped.x(), sourceRectClipped.y()))
            destination.zeroFill();
    }

    void putPixelBuffer(const PixelBufferSourceView& pixelBuffer, const IntRect& srcRect, const IntPoint& destPoint, AlphaPremultiplication destFormat) final
    {
        const IntRect backendRect { { }, size() };
        auto sourceRectClipped = intersection({ IntPoint::zero(), pixelBuffer.size() }, srcRect);
        auto destinationRect = sourceRectClipped;
        destinationRect.moveBy(destPoint);
        IntSize cutOff(std::max(0, -destinationRect.x()), std::max(0, -destinationRect.y()));
        destinationRect.intersect(backendRect);
        if (destinationRect.isEmpty())
            return;
        sourceRectClipped.move(cutOff);
        sourceRectClipped.setSize(destinationRect.size());

        const auto colorType = pixelBuffer.format().pixelFormat == PixelFormat::RGBA8 ? kRGBA_8888_SkColorType : kBGRA_8888_SkColorType;
        const auto alphaType = pixelBuffer.format().alphaFormat == AlphaPremultiplication::Premultiplied ? kPremul_SkAlphaType : kUnpremul_SkAlphaType;
        auto sourceInfo = SkImageInfo::Make(pixelBuffer.size().width(), pixelBuffer.size().height(), colorType, alphaType, pixelBuffer.format().colorSpace.platformColorSpace());
        SkPixmap sourcePixmap(sourceInfo, pixelBuffer.bytes().data(), pixelBuffer.size().width() * 4);
        SkPixmap source;
        if (!sourcePixmap.extractSubset(&source, sourceRectClipped)) [[unlikely]]
            return;

        const auto storedAlphaType = destFormat == AlphaPremultiplication::Premultiplied ? kPremul_SkAlphaType : kUnpremul_SkAlphaType;
        SkBitmap converted;
        if (!converted.tryAllocPixels(SkImageInfo::Make(source.dimensions(), kRGBA_8888_SkColorType, storedAlphaType, colorSpace().platformColorSpace())))
            return;
        if (!source.readPixels(converted.pixmap()))
            return;
        converted.setAlphaType(kPremul_SkAlphaType);
        converted.setImmutable();

        submitRecording();
        contentsWillChange();
        m_queuedPixelBytes += converted.computeByteSize();
        m_queue->append(m_surface, [converted = WTF::move(converted), destinationRect](GrDirectContext&, SkSurface& surface) {
            surface.writePixels(converted.pixmap(), destinationRect.x(), destinationRect.y());
        });
        static constexpr size_t maximumQueuedPixelBytes = 4 * MB;
        if (m_queuedPixelBytes >= maximumQueuedPixelBytes) {
            m_queuedPixelBytes = 0;
            m_queue->playSoon();
        }
    }

    unsigned bytesPerRow() const final { return size().width() * 4; }
    bool canMapBackingStore() const final { return true; }

    const Ref<CanvasQueue> m_queue;
    const Ref<CanvasSurface> m_surface;
    const Ref<CanvasDisplayDelegate> m_displayDelegate;

    SkPictureRecorder m_recorder;
    std::unique_ptr<SkiaSwitchableCanvas> m_canvas;
    std::unique_ptr<GraphicsContextSkia> m_context;
    unsigned m_contextUses { 0 };
    bool m_hasRecording { false };
    bool m_recordingDrawsCanvases { false };
    size_t m_queuedPixelBytes { 0 };
    CanvasQueue::Images m_recordedImages;
    size_t m_recordedImageBytes { 0 };

    HashSet<PhoneCanvasBackend*> m_canvasesDrawn;
    HashSet<PhoneCanvasBackend*> m_canvasesDrawingThis;

    sk_sp<SkImage> m_imageForRecording;
    sk_sp<SkImage> m_pixels;
    bool m_wasRead { false };
    Timer m_releasePixelsTimer;
};

void phoneDidDrawImage(const GraphicsContext& context, const SkImage& image)
{
    if (!isMainThread())
        return;
    if (auto* canvas = PhoneCanvasBackend::fromContext(context))
        canvas->didDrawImage(image);
}

RefPtr<ImageBuffer> CanvasQueue::createImageBuffer(const FloatSize& size, RenderingPurpose purpose, float resolutionScale, const DestinationColorSpace& colorSpace, ImageBufferFormat format)
{
    if (!isMainThread())
        return nullptr;
    {
        Locker locker { m_lock };
        if (m_closed)
            return nullptr;
    }
    auto parameters = ImageBuffer::backendParameters({ size, resolutionScale, colorSpace, format, purpose });
    auto backendSize = ImageBufferSkiaSurfaceBackend::calculateSafeBackendSize(parameters);
    if (backendSize.isEmpty() || backendSize.width() > m_maxTextureSize || backendSize.height() > m_maxTextureSize)
        return nullptr;
    std::unique_ptr<ImageBufferBackend> backend = makeUnique<PhoneCanvasBackend>(parameters, *this);
    return ImageBuffer::create<PhoneCanvasBackend>(size, ImageBufferCreationContext { }, WTF::move(backend));
}

RefPtr<NativeImage> canvasImageForDrawing(GraphicsContext& destination, ImageBuffer& source)
{
    if (source.renderingMode() != RenderingMode::Accelerated || !isMainThread())
        return nullptr;
    RefPtr delegate = source.layerContentsDisplayDelegate();
    auto* canvas = delegate ? static_cast<CanvasDisplayDelegate&>(*delegate).backend() : nullptr;
    if (!canvas)
        return nullptr;

    if (auto* destinationCanvas = PhoneCanvasBackend::fromContext(destination); destinationCanvas && &destinationCanvas->queue() == &canvas->queue()) {
        auto image = canvas->imageForRecording(CanvasQueue::NeededByFrame::No);
        destinationCanvas->willDrawCanvas(*canvas);
        return image;
    }
    if (destination.hasPlatformContext() && static_cast<GraphicsContextSkia&>(destination).tileGrContext() == canvas->queue().threadSafeGrContext().get())
        return canvas->imageForRecording(CanvasQueue::NeededByFrame::Yes);
    return canvas->createNativeImageReference();
}

}

#endif
