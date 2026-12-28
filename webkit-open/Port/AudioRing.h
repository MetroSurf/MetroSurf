
#pragma once

#if defined(METROSURF)

#include <WebCore/AudioStreamData.h>
#include <wtf/Lock.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>

namespace WebCore {

class AudioRing {
    WTF_MAKE_NONCOPYABLE(AudioRing);
public:
    AudioRing() = default;

    bool write(const AudioStreamData& data, double sampleRate, size_t frames)
    {
        if (data.channels.isEmpty() || sampleRate <= 0)
            return false;
        Locker locker { m_lock };
        bool isNewFormat = m_sampleRate != sampleRate || m_channels.size() != data.channels.size();
        if (isNewFormat) {
            m_sampleRate = sampleRate;
            m_channels.clear();
            for (size_t i = 0; i < data.channels.size(); ++i)
                m_channels.append(Vector<float>(FillWith { }, static_cast<size_t>(sampleRate), 0.f));
            m_written = 0;
            m_read = 0;
            m_isFilling = true;
        }
        size_t capacity = m_channels[0].size();
        frames = std::min(frames, capacity);
        size_t position = m_written % capacity;
        size_t first = std::min(frames, capacity - position);
        for (size_t i = 0; i < m_channels.size(); ++i) {
            memcpySpan(m_channels[i].mutableSpan().subspan(position), data.channels[i].first(first));
            memcpySpan(m_channels[i].mutableSpan(), data.channels[i].subspan(first, frames - first));
        }
        m_written += frames;
        return isNewFormat;
    }

    bool read(std::span<std::span<float>> outputs, size_t frames, double sampleRate)
    {
        if (!m_lock.tryLock())
            return false;
        Locker locker { AdoptLock, m_lock };
        if (m_channels.isEmpty())
            return false;
        double step = m_sampleRate / sampleRate;
        double available = m_written - m_read;
        double needed = frames * step + 1;
        double cushion = m_sampleRate / 25;
        if (available < needed || (m_isFilling && available < needed + cushion)) {
            m_isFilling = true;
            return false;
        }
        m_isFilling = false;
        if (available > needed + 5 * cushion)
            m_read = std::floor(m_written - needed - cushion);

        size_t capacity = m_channels[0].size();
        for (size_t i = 0; i < outputs.size(); ++i) {
            if (i >= m_channels.size() && m_channels.size() > 1) {
                zeroSpan(outputs[i]);
                continue;
            }
            auto& channel = m_channels[std::min(i, m_channels.size() - 1)];
            double position = m_read;
            for (size_t frame = 0; frame < frames; ++frame, position += step) {
                auto whole = static_cast<uint64_t>(position);
                float part = static_cast<float>(position - whole);
                float value = channel[whole % capacity];
                if (part)
                    value += (channel[(whole + 1) % capacity] - value) * part;
                outputs[i][frame] = value;
            }
        }
        m_read += frames * step;
        return true;
    }

private:
    Lock m_lock;
    Vector<Vector<float>> m_channels WTF_GUARDED_BY_LOCK(m_lock);
    double m_sampleRate WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    uint64_t m_written WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    double m_read WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    bool m_isFilling WTF_GUARDED_BY_LOCK(m_lock) { true };
};

}

#endif
