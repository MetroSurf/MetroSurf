#include "config.h"
#include "MediaStreamTrackAudioSourceProvider.h"

#if ENABLE(WEB_AUDIO) && ENABLE(MEDIA_STREAM) && defined(METROSURF)

#include "AudioBus.h"
#include "AudioSourceProviderClient.h"
#include "AudioStreamData.h"
#include <wtf/MainThread.h>

namespace WebCore {

MediaStreamTrackAudioSourceProvider::MediaStreamTrackAudioSourceProvider(MediaStreamTrackPrivate& track)
    : m_track(track)
    , m_source(track.source())
{
}

MediaStreamTrackAudioSourceProvider::~MediaStreamTrackAudioSourceProvider()
{
    if (m_isConnected)
        m_source->removeAudioSampleObserver(*this);
}

void MediaStreamTrackAudioSourceProvider::setClient(WeakPtr<AudioSourceProviderClient>&& client)
{
    ASSERT(isMainThread());
    m_client = WTF::move(client);
    bool shouldBeConnected = !!m_client;
    if (std::exchange(m_isConnected, shouldBeConnected) == shouldBeConnected)
        return;
    RefPtr track = m_track.get();
    if (!shouldBeConnected) {
        if (track)
            track->removeObserver(*this);
        m_source->removeAudioSampleObserver(*this);
        return;
    }
    if (track) {
        m_isEnabled = track->enabled();
        track->addObserver(*this);
    }
    m_source->addAudioSampleObserver(*this);
}

void MediaStreamTrackAudioSourceProvider::audioSamplesAvailable(const MediaTime&, const PlatformAudioData& platformData, const AudioStreamDescription& description, size_t frames)
{
    if (!m_isEnabled)
        return;
    auto& data = toAudioStreamData(platformData);
    if (!m_ring.write(data, description.sampleRate(), frames))
        return;
    m_sampleRate = description.sampleRate();
    callOnMainThread([protectedThis = Ref { *this }, channels = data.channels.size(), sampleRate = description.sampleRate()] {
        if (protectedThis->m_client)
            protectedThis->m_client->setFormat(channels, sampleRate);
    });
}

void MediaStreamTrackAudioSourceProvider::provideInput(AudioBus& bus, size_t frames)
{
    Vector<std::span<float>, 2> outputs;
    for (unsigned i = 0; i < bus.numberOfChannels(); ++i)
        outputs.append(bus.channel(i)->mutableSpan().first(frames));
    if (!m_sampleRate || !m_ring.read(outputs.mutableSpan(), frames, m_sampleRate))
        bus.zero();
}

}

#endif
