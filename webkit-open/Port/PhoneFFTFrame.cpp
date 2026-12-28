#include "config.h"

#if ENABLE(WEB_AUDIO) && defined(METROSURF)

#include "FFTFrame.h"

#include "RealFFT.h"
#include <array>
#include <atomic>
#include <wtf/Lock.h>
#include <wtf/MathExtras.h>

namespace WebCore {

static constexpr unsigned minimumLog2Size = 2;
static constexpr unsigned maximumLog2Size = 24;

static const RealFFT& fftForSize(unsigned log2Size)
{
    static std::array<std::atomic<RealFFT*>, maximumLog2Size + 1> tables;
    static Lock lock;
    RELEASE_ASSERT(log2Size >= minimumLog2Size && log2Size <= maximumLog2Size);
    auto& entry = tables[log2Size];
    if (auto* table = entry.load(std::memory_order_acquire))
        return *table;
    Locker locker { lock };
    if (!entry.load(std::memory_order_relaxed))
        entry.store(new RealFFT(log2Size), std::memory_order_release);
    return *entry.load(std::memory_order_relaxed);
}

FFTFrame::FFTFrame(unsigned fftSize)
    : m_FFTSize(fftSize)
    , m_log2FFTSize(static_cast<unsigned>(log2(fftSize)))
    , m_realData(fftSize / 2)
    , m_imagData(fftSize / 2)
    , m_scratch(fftSize)
{
    ASSERT(1UL << m_log2FFTSize == m_FFTSize);
    fftForSize(m_log2FFTSize);
}

FFTFrame::FFTFrame()
    : m_FFTSize(0)
    , m_log2FFTSize(0)
{
}

FFTFrame::FFTFrame(const FFTFrame& frame)
    : m_FFTSize(frame.m_FFTSize)
    , m_log2FFTSize(frame.m_log2FFTSize)
    , m_realData(frame.m_FFTSize / 2)
    , m_imagData(frame.m_FFTSize / 2)
    , m_scratch(frame.m_FFTSize)
{
    memcpySpan(m_realData.span(), frame.m_realData.span());
    memcpySpan(m_imagData.span(), frame.m_imagData.span());
}

FFTFrame::~FFTFrame() = default;

void FFTFrame::initialize()
{
}

void FFTFrame::doFFT(std::span<const float> data)
{
    RELEASE_ASSERT(data.size() >= m_FFTSize);
    fftForSize(m_log2FFTSize).forward(data.data(), m_realData.span().data(), m_imagData.span().data());
}

void FFTFrame::doInverseFFT(std::span<float> data)
{
    RELEASE_ASSERT(data.size() >= m_FFTSize);
    fftForSize(m_log2FFTSize).inverse(m_realData.span().data(), m_imagData.span().data(), data.data(), m_scratch.span().data());
}

int FFTFrame::minFFTSize()
{
    return 1 << minimumLog2Size;
}

int FFTFrame::maxFFTSize()
{
    return 1 << maximumLog2Size;
}

}

#endif
