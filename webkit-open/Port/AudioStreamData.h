
#pragma once

#if defined(METROSURF)

#include <WebCore/AudioStreamDescription.h>
#include <WebCore/PlatformAudioData.h>
#include <span>
#include <wtf/Vector.h>

namespace WebCore {

class AudioStreamData final : public PlatformAudioData {
public:
    Kind kind() const final { return Kind::PhoneAudio; }

    Vector<std::span<const float>, 2> channels;
};

class PhoneAudioStreamDescription final : public AudioStreamDescription {
public:
    PhoneAudioStreamDescription(double sampleRate, uint32_t channels)
        : m_sampleRate(sampleRate)
        , m_channels(channels)
    {
    }

private:
    const PlatformDescription& platformDescription() const final { return m_platformDescription; }
    PCMFormat format() const final { return Float32; }
    double sampleRate() const final { return m_sampleRate; }
    bool isInterleaved() const final { return false; }
    bool isSignedInteger() const final { return false; }
    bool isFloat() const final { return true; }
    bool isNativeEndian() const final { return true; }
    uint32_t numberOfInterleavedChannels() const final { return 1; }
    uint32_t numberOfChannelStreams() const final { return m_channels; }
    uint32_t numberOfChannels() const final { return m_channels; }
    uint32_t sampleWordSize() const final { return sizeof(float); }

    PlatformDescription m_platformDescription { PlatformDescription::None, nullptr };
    double m_sampleRate;
    uint32_t m_channels;
};

inline const AudioStreamData& toAudioStreamData(const PlatformAudioData& data)
{
    RELEASE_ASSERT(data.kind() == PlatformAudioData::Kind::PhoneAudio);
    return static_cast<const AudioStreamData&>(data);
}

}

#endif
