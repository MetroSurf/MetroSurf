
#pragma once

#if defined(METROSURF)

#include <WebCore/AudioDestination.h>
#include <WebCore/AudioMediaStreamTrackRenderer.h>
#include <WebCore/MediaRecorderPrivate.h>
#include <WebCore/MediaRecorderPrivateOptions.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>

namespace WebCore {

struct DecodedAudio {
    float sampleRate { 0 };
    Vector<Vector<float>> channels;
};

struct H264Picture {
    const uint8_t* luma;
    const uint8_t* chroma;
    int stride;
    int width;
    int height;
    int64_t time;
};

class H264EncoderInterface {
public:
    virtual ~H264EncoderInterface() = default;
    virtual bool open(int width, int height, int framesPerSecond, int bitsPerSecond) = 0;
    virtual void setBitRate(int bitsPerSecond) = 0;
    using Fill = std::function<void(uint8_t* nv12)>;
    using Done = std::function<void(std::span<const uint8_t>, bool isKeyFrame, int64_t time)>;
    virtual bool encode(int64_t time, bool isKeyFrame, const Fill&, const Done&) = 0;
};

class H264DecoderInterface {
public:
    virtual ~H264DecoderInterface() = default;
    virtual bool open(int width, int height) = 0;
    using Done = std::function<void(const H264Picture&)>;
    virtual bool decode(const uint8_t* data, size_t size, int64_t time, const Done&) = 0;
};

struct MediaHooks {
    bool (*hasH264)() { nullptr };
    std::unique_ptr<H264EncoderInterface> (*createH264Encoder)() { nullptr };
    std::unique_ptr<H264DecoderInterface> (*createH264Decoder)() { nullptr };
    std::optional<uint32_t> (*lookUpLocalName)(std::span<const char>) { nullptr };
#if ENABLE(WEB_AUDIO)
    float (*hardwareSampleRate)() { nullptr };
    Ref<AudioDestination> (*createAudioDestination)(const AudioDestinationCreationOptions&) { nullptr };
    std::optional<DecodedAudio> (*decodeAudio)(std::span<const uint8_t>, float sampleRate) { nullptr };
#endif
#if ENABLE(MEDIA_STREAM)
    RefPtr<AudioMediaStreamTrackRenderer> (*createTrackRenderer)(AudioMediaStreamTrackRenderer::Init&&) { nullptr };
#endif
#if ENABLE(MEDIA_RECORDER)
    bool (*canRecord)(const String& mimeType) { nullptr };
    std::unique_ptr<MediaRecorderPrivate> (*createRecorder)(MediaStreamPrivate&, const MediaRecorderPrivateOptions&) { nullptr };
#endif
};

WEBCORE_EXPORT MediaHooks& mediaHooks();

}

#endif
