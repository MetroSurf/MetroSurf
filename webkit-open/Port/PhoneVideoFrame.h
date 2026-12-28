
#pragma once

#if ENABLE(VIDEO) && defined(METROSURF)

#include <WebCore/IntSize.h>
#include <WebCore/VideoFrame.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkData.h>
#include <skia/core/SkRefCnt.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

class PhoneVideoFrame final : public VideoFrame {
public:
    WEBCORE_EXPORT static Ref<PhoneVideoFrame> create(sk_sp<SkData>&& pixels, IntSize, MediaTime presentationTime);
    WEBCORE_EXPORT ~PhoneVideoFrame();

    const sk_sp<SkData>& pixels() const LIFETIME_BOUND { return m_pixels; }
    size_t bytesPerRow() const { return static_cast<size_t>(m_size.width()) * 4; }
    WEBCORE_EXPORT RefPtr<VideoFrame> resizedTo(IntSize) const;

    IntSize presentationSize() const final { return m_size; }
    uint32_t pixelFormat() const final { return 'BGRA'; }

private:
    PhoneVideoFrame(sk_sp<SkData>&&, IntSize, MediaTime);

    Ref<VideoFrame> clone() final;

    const sk_sp<SkData> m_pixels;
    const IntSize m_size;
};

}

#endif
