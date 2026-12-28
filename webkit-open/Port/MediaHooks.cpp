#include "config.h"
#include "MediaHooks.h"

#if defined(METROSURF)

#include "AudioBus.h"
#include "AudioFileReader.h"
#include "AudioStreamData.h"
#include "CaptureDeviceManager.h"
#include "DisplayCaptureManager.h"
#include "MediaStreamAudioSource.h"
#include "RealtimeMediaSourceCenter.h"
#include "RealtimeMediaSourceFactory.h"
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>

namespace WebCore {

MediaHooks& mediaHooks()
{
    static MediaHooks hooks;
    return hooks;
}

#if ENABLE(WEB_AUDIO)

class NullAudioDestination final : public AudioDestination, public ThreadSafeRefCounted<NullAudioDestination> {
public:
    explicit NullAudioDestination(const CreationOptions& options)
        : AudioDestination(options)
    {
    }
    void ref() const final { ThreadSafeRefCounted::ref(); }
    void deref() const final { ThreadSafeRefCounted::deref(); }

private:
    void start(Function<void(Function<void()>&&)>&&, CompletionHandler<void(bool)>&& handler) final { callOnMainThread([handler = WTF::move(handler)]() mutable { handler(false); }); }
    void stop(CompletionHandler<void(bool)>&& handler) final { callOnMainThread([handler = WTF::move(handler)]() mutable { handler(true); }); }
    bool isPlaying() final { return false; }
    unsigned framesPerBuffer() const final { return 128; }
};

Ref<AudioDestination> AudioDestination::create(const CreationOptions& options)
{
    if (auto* create = mediaHooks().createAudioDestination)
        return create(options);
    return adoptRef(*new NullAudioDestination(options));
}

float AudioDestination::hardwareSampleRate()
{
    auto* rate = mediaHooks().hardwareSampleRate;
    return rate ? rate() : 48000;
}

unsigned long AudioDestination::maxChannelCount()
{
    return 2;
}

static RefPtr<AudioBus> busFrom(const DecodedAudio& audio, bool mixToMono, float sampleRate)
{
    if (audio.channels.isEmpty() || audio.channels[0].isEmpty() || !audio.sampleRate)
        return nullptr;
    size_t length = audio.channels[0].size();
    RefPtr bus = AudioBus::create(audio.channels.size(), length);
    if (!bus)
        return nullptr;
    bus->setSampleRate(audio.sampleRate);
    for (size_t i = 0; i < audio.channels.size(); ++i)
        memcpySpan(bus->channel(i)->mutableSpan(), audio.channels[i].span().first(length));
    return AudioBus::createBySampleRateConverting(*bus, mixToMono, sampleRate ? sampleRate : audio.sampleRate);
}

RefPtr<AudioBus> createBusFromInMemoryAudioFile(std::span<const uint8_t> data, bool mixToMono, float sampleRate)
{
    auto* decode = mediaHooks().decodeAudio;
    if (!decode)
        return nullptr;
    auto audio = decode(data, sampleRate);
    return audio ? busFrom(*audio, mixToMono, sampleRate) : nullptr;
}

alignas(4) static const uint8_t hrtfComposite[] = {
#include "HRTFComposite.inc"
};

RefPtr<AudioBus> AudioBus::loadPlatformResource(const char* name, float sampleRate)
{
    if (strcmp(name, "Composite"))
        return nullptr;
    auto samples = spanReinterpretCast<const int16_t>(std::span<const uint8_t> { hrtfComposite }.subspan(44));
    DecodedAudio audio;
    audio.sampleRate = 44100;
    for (size_t channel = 0; channel < 2; ++channel) {
        audio.channels.append(Vector<float>(samples.size() / 2, [&](size_t i) {
            return samples[2 * i + channel] / 32768.f;
        }));
    }
    return busFrom(audio, false, sampleRate);
}

#endif

#if ENABLE(MEDIA_STREAM)

class NoCaptureDevices final : public CaptureDeviceManager {
    const Vector<CaptureDevice>& captureDevices() final { return m_devices; }
    Vector<CaptureDevice> m_devices;
};

class NoAudioCapture final : public AudioCaptureFactory {
    CaptureSourceOrError createAudioCaptureSource(const CaptureDevice&, MediaDeviceHashSalts&&, const MediaConstraints*, std::optional<PageIdentifier>) final { return CaptureSourceOrError { CaptureSourceError { "No microphone"_s, MediaAccessDenialReason::NoCaptureDevices } }; }
    CaptureDeviceManager& audioCaptureDeviceManager() final { return m_devices; }
    const Vector<CaptureDevice>& speakerDevices() const final { return m_speakers; }
    NoCaptureDevices m_devices;
    Vector<CaptureDevice> m_speakers;
};

class NoVideoCapture final : public VideoCaptureFactory {
    CaptureSourceOrError createVideoCaptureSource(const CaptureDevice&, MediaDeviceHashSalts&&, const MediaConstraints*, std::optional<PageIdentifier>) final { return CaptureSourceOrError { CaptureSourceError { "No camera"_s, MediaAccessDenialReason::NoCaptureDevices } }; }
    CaptureDeviceManager& videoCaptureDeviceManager() final { return m_devices; }
    NoCaptureDevices m_devices;
};

class NoDisplayCaptureDevices final : public DisplayCaptureManager {
    const Vector<CaptureDevice>& captureDevices() final { return m_devices; }
    Vector<CaptureDevice> m_devices;
};

class NoDisplayCapture final : public DisplayCaptureFactory {
    CaptureSourceOrError createDisplayCaptureSource(const CaptureDevice&, MediaDeviceHashSalts&&, const MediaConstraints*, std::optional<PageIdentifier>) final { return CaptureSourceOrError { CaptureSourceError { "Not supported"_s, MediaAccessDenialReason::NoCaptureDevices } }; }
    DisplayCaptureManager& displayCaptureDeviceManager() final { return m_devices; }
    NoDisplayCaptureDevices m_devices;
};

AudioCaptureFactory& RealtimeMediaSourceCenter::defaultAudioCaptureFactory()
{
    static NeverDestroyed<NoAudioCapture> factory;
    return factory.get();
}

VideoCaptureFactory& RealtimeMediaSourceCenter::defaultVideoCaptureFactory()
{
    static NeverDestroyed<NoVideoCapture> factory;
    return factory.get();
}

DisplayCaptureFactory& RealtimeMediaSourceCenter::defaultDisplayCaptureFactory()
{
    static NeverDestroyed<NoDisplayCapture> factory;
    return factory.get();
}

#if ENABLE(WEB_AUDIO)
void MediaStreamAudioSource::consumeAudio(AudioBus& bus, size_t numberOfFrames)
{
    unsigned channels = std::min(2u, bus.numberOfChannels());
    if (!channels)
        return;
    double sampleRate = m_currentSettings.sampleRate();
    MediaTime time { static_cast<int64_t>(m_numberOfFrames), static_cast<uint32_t>(sampleRate) };
    m_numberOfFrames += numberOfFrames;
    AudioStreamData data;
    for (unsigned i = 0; i < channels; ++i)
        data.channels.append(bus.channel(i)->span().first(numberOfFrames));
    audioSamplesAvailable(time, data, PhoneAudioStreamDescription { sampleRate, channels }, numberOfFrames);
}
#endif

#endif

}

#endif
