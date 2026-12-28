
#pragma once

#if USE(SKIA) && USE(COORDINATED_GRAPHICS) && defined(METROSURF)

#include <atomic>
#include <wtf/Function.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/RefPtr.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>
#include <wtf/WorkQueue.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkImage.h>
#include <skia/core/SkSurface.h>
#include <skia/gpu/ganesh/GrContextThreadSafeProxy.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

class GrDirectContext;

namespace WebCore {

class DestinationColorSpace;
class FloatSize;
class GraphicsContext;
class ImageBuffer;
class NativeImage;
class CanvasSurface;
enum class RenderingPurpose : uint8_t;
struct ImageBufferFormat;

class CanvasQueue final : public ThreadSafeRefCounted<CanvasQueue> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(CanvasQueue);
public:
    WEBCORE_EXPORT static Ref<CanvasQueue> create(WorkQueue&, sk_sp<GrContextThreadSafeProxy>, int maxTextureSize, Function<void()>&& didReleaseTextures);
    WEBCORE_EXPORT ~CanvasQueue();

    WEBCORE_EXPORT void close();

    WEBCORE_EXPORT RefPtr<ImageBuffer> createImageBuffer(const FloatSize&, RenderingPurpose, float resolutionScale, const DestinationColorSpace&, ImageBufferFormat);

    using Work = Function<void(GrDirectContext&, SkSurface&)>;
    enum class NeededByFrame : bool { No, Yes };
    enum class DrawsCanvases : bool { No, Yes };

    bool append(CanvasSurface&, Work&&, NeededByFrame = NeededByFrame::No, DrawsCanvases = DrawsCanvases::No);
    bool appendDisplay(CanvasSurface&);
    bool appendAndWait(CanvasSurface&, Work&&);

    using Images = Vector<std::pair<uint32_t, size_t>>;
    void addWaitingImages(const Images&);
    void removeWaitingImages(const Images&);
    size_t waitingImageBytes() const { return m_waitingImageBytes; }

    void playSoon();
    void requireForNextFrame();

    void releaseGPUObjects(sk_sp<SkSurface>&&, sk_sp<SkImage>&&);

    void addSurface(CanvasSurface&);
    void removeSurface(CanvasSurface&);

    const sk_sp<GrContextThreadSafeProxy>& threadSafeGrContext() const { return m_threadSafeGrContext; }

    static void playForFrame();

private:
    struct Command;
    enum class Range : bool { ForFrame, Everything };

    CanvasQueue(WorkQueue&, sk_sp<GrContextThreadSafeProxy>&&, int maxTextureSize, Function<void()>&&);

    bool appendCommand(Command&&);
    void play(Range);

    const Ref<WorkQueue> m_workQueue;
    const sk_sp<GrContextThreadSafeProxy> m_threadSafeGrContext;
    const int m_maxTextureSize;
    std::atomic<unsigned> m_earlyPlaybacks { 0 };

    Lock m_lock;
    bool m_closed WTF_GUARDED_BY_LOCK(m_lock) { false };
    Vector<Command> m_commands WTF_GUARDED_BY_LOCK(m_lock);
    HashSet<CanvasSurface*> m_surfaces WTF_GUARDED_BY_LOCK(m_lock);
    HashMap<uint32_t, std::pair<unsigned, size_t>> m_waitingImages WTF_GUARDED_BY_LOCK(m_lock);
    std::atomic<size_t> m_waitingImageBytes { 0 };

    Function<void()> m_didReleaseTextures;
};

RefPtr<NativeImage> canvasImageForDrawing(GraphicsContext& destination, ImageBuffer& source);

void phoneDidDrawImage(const GraphicsContext&, const SkImage&);

}

#endif
