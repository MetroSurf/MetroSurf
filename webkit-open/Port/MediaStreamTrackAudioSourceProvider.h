
#pragma once

#if ENABLE(WEB_AUDIO) && ENABLE(MEDIA_STREAM) && defined(METROSURF)

#include "AudioRing.h"
#include "MediaStreamTrackPrivate.h"
#include "RealtimeMediaSource.h"
#include "WebAudioSourceProvider.h"
#include <wtf/CheckedRef.h>

namespace WebCore {

class MediaStreamTrackAudioSourceProvider final
    : public WebAudioSourceProvider
    , MediaStreamTrackPrivateObserver
    , RealtimeMediaSource::AudioSampleObserver
    , public CanMakeCheckedPtr<MediaStreamTrackAudioSourceProvider> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(MediaStreamTrackAudioSourceProvider);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(MediaStreamTrackAudioSourceProvider);
public:
    static Ref<MediaStreamTrackAudioSourceProvider> create(MediaStreamTrackPrivate& track) { return adoptRef(*new MediaStreamTrackAudioSourceProvider(track)); }
    ~MediaStreamTrackAudioSourceProvider();

    void ref() const final { WebAudioSourceProvider::ref(); }
    void deref() const final { WebAudioSourceProvider::deref(); }

private:
    explicit MediaStreamTrackAudioSourceProvider(MediaStreamTrackPrivate&);

    uint32_t checkedPtrCount() const final { return CanMakeCheckedPtr::checkedPtrCount(); }
    uint32_t checkedPtrCountWithoutThreadCheck() const final { return CanMakeCheckedPtr::checkedPtrCountWithoutThreadCheck(); }
    void incrementCheckedPtrCount() const final { CanMakeCheckedPtr::incrementCheckedPtrCount(); }
    void decrementCheckedPtrCount() const final { CanMakeCheckedPtr::decrementCheckedPtrCount(); }
    void setDidBeginCheckedPtrDeletion() final { CanMakeCheckedPtr::setDidBeginCheckedPtrDeletion(); }

    void provideInput(AudioBus&, size_t) final;
    void setClient(WeakPtr<AudioSourceProviderClient>&&) final;

    void trackEnded(MediaStreamTrackPrivate&) final { }
    void trackMutedChanged(MediaStreamTrackPrivate&) final { }
    void trackSettingsChanged(MediaStreamTrackPrivate&) final { }
    void trackEnabledChanged(MediaStreamTrackPrivate& track) final { m_isEnabled = track.enabled(); }

    void audioSamplesAvailable(const MediaTime&, const PlatformAudioData&, const AudioStreamDescription&, size_t) final;

    WeakPtr<AudioSourceProviderClient> m_client;
    WeakPtr<MediaStreamTrackPrivate> m_track;
    const Ref<RealtimeMediaSource> m_source;
    bool m_isConnected { false };
    std::atomic<bool> m_isEnabled { true };

    AudioRing m_ring;
    std::atomic<double> m_sampleRate { 0 };
};

}

#endif
