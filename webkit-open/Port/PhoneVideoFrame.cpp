#include "config.h"
#include "PhoneVideoFrame.h"

#if ENABLE(VIDEO) && defined(METROSURF)

#include "NativeImage.h"
#include "PixelBuffer.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkImage.h>
#include <skia/core/SkPixmap.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

static SkImageInfo frameInfo(IntSize size)
{
    return SkImageInfo::Make(size.width(), size.height(), kBGRA_8888_SkColorType, kOpaque_SkAlphaType);
}

static sk_sp<SkData> allocate(IntSize size)
{
    return size.isEmpty() ? nullptr : SkData::MakeUninitialized(frameInfo(size).computeMinByteSize());
}

Ref<PhoneVideoFrame> PhoneVideoFrame::create(sk_sp<SkData>&& pixels, IntSize size, MediaTime presentationTime)
{
    RELEASE_ASSERT(pixels && pixels->size() >= frameInfo(size).computeMinByteSize());
    return adoptRef(*new PhoneVideoFrame(WTF::move(pixels), size, presentationTime));
}

PhoneVideoFrame::PhoneVideoFrame(sk_sp<SkData>&& pixels, IntSize size, MediaTime presentationTime)
    : VideoFrame(presentationTime, false, Rotation::None)
    , m_pixels(WTF::move(pixels))
    , m_size(size)
{
}

PhoneVideoFrame::~PhoneVideoFrame() = default;

Ref<VideoFrame> PhoneVideoFrame::clone()
{
    return create(sk_sp<SkData> { m_pixels }, m_size, presentationTime());
}

RefPtr<VideoFrame> PhoneVideoFrame::resizedTo(IntSize size) const
{
    auto pixels = allocate(size);
    if (!pixels)
        return nullptr;
    SkPixmap source(frameInfo(m_size), m_pixels->data(), bytesPerRow());
    SkPixmap destination(frameInfo(size), pixels->writable_data(), static_cast<size_t>(size.width()) * 4);
    if (!source.scalePixels(destination, SkSamplingOptions { SkFilterMode::kLinear }))
        return nullptr;
    return create(WTF::move(pixels), size, presentationTime());
}

RefPtr<VideoFrame> VideoFrame::fromNativeImage(NativeImage& image)
{
    auto& platformImage = image.platformImage();
    auto size = image.size();
    if (!platformImage || platformImage->isTextureBacked())
        return nullptr;
    auto pixels = allocate(size);
    if (!pixels || !platformImage->readPixels(nullptr, frameInfo(size).makeAlphaType(kPremul_SkAlphaType), pixels->writable_data(), static_cast<size_t>(size.width()) * 4, 0, 0))
        return nullptr;
    return PhoneVideoFrame::create(WTF::move(pixels), size, MediaTime::zeroTime());
}

RefPtr<VideoFrame> VideoFrame::createFromPixelBuffer(Ref<PixelBuffer>&& buffer, PlatformVideoColorSpace&&)
{
    auto size = buffer->size();
    auto& format = buffer->format();
    if (format.pixelFormat != PixelFormat::BGRA8 && format.pixelFormat != PixelFormat::RGBA8)
        return nullptr;
    auto pixels = allocate(size);
    if (!pixels || buffer->bytes().size() < pixels->size())
        return nullptr;
    auto info = SkImageInfo::Make(size.width(), size.height(), format.pixelFormat == PixelFormat::BGRA8 ? kBGRA_8888_SkColorType : kRGBA_8888_SkColorType,
        format.alphaFormat == AlphaPremultiplication::Premultiplied ? kPremul_SkAlphaType : kUnpremul_SkAlphaType);
    SkPixmap source(info, buffer->bytes().data(), static_cast<size_t>(size.width()) * 4);
    if (!source.readPixels(frameInfo(size).makeAlphaType(kPremul_SkAlphaType), pixels->writable_data(), static_cast<size_t>(size.width()) * 4))
        return nullptr;
    return PhoneVideoFrame::create(WTF::move(pixels), size, MediaTime::zeroTime());
}

RefPtr<NativeImage> VideoFrame::copyNativeImage() const
{
    auto& frame = static_cast<const PhoneVideoFrame&>(*this);
    return NativeImage::create(SkImages::RasterFromData(frameInfo(frame.presentationSize()), frame.pixels(), frame.bytesPerRow()));
}

RefPtr<VideoFrame> VideoFrame::createNV12(std::span<const uint8_t>, size_t, size_t, const ComputedPlaneLayout&, const ComputedPlaneLayout&, PlatformVideoColorSpace&&) { return nullptr; }
RefPtr<VideoFrame> VideoFrame::createRGBA(std::span<const uint8_t>, size_t, size_t, const ComputedPlaneLayout&, PlatformVideoColorSpace&&) { return nullptr; }
RefPtr<VideoFrame> VideoFrame::createBGRA(std::span<const uint8_t>, size_t, size_t, const ComputedPlaneLayout&, PlatformVideoColorSpace&&) { return nullptr; }
RefPtr<VideoFrame> VideoFrame::createI420(std::span<const uint8_t>, size_t, size_t, const ComputedPlaneLayout&, const ComputedPlaneLayout&, const ComputedPlaneLayout&, PlatformVideoColorSpace&&) { return nullptr; }
RefPtr<VideoFrame> VideoFrame::createI420A(std::span<const uint8_t>, size_t, size_t, const ComputedPlaneLayout&, const ComputedPlaneLayout&, const ComputedPlaneLayout&, const ComputedPlaneLayout&, PlatformVideoColorSpace&&) { return nullptr; }
void VideoFrame::copyTo(std::span<uint8_t>, VideoPixelFormat, Vector<ComputedPlaneLayout>&&, CopyCallback&& callback) { callback({ }); }

}

#endif
