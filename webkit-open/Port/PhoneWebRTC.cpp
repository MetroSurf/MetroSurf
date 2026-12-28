
#include "config.h"

#if USE(LIBWEBRTC) && defined(METROSURF)

#include "AudioStreamData.h"
#include "Document.h"
#include "DocumentPage.h"
#include "LibWebRTCProvider.h"
#include "MediaHooks.h"
#include "Page.h"
#include "RTCController.h"
#include "RealtimeIncomingAudioSource.h"
#include "RealtimeIncomingVideoSource.h"
#include "RealtimeOutgoingAudioSource.h"
#include "RealtimeOutgoingVideoSource.h"
#include "PhoneVideoFrame.h"
#include <wtf/CheckedRef.h>
#include <wtf/MediaTime.h>
#include <wtf/MonotonicTime.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/Threading.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <webrtc/api/async_dns_resolver.h>
#include <webrtc/api/task_queue/pending_task_safety_flag.h>
#include <webrtc/api/task_queue/task_queue_base.h>
#include <webrtc/api/video/encoded_image.h>
#include <webrtc/api/video/i420_buffer.h>
#include <webrtc/api/video_codecs/sdp_video_format.h>
#include <webrtc/api/video_codecs/video_decoder.h>
#include <webrtc/api/video_codecs/video_encoder.h>
#include <webrtc/common_video/h264/h264_bitstream_parser.h>
#include <webrtc/common_video/include/video_frame_buffer_pool.h>
#include <webrtc/media/engine/simulcast_encoder_adapter.h>
#include <webrtc/modules/video_coding/codecs/h264/include/h264.h>
#include <webrtc/modules/video_coding/codecs/vp8/include/vp8.h>
#include <webrtc/modules/video_coding/include/video_codec_interface.h>
#include <webrtc/modules/video_coding/include/video_error_codes.h>
#include <webrtc/rtc_base/async_dns_resolver.h>
#include <third_party/libyuv/include/libyuv.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

extern "C" void rtc_fatal(const char* text)
{
    WTFLogAlways("libwebrtc: %s", text);
}

namespace WebCore {

static bool hasH264()
{
    static bool isAvailable = mediaHooks().hasH264 && mediaHooks().hasH264();
    return isAvailable;
}

struct PictureTimes {
    struct Item {
        int64_t time;
        uint32_t rtpTimestamp;
        int64_t captureTime;
        int64_t ntpTime;
        webrtc::VideoRotation rotation;
    };

    int64_t add(uint32_t rtpTimestamp, int64_t captureTime = 0, int64_t ntpTime = 0, webrtc::VideoRotation rotation = webrtc::kVideoRotation_0)
    {
        static constexpr int64_t step = 333333;
        static constexpr size_t maximumItems = 32;
        if (items.size() >= maximumItems)
            items.removeAt(0);
        lastTime += step;
        items.append({ lastTime, rtpTimestamp, captureTime, ntpTime, rotation });
        return lastTime;
    }

    std::optional<Item> take(int64_t time)
    {
        auto index = items.findIf([&](auto& item) { return std::abs(item.time - time) < 160000; });
        if (index == notFound)
            return std::nullopt;
        auto item = items[index];
        items.removeAt(0, index + 1);
        return item;
    }

    Vector<Item> items;
    int64_t lastTime { 0 };
};

class PhoneH264Decoder final : public webrtc::VideoDecoder {
    bool Configure(const Settings&) final
    {
        m_decoder = nullptr;
        m_times = { };
        return true;
    }

    int32_t Decode(const webrtc::EncodedImage& image, int64_t) final
    {
        if (!m_callback)
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        if (!image.size())
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        if (!m_decoder) {
            if (!image.IsKey())
                return WEBRTC_VIDEO_CODEC_ERROR;
            bool hasSize = image._encodedWidth && image._encodedHeight;
            auto decoder = mediaHooks().createH264Decoder();
            if (!decoder->open(hasSize ? image._encodedWidth : 640, hasSize ? image._encodedHeight : 360))
                return WEBRTC_VIDEO_CODEC_ERROR;
            m_decoder = WTF::move(decoder);
        }
        bool isDecoded = m_decoder->decode(image.data(), image.size(), m_times.add(image.RtpTimestamp()), [&](const H264Picture& picture) {
            auto item = m_times.take(picture.time);
            if (!item || picture.width <= 0 || picture.height <= 0)
                return;
            auto buffer = m_pictures.CreateI420Buffer(picture.width, picture.height);
            if (!buffer || libyuv::NV12ToI420(picture.luma, picture.stride, picture.chroma, picture.stride, buffer->MutableDataY(), buffer->StrideY(),
                buffer->MutableDataU(), buffer->StrideU(), buffer->MutableDataV(), buffer->StrideV(), picture.width, picture.height))
                return;
            auto frame = webrtc::VideoFrame::Builder().set_video_frame_buffer(buffer).set_rtp_timestamp(item->rtpTimestamp).build();
            m_callback->Decoded(frame, std::nullopt, std::nullopt);
        });
        if (isDecoded)
            return WEBRTC_VIDEO_CODEC_OK;
        m_decoder = nullptr;
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) final
    {
        m_callback = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() final
    {
        m_decoder = nullptr;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    DecoderInfo GetDecoderInfo() const final
    {
        DecoderInfo info;
        info.implementation_name = "MediaFoundation";
        return info;
    }

    std::unique_ptr<H264DecoderInterface> m_decoder;
    webrtc::DecodedImageCallback* m_callback { nullptr };
    PictureTimes m_times;
    static constexpr size_t maximumPictures = 16;
    webrtc::VideoFrameBufferPool m_pictures { false, maximumPictures };
};

class H264Encoder final : public webrtc::VideoEncoder {
    int32_t InitEncode(const webrtc::VideoCodec* codec, const Settings&) final
    {
        m_encoder = nullptr;
        m_times = { };
        if (!codec || codec->width < 2 || codec->height < 2 || codec->width % 2 || codec->height % 2)
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        if (codec->numberOfSimulcastStreams > 1)
            return WEBRTC_VIDEO_CODEC_ERR_SIMULCAST_PARAMETERS_NOT_SUPPORTED;
        m_width = codec->width;
        m_height = codec->height;
        auto encoder = mediaHooks().createH264Encoder();
        if (!encoder->open(m_width, m_height, codec->maxFramerate ? codec->maxFramerate : 30, codec->startBitrate * 1000))
            return WEBRTC_VIDEO_CODEC_ERROR;
        m_encoder = WTF::move(encoder);
        m_isPaused = false;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) final
    {
        m_callback = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() final
    {
        m_encoder = nullptr;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    void SetRates(const RateControlParameters& parameters) final
    {
        auto bitRate = parameters.bitrate.get_sum_bps();
        m_isPaused = !bitRate;
        if (m_encoder && bitRate)
            m_encoder->setBitRate(bitRate);
    }

    int32_t Encode(const webrtc::VideoFrame& frame, const std::vector<webrtc::VideoFrameType>* types) final
    {
        if (!m_encoder || !m_callback)
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        if (m_isPaused)
            return WEBRTC_VIDEO_CODEC_NO_OUTPUT;
        auto buffer = frame.video_frame_buffer()->ToI420();
        if (buffer && (buffer->width() != m_width || buffer->height() != m_height)) {
            auto scaled = webrtc::I420Buffer::Create(m_width, m_height);
            scaled->ScaleFrom(*buffer);
            buffer = scaled;
        }
        if (!buffer)
            return WEBRTC_VIDEO_CODEC_ERROR;
        bool wantsKeyFrame = types && std::ranges::find(*types, webrtc::VideoFrameType::kVideoFrameKey) != types->end();
        auto time = m_times.add(frame.rtp_timestamp(), frame.render_time_ms(), frame.ntp_time_ms(), frame.rotation());
        bool isEncoded = m_encoder->encode(time, wantsKeyFrame, [&](uint8_t* nv12) {
            libyuv::I420ToNV12(buffer->DataY(), buffer->StrideY(), buffer->DataU(), buffer->StrideU(), buffer->DataV(), buffer->StrideV(),
                nv12, m_width, nv12 + static_cast<size_t>(m_width) * m_height, m_width, m_width, m_height);
        }, [&](std::span<const uint8_t> data, bool isKeyFrame, int64_t time) {
            auto item = m_times.take(time);
            if (!item)
                return;
            webrtc::EncodedImage image;
            image.SetEncodedData(webrtc::EncodedImageBuffer::Create(data.data(), data.size()));
            image._encodedWidth = m_width;
            image._encodedHeight = m_height;
            image.SetRtpTimestamp(item->rtpTimestamp);
            image.capture_time_ms_ = item->captureTime;
            image.ntp_time_ms_ = item->ntpTime;
            image.rotation_ = item->rotation;
            image._frameType = isKeyFrame ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
            m_parser.ParseBitstream(image);
            image.qp_ = m_parser.GetLastSliceQp().value_or(-1);
            webrtc::CodecSpecificInfo information;
            information.codecType = webrtc::kVideoCodecH264;
            information.codecSpecific.H264.packetization_mode = webrtc::H264PacketizationMode::NonInterleaved;
            information.codecSpecific.H264.temporal_idx = webrtc::kNoTemporalIdx;
            information.codecSpecific.H264.base_layer_sync = false;
            information.codecSpecific.H264.idr_frame = isKeyFrame;
            m_callback->OnEncodedImage(image, &information);
        });
        return isEncoded ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
    }

    EncoderInfo GetEncoderInfo() const final
    {
        EncoderInfo info;
        info.implementation_name = "MediaFoundation";
        info.is_hardware_accelerated = true;
        info.supports_native_handle = false;
        info.supports_simulcast = false;
        info.has_trusted_rate_controller = false;
        info.requested_resolution_alignment = 16;
        info.scaling_settings = ScalingSettings(24, 37);
        return info;
    }

    std::unique_ptr<H264EncoderInterface> m_encoder;
    webrtc::EncodedImageCallback* m_callback { nullptr };
    webrtc::H264BitstreamParser m_parser;
    PictureTimes m_times;
    int m_width { 0 };
    int m_height { 0 };
    bool m_isPaused { false };
};

static std::vector<webrtc::SdpVideoFormat> h264Formats(bool forDecoding)
{
    std::vector<webrtc::SdpVideoFormat> formats;
    if (!hasH264())
        return formats;
    static constexpr auto level = webrtc::H264Level::kLevel3_1;
    formats.push_back(webrtc::CreateH264Format(webrtc::H264Profile::kProfileConstrainedBaseline, level, "1"));
    formats.push_back(webrtc::CreateH264Format(webrtc::H264Profile::kProfileBaseline, level, "1"));
    if (forDecoding)
        formats.push_back(webrtc::CreateH264Format(webrtc::H264Profile::kProfileMain, level, "1"));
    return formats;
}

static bool isH264(const webrtc::SdpVideoFormat& format)
{
    return equalIgnoringASCIICase(StringView::fromLatin1(format.name.c_str()), "H264"_s) && hasH264();
}

class H264Encoders final : public webrtc::VideoEncoderFactory {
    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const final { return h264Formats(false); }
    std::unique_ptr<webrtc::VideoEncoder> Create(const webrtc::Environment&, const webrtc::SdpVideoFormat&) final { return std::make_unique<H264Encoder>(); }
};

class VideoDecoders final : public webrtc::VideoDecoderFactory {
    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const final
    {
        std::vector<webrtc::SdpVideoFormat> formats { webrtc::SdpVideoFormat::VP8() };
        for (auto& format : h264Formats(true))
            formats.push_back(format);
        return formats;
    }
    std::unique_ptr<webrtc::VideoDecoder> Create(const webrtc::Environment& environment, const webrtc::SdpVideoFormat& format) final
    {
        if (isH264(format))
            return std::make_unique<PhoneH264Decoder>();
        return format.IsSameCodec(webrtc::SdpVideoFormat::VP8()) ? webrtc::CreateVp8Decoder(environment) : nullptr;
    }
};

class VideoEncoders final : public webrtc::VideoEncoderFactory {
    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const final
    {
        std::vector<webrtc::SdpVideoFormat> formats { webrtc::SdpVideoFormat::VP8() };
        for (auto& format : h264Formats(false))
            formats.push_back(format);
        return formats;
    }
    std::unique_ptr<webrtc::VideoEncoder> Create(const webrtc::Environment& environment, const webrtc::SdpVideoFormat& format) final
    {
        if (isH264(format))
            return std::make_unique<webrtc::SimulcastEncoderAdapter>(environment, &m_h264Encoders, nullptr, format);
        return format.IsSameCodec(webrtc::SdpVideoFormat::VP8()) ? webrtc::CreateVp8Encoder(environment) : nullptr;
    }

    H264Encoders m_h264Encoders;
};

class LocalNameResolver final : public webrtc::AsyncDnsResolverInterface {
public:
    void Start(const webrtc::SocketAddress& address, absl::AnyInvocable<void()> callback) final
    {
        Start(address, address.family(), std::move(callback));
    }

    void Start(const webrtc::SocketAddress& address, int family, absl::AnyInvocable<void()> callback) final
    {
        if (!StringView::fromLatin1(address.hostname().c_str()).endsWithIgnoringASCIICase(".local"_s)) {
            m_systemResolver = std::make_unique<webrtc::AsyncDnsResolver>();
            m_systemResolver->Start(address, family, std::move(callback));
            return;
        }

        m_result.address = address;
        m_callback = std::move(callback);
        auto finish = [queue = webrtc::TaskQueueBase::Current(), flag = m_safety.flag(), this](std::optional<uint32_t> found) {
            queue->PostTask(webrtc::SafeTask(flag, [this, found] {
                m_result.found = found;
                auto callback = std::exchange(m_callback, nullptr);
                std::move(callback)();
            }));
        };
        if (s_running >= maximumRunning) {
            finish(std::nullopt);
            return;
        }
        ++s_running;
        Thread::create("WebRTC local name"_s, [name = address.hostname(), finish = WTF::move(finish)] {
            auto found = mediaHooks().lookUpLocalName ? mediaHooks().lookUpLocalName(name) : std::nullopt;
            --s_running;
            finish(found);
        })->detach();
    }

    const webrtc::AsyncDnsResolverResult& result() const final
    {
        if (m_systemResolver)
            return m_systemResolver->result();
        return m_result;
    }

private:
    struct Result final : webrtc::AsyncDnsResolverResult {
        bool GetResolvedAddress(int family, webrtc::SocketAddress* resolved) const final
        {
            if (!found || family != AF_INET)
                return false;
            in_addr ip;
            ip.s_addr = *found;
            *resolved = address;
            resolved->SetResolvedIP(webrtc::IPAddress(ip));
            return true;
        }
        int GetError() const final { return found ? 0 : -1; }

        webrtc::SocketAddress address;
        std::optional<uint32_t> found;
    };

    static constexpr unsigned maximumRunning = 16;
    static inline std::atomic<unsigned> s_running { 0 };

    std::unique_ptr<webrtc::AsyncDnsResolver> m_systemResolver;
    absl::AnyInvocable<void()> m_callback;
    Result m_result;
    webrtc::ScopedTaskSafety m_safety;
};

class NameResolverFactory final : public webrtc::AsyncDnsResolverFactoryInterface {
    std::unique_ptr<webrtc::AsyncDnsResolverInterface> CreateAndResolve(const webrtc::SocketAddress& address, absl::AnyInvocable<void()> callback) final
    {
        return CreateAndResolve(address, address.family(), std::move(callback));
    }

    std::unique_ptr<webrtc::AsyncDnsResolverInterface> CreateAndResolve(const webrtc::SocketAddress& address, int family, absl::AnyInvocable<void()> callback) final
    {
        auto resolver = Create();
        resolver->Start(address, family, std::move(callback));
        return resolver;
    }

    std::unique_ptr<webrtc::AsyncDnsResolverInterface> Create() final { return std::make_unique<LocalNameResolver>(); }
};

std::unique_ptr<webrtc::AsyncDnsResolverFactoryInterface> createNameResolverFactory();
std::unique_ptr<webrtc::AsyncDnsResolverFactoryInterface> createNameResolverFactory()
{
    return std::make_unique<NameResolverFactory>();
}

class PhoneLibWebRTCProvider final : public LibWebRTCProvider {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(PhoneLibWebRTCProvider);
public:
    PhoneLibWebRTCProvider() = default;

private:
    using LibWebRTCProvider::createPeerConnection;
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> createPeerConnection(ScriptExecutionContextIdentifier identifier, webrtc::PeerConnectionObserver& observer, webrtc::PacketSocketFactory* factory, webrtc::PeerConnectionInterface::RTCConfiguration&& configuration) final
    {
        RefPtr document = Document::allDocumentsMap().get(identifier);
        RefPtr page = document ? document->page() : nullptr;
        m_hidesLocalAddresses = !page || !page->rtcController().shouldDisableICECandidateFiltering(*document);
        return LibWebRTCProvider::createPeerConnection(identifier, observer, factory, WTF::move(configuration));
    }

    std::unique_ptr<webrtc::VideoDecoderFactory> createDecoderFactory() final { return std::make_unique<VideoDecoders>(); }
    std::unique_ptr<webrtc::VideoEncoderFactory> createEncoderFactory() final { return std::make_unique<VideoEncoders>(); }
};

UniqueRef<WebRTCProvider> WebRTCProvider::create()
{
    return makeUniqueRef<PhoneLibWebRTCProvider>();
}

UniqueRef<LibWebRTCProvider> LibWebRTCProvider::create()
{
    return makeUniqueRef<PhoneLibWebRTCProvider>();
}

bool WebRTCProvider::webRTCAvailable()
{
    return true;
}

class OutgoingAudio final : public RealtimeOutgoingAudioSource, public CanMakeCheckedPtr<OutgoingAudio> {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(OutgoingAudio);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(OutgoingAudio);
public:
    explicit OutgoingAudio(Ref<MediaStreamTrackPrivate>&& track)
        : RealtimeOutgoingAudioSource(WTF::move(track))
    {
    }

private:
    uint32_t checkedPtrCount() const final { return CanMakeCheckedPtr::checkedPtrCount(); }
    uint32_t checkedPtrCountWithoutThreadCheck() const final { return CanMakeCheckedPtr::checkedPtrCountWithoutThreadCheck(); }
    void incrementCheckedPtrCount() const final { CanMakeCheckedPtr::incrementCheckedPtrCount(); }
    void decrementCheckedPtrCount() const final { CanMakeCheckedPtr::decrementCheckedPtrCount(); }
    void setDidBeginCheckedPtrDeletion() final { CanMakeCheckedPtr::setDidBeginCheckedPtrDeletion(); }

    void audioSamplesAvailable(const MediaTime&, const PlatformAudioData& platformData, const AudioStreamDescription& description, size_t frames) final
    {
        auto& data = toAudioStreamData(platformData);
        unsigned rate = description.sampleRate();
        size_t channels = std::min<size_t>(data.channels.size(), 2);
        if (!channels || rate < 8000)
            return;
        if (rate != m_rate || channels != m_channels) {
            m_rate = rate;
            m_channels = channels;
            m_position = 0;
            m_pending.clear();
        }
        unsigned sentRate = rate % 100 ? 48000 : rate;
        bool silenced = isSilenced();
        auto append = [&](float value) {
            m_pending.append(silenced ? 0 : static_cast<int16_t>(std::clamp(value, -1.f, 1.f) * 32767));
        };
        if (sentRate == rate) {
            for (size_t i = 0; i < frames; ++i) {
                for (size_t channel = 0; channel < channels; ++channel)
                    append(data.channels[channel][i]);
            }
        } else {
            double step = static_cast<double>(rate) / sentRate;
            for (; m_position < frames; m_position += step) {
                for (size_t channel = 0; channel < channels; ++channel)
                    append(data.channels[channel][static_cast<size_t>(m_position)]);
            }
            m_position -= frames;
        }

        size_t chunk = sentRate / 100 * channels;
        size_t complete = m_pending.size() / chunk * chunk;
        if (!complete)
            return;
        Vector<int16_t> samples(m_pending.span().first(complete));
        m_pending.removeAt(0, complete);
        LibWebRTCProvider::callOnWebRTCSignalingThread([protectedThis = Ref { *this }, samples = WTF::move(samples), chunk, channels, sentRate] {
            for (size_t i = 0; i < samples.size(); i += chunk)
                protectedThis->sendAudioFrames(asBytes(samples.span().subspan(i, chunk)), 16, sentRate, channels, chunk / channels);
        });
    }

    Vector<int16_t> m_pending;
    unsigned m_rate { 0 };
    size_t m_channels { 0 };
    double m_position { 0 };
};

Ref<RealtimeOutgoingAudioSource> RealtimeOutgoingAudioSource::create(Ref<MediaStreamTrackPrivate>&& track)
{
    return adoptRef(*new OutgoingAudio(WTF::move(track)));
}

class IncomingAudio final : public RealtimeIncomingAudioSource {
public:
    IncomingAudio(Ref<webrtc::AudioTrackInterface>&& track, String&& id)
        : RealtimeIncomingAudioSource(WTF::move(track), WTF::move(id))
    {
    }

    ~IncomingAudio()
    {
        stop();
    }

private:
    void OnData(const void* data, int bitsPerSample, int sampleRate, size_t channels, size_t frames) final
    {
        if (bitsPerSample != 16 || sampleRate <= 0 || !channels || !frames)
            return;
        auto samples = unsafeMakeSpan(static_cast<const int16_t*>(data), channels * frames);
        size_t used = std::min<size_t>(channels, 2);
        m_samples.grow(std::max(m_samples.size(), used * frames));
        AudioStreamData converted;
        for (size_t channel = 0; channel < used; ++channel) {
            auto output = m_samples.mutableSpan().subspan(channel * frames, frames);
            for (size_t i = 0; i < frames; ++i)
                output[i] = samples[i * channels + channel] / 32768.f;
            converted.channels.append(std::span<const float> { output });
        }
        MediaTime time(m_frames, sampleRate);
        m_frames += frames;
        audioSamplesAvailable(time, converted, PhoneAudioStreamDescription(sampleRate, used), frames);
    }

    Vector<float> m_samples;
    int64_t m_frames { 0 };
};

Ref<RealtimeIncomingAudioSource> RealtimeIncomingAudioSource::create(Ref<webrtc::AudioTrackInterface>&& track, String&& id)
{
    Ref source = adoptRef(*new IncomingAudio(WTF::move(track), WTF::move(id)));
    source->start();
    return source;
}

class OutgoingVideo final : public RealtimeOutgoingVideoSource {
public:
    explicit OutgoingVideo(Ref<MediaStreamTrackPrivate>&& track)
        : RealtimeOutgoingVideoSource(WTF::move(track))
    {
    }

private:
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> createBlackFrame(size_t width, size_t height) final
    {
        auto buffer = webrtc::I420Buffer::Create(width, height);
        webrtc::I420Buffer::SetBlack(buffer.get());
        return buffer;
    }

    void videoFrameAvailable(VideoFrame& videoFrame, VideoFrameTimeMetadata) final
    {
        if (isSilenced())
            return;
        auto& frame = static_cast<PhoneVideoFrame&>(videoFrame);
        auto size = frame.presentationSize();
        if (size.isEmpty())
            return;
        auto buffer = m_pictures.CreateI420Buffer(size.width(), size.height());
        if (!buffer)
            return;
        if (libyuv::ARGBToI420(static_cast<const uint8_t*>(frame.pixels()->data()), frame.bytesPerRow(), buffer->MutableDataY(), buffer->StrideY(),
            buffer->MutableDataU(), buffer->StrideU(), buffer->MutableDataV(), buffer->StrideV(), size.width(), size.height()))
            return;
        double scale = videoFrameScaling();
        if (scale < 1) {
            int width = std::max(static_cast<int>(size.width() * scale) & ~1, 2);
            int height = std::max(static_cast<int>(size.height() * scale) & ~1, 2);
            auto smaller = m_smallerPictures.CreateI420Buffer(width, height);
            if (!smaller)
                return;
            smaller->ScaleFrom(*buffer);
            buffer = WTF::move(smaller);
        }
        sendFrame(WTF::move(buffer), { });
    }

    static constexpr size_t maximumPictures = 4;
    webrtc::VideoFrameBufferPool m_pictures { false, maximumPictures };
    webrtc::VideoFrameBufferPool m_smallerPictures { false, maximumPictures };
};

Ref<RealtimeOutgoingVideoSource> RealtimeOutgoingVideoSource::create(Ref<MediaStreamTrackPrivate>&& track)
{
    return adoptRef(*new OutgoingVideo(WTF::move(track)));
}

class IncomingVideo final : public RealtimeIncomingVideoSource {
public:
    IncomingVideo(Ref<webrtc::VideoTrackInterface>&& track, String&& id)
        : RealtimeIncomingVideoSource(WTF::move(track), WTF::move(id))
    {
    }

    ~IncomingVideo()
    {
        stop();
    }

private:
    void OnFrame(const webrtc::VideoFrame& frame) final
    {
        if (!isProducingData())
            return;
        auto buffer = frame.video_frame_buffer()->ToI420();
        if (buffer && frame.rotation() != webrtc::kVideoRotation_0)
            buffer = webrtc::I420Buffer::Rotate(*buffer, frame.rotation());
        if (!buffer || buffer->width() <= 0 || buffer->height() <= 0)
            return;
        IntSize size { buffer->width(), buffer->height() };
        size_t bytesPerRow = static_cast<size_t>(size.width()) * 4;
        auto pixels = SkData::MakeUninitialized(bytesPerRow * size.height());
        if (libyuv::I420ToARGB(buffer->DataY(), buffer->StrideY(), buffer->DataU(), buffer->StrideU(), buffer->DataV(), buffer->StrideV(),
            static_cast<uint8_t*>(pixels->writable_data()), bytesPerRow, size.width(), size.height()))
            return;
        Ref picture = PhoneVideoFrame::create(WTF::move(pixels), size, MediaTime::createWithDouble(MonotonicTime::now().secondsSinceEpoch().value()));

        notifyNewFrame();
        setIntrinsicSize(size);
        VideoFrameTimeMetadata metadata;
        if (!frame.packet_infos().empty())
            metadata = metadataFromVideoFrame(frame);
        videoFrameAvailable(picture, metadata);
    }
};

Ref<RealtimeIncomingVideoSource> RealtimeIncomingVideoSource::create(Ref<webrtc::VideoTrackInterface>&& track, String&& id)
{
    Ref source = adoptRef(*new IncomingVideo(WTF::move(track), WTF::move(id)));
    source->start();
    return source;
}

}

#endif
