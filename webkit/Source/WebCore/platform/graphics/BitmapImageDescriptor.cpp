/*
 * Copyright (C) 2024-2025 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "BitmapImageDescriptor.h"

#include "BitmapImageSource.h"
#include "GraphicsContext.h"
#include "ImageDecoder.h"

namespace WebCore {

BitmapImageDescriptor::BitmapImageDescriptor(BitmapImageSource& source)
    : m_source(source)
{
}

template<typename MetadataType>
MetadataType BitmapImageDescriptor::imageMetadata(MetadataType& cachedValue, const MetadataType& defaultValue, CachedFlag cachedFlag, std::type_identity_t<MetadataType (*)(const ImageDecoder&)> functor) const
{
    if (m_cachedFlags.contains(cachedFlag))
        return cachedValue;

    RefPtr decoder = m_source->decoderIfExists();
    if (!decoder)
        return defaultValue;

    if (!isSizeAvailable())
        return defaultValue;

    cachedValue = functor(*decoder);
    m_cachedFlags.add(cachedFlag);
    m_source->didDecodeProperties(decoder->bytesDecodedToDetermineProperties());
    return cachedValue;
}

template<typename MetadataType>
MetadataType BitmapImageDescriptor::primaryImageFrameMetadata(MetadataType& cachedValue, CachedFlag cachedFlag, MetadataType (ImageFrame::*functor)() const, const std::optional<SubsamplingLevel>& subsamplingLevel) const
{
    if (m_cachedFlags.contains(cachedFlag))
        return cachedValue;

    auto& frame = m_source->primaryImageFrame(subsamplingLevel);

    // Don't cache any unavailable frame metadata. Just return the default metadata.
    if (!frame.hasMetadata())
        return (frame.*functor)();

    cachedValue = (frame.*functor)();
    m_cachedFlags.add(cachedFlag);
    return cachedValue;
}

template<typename MetadataType>
MetadataType BitmapImageDescriptor::primaryNativeImageMetadata(MetadataType& cachedValue, const MetadataType& defaultValue, CachedFlag cachedFlag, std::type_identity_t<MetadataType (*)(const NativeImage&)> functor) const
{
    if (m_cachedFlags.contains(cachedFlag))
        return cachedValue;

    RefPtr nativeImage = m_source->primaryNativeImage();
    if (!nativeImage)
        return defaultValue;

    cachedValue = functor(*nativeImage);
    m_cachedFlags.add(cachedFlag);
    return cachedValue;
}

EncodedDataStatus BitmapImageDescriptor::encodedDataStatus() const
{
    if (m_cachedFlags.contains(CachedFlag::EncodedDataStatus))
        return m_encodedDataStatus;

    RefPtr decoder = m_source->decoderIfExists();
    if (!decoder)
        return EncodedDataStatus::Unknown;

    m_encodedDataStatus = decoder->encodedDataStatus();
    m_cachedFlags.add(CachedFlag::EncodedDataStatus);

    if (m_encodedDataStatus >= EncodedDataStatus::SizeAvailable)
        m_source->didDecodeProperties(decoder->bytesDecodedToDetermineProperties());

    return m_encodedDataStatus;
}

IntSize BitmapImageDescriptor::size(ImageOrientation orientation) const
{
    auto densityCorrectedSize = this->densityCorrectedSize();
    if (!densityCorrectedSize)
        return sourceSize(orientation);

    if (orientation == ImageOrientation::Orientation::FromImage)
        orientation = this->orientation();

    return orientation.usesWidthAsHeight() ? densityCorrectedSize->transposedSize() : *densityCorrectedSize;
}

IntSize BitmapImageDescriptor::sourceSize(ImageOrientation orientation) const
{
    IntSize size;

#if !USE(CG)
    // It's possible that we have decoded the metadata, but not frame contents yet. In that case ImageDecoder claims to
    // have the size available, but the frame cache is empty. Return the decoder size without caching in such case.
    RefPtr decoder = m_source->decoderIfExists();
    if (decoder && m_source->frames().isEmpty())
        size = decoder->size();
    else
#endif
        size = primaryImageFrameMetadata(m_size, CachedFlag::Size, &ImageFrame::size, SubsamplingLevel::Default);

    if (orientation == ImageOrientation::Orientation::FromImage)
        orientation = this->orientation();

    return orientation.usesWidthAsHeight() ? size.transposedSize() : size;
}

FloatSize BitmapImageDescriptor::density() const
{
    return primaryImageFrameMetadata(m_density, CachedFlag::Density, &ImageFrame::density);
}

std::optional<IntSize> BitmapImageDescriptor::densityCorrectedSize() const
{
    return primaryImageFrameMetadata(m_densityCorrectedSize, CachedFlag::DensityCorrectedSize, &ImageFrame::densityCorrectedSize, SubsamplingLevel::Default);
}

ImageOrientation BitmapImageDescriptor::orientation() const
{
    return primaryImageFrameMetadata(m_orientation, CachedFlag::Orientation, &ImageFrame::orientation);
}

unsigned BitmapImageDescriptor::primaryFrameIndex() const
{
    return imageMetadata(m_primaryFrameIndex, std::size_t(0), CachedFlag::PrimaryFrameIndex, [](const ImageDecoder& decoder) { return decoder.primaryFrameIndex(); });
}

unsigned BitmapImageDescriptor::frameCount() const
{
    return imageMetadata(m_frameCount, std::size_t(0), CachedFlag::FrameCount, [](const ImageDecoder& decoder) { return decoder.frameCount(); });
}

RepetitionCount BitmapImageDescriptor::repetitionCount() const
{
    return imageMetadata(m_repetitionCount, static_cast<RepetitionCount>(RepetitionCountNone), CachedFlag::RepetitionCount, [](const ImageDecoder& decoder) { return decoder.repetitionCount(); });
}

DestinationColorSpace BitmapImageDescriptor::colorSpace() const
{
    return primaryNativeImageMetadata(m_colorSpace, DestinationColorSpace::SRGB(), CachedFlag::ColorSpace, [](const NativeImage& image) { return image.colorSpace(); });
}

std::optional<Color> BitmapImageDescriptor::singlePixelSolidColor() const
{
    if (!m_source->hasSolidColor())
        return std::nullopt;

    return primaryNativeImageMetadata(m_singlePixelSolidColor, std::optional<Color>(), CachedFlag::SinglePixelSolidColor, [](const NativeImage& image) { return image.singlePixelSolidColor(); });
}

bool BitmapImageDescriptor::hasHDRGainMap() const
{
    return imageMetadata(m_hasHDRGainMap, false, CachedFlag::HasHDRGainMap, [](const ImageDecoder& decoder) { return decoder.hasHDRGainMap(); });
}

bool BitmapImageDescriptor::hasHDRColorSpace() const
{
    if (m_cachedFlags.contains(CachedFlag::ColorSpace))
        return m_colorSpace.usesITUR_2100TF();

    if (m_source->primaryNativeImageIfExists())
        return colorSpace().usesITUR_2100TF();

    bool hasHDRColorSpace = colorSpace().usesITUR_2100TF();

    // FIXME: This frame may not be destroyed. It can be reused for sync image decoding.
    // Async image decoding should destroy this frame and treat it as if it did not exist.
    m_source->destroyNativeImageAtIndex(m_source->primaryFrameIndex());
    return hasHDRColorSpace;
}

String BitmapImageDescriptor::uti() const
{
#if USE(CG)
    return imageMetadata(m_uti, String(), CachedFlag::UTI, [](const ImageDecoder& decoder) { return decoder.uti(); });
#else
    return String();
#endif
}

String BitmapImageDescriptor::filenameExtension() const
{
    return imageMetadata(m_filenameExtension, String(), CachedFlag::FilenameExtension, [](const ImageDecoder& decoder) { return decoder.filenameExtension(); });
}

String BitmapImageDescriptor::accessibilityDescription() const
{
    return imageMetadata(m_accessibilityDescription, String(), CachedFlag::AccessibilityDescription, [](const ImageDecoder& decoder) { return decoder.accessibilityDescription(); });
}

std::optional<IntPoint> BitmapImageDescriptor::hotSpot() const
{
    return imageMetadata(m_hotSpot, std::optional<IntPoint>(), CachedFlag::HotSpot, [](const ImageDecoder& decoder) { return decoder.hotSpot(); });
}

SubsamplingLevel BitmapImageDescriptor::maximumSubsamplingLevel() const
{
    if (m_cachedFlags.contains(CachedFlag::MaximumSubsamplingLevel))
        return m_maximumSubsamplingLevel;

    RefPtr decoder = m_source->decoderIfExists();
    if (!decoder)
        return SubsamplingLevel::Default;

    if (!isSizeAvailable())
        return SubsamplingLevel::Default;

#if defined(METROSURF)
    auto extension = decoder->filenameExtension();
    auto area = m_source->frameSizeAtIndex(0, SubsamplingLevel::Default).unclampedArea();
    m_maximumSubsamplingLevel = ((extension == "jpg"_s || extension == "webp"_s) && area >= 256 * 256) || (extension == "png"_s && area >= 1024 * 1024)
        ? SubsamplingLevel::Last : SubsamplingLevel::Default;
    m_cachedFlags.add(CachedFlag::MaximumSubsamplingLevel);
    return m_maximumSubsamplingLevel;
#else
    // FIXME: this value was chosen to be appropriate for Apple ports since the image
    // subsampling is only enabled by default on Apple ports. Choose a different value
    // if image subsampling is enabled on other platform.
    static constexpr int maximumImageAreaBeforeSubsampling = 5 * 1024 * 1024;
    auto level = SubsamplingLevel::First;

    for (; level < SubsamplingLevel::Last; ++level) {
        auto area = m_source->frameSizeAtIndex(0, level).unclampedArea();
        if (area < maximumImageAreaBeforeSubsampling)
            break;
    }

    m_maximumSubsamplingLevel = level;
    m_cachedFlags.add(CachedFlag::MaximumSubsamplingLevel);
    return m_maximumSubsamplingLevel;
#endif
}

SubsamplingLevel BitmapImageDescriptor::subsamplingLevelForScaleFactor(GraphicsContext& context, const FloatSize& scaleFactor, AllowImageSubsampling allowImageSubsampling) const
{
#if USE(CG) || defined(METROSURF)
    if (allowImageSubsampling == AllowImageSubsampling::No)
        return SubsamplingLevel::Default;

#if USE(CG)
    // Never use subsampled images for drawing into PDF contexts.
    if (context.hasPlatformContext() && CGContextGetType(context.platformContext()) == kCGContextTypePDF)
        return SubsamplingLevel::Default;
#else
    UNUSED_PARAM(context);
    return subsamplingLevelForScaleFactor(scaleFactor);
}

SubsamplingLevel BitmapImageDescriptor::subsamplingLevelForScaleFactor(const FloatSize& scaleFactor) const
{
#endif

#if USE(CG) || defined(METROSURF)
    float scale = std::min(float(1), std::max(scaleFactor.width(), scaleFactor.height()));
    if (!(scale > 0 && scale <= 1))
        return SubsamplingLevel::Default;

#if defined(METROSURF)
    if (maximumSubsamplingLevel() == SubsamplingLevel::Default)
        return SubsamplingLevel::Default;

    auto decoder = m_source->decoderIfExists();
    if (decoder && (decoder->filenameExtension() == "jpg"_s || decoder->filenameExtension() == "png"_s))
        return static_cast<SubsamplingLevel>(8 - static_cast<int>(std::ceil(scale * 8)));

    if (scale <= 0.125f)
        return SubsamplingLevel::Level3;
    if (scale <= 0.25f)
        return SubsamplingLevel::Level2;
    if (scale <= 0.5f)
        return SubsamplingLevel::Level1;
    return SubsamplingLevel::Default;
#else
    int result = std::ceil(std::log2(1 / scale));
    return static_cast<SubsamplingLevel>(std::min(result, static_cast<int>(maximumSubsamplingLevel())));
#endif
#endif
#else
    UNUSED_PARAM(context);
    UNUSED_PARAM(scaleFactor);
    UNUSED_PARAM(allowImageSubsampling);
    return SubsamplingLevel::Default;
#endif
}

#if ENABLE(QUICKLOOK_FULLSCREEN)
bool BitmapImageDescriptor::isPanorama() const
{
    if (auto decoder = m_source->decoderIfExists())
        return decoder->isPanorama();
    return false;
}
#endif

#if ENABLE(SPATIAL_IMAGE_DETECTION)
bool BitmapImageDescriptor::isSpatial() const
{
    if (RefPtr decoder = m_source->decoderIfExists())
        return decoder->isSpatial();
    return false;
}
#endif

#if ENABLE(SPATIAL_IMAGE_CONTROLS)
bool BitmapImageDescriptor::isMaybePanoramic() const
{
    if (RefPtr decoder = m_source->decoderIfExists())
        return decoder->isMaybePanoramic();
    return false;
}
#endif

void BitmapImageDescriptor::dump(TextStream& ts) const
{
    ts.dumpProperty("size"_s, size());
    ts.dumpProperty("density-corrected-size"_s, densityCorrectedSize());
    ts.dumpProperty("primary-frame-index"_s, primaryFrameIndex());
    ts.dumpProperty("frame-count"_s, frameCount());
    ts.dumpProperty("repetition-count"_s, repetitionCount());

    ts.dumpProperty("uti"_s, uti());
    ts.dumpProperty("filename-extension"_s, filenameExtension());
    ts.dumpProperty("accessibility-description"_s, accessibilityDescription());
}

} // namespace WebCore
