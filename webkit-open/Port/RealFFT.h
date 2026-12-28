
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#define REALFFT_NEON 1
#endif

namespace WebCore {

class RealFFT {
public:
    explicit RealFFT(unsigned log2Size)
        : m_half(static_cast<size_t>(1) << (log2Size - 1))
        , m_reversed(m_half)
        , m_stageCos(m_half)
        , m_stageSin(m_half)
        , m_cos(m_half / 2 + 1)
        , m_sin(m_half / 2 + 1)
    {
        for (size_t i = 1; i < m_half; ++i)
            m_reversed[i] = static_cast<uint32_t>((m_reversed[i / 2] / 2) | (i & 1 ? m_half / 2 : 0));
        for (size_t n = 1; n < m_half; n *= 2) {
            for (size_t k = 0; k < n; ++k) {
                double angle = -3.14159265358979323846 * static_cast<double>(k) / static_cast<double>(n);
                m_stageCos[n + k] = static_cast<float>(std::cos(angle));
                m_stageSin[n + k] = static_cast<float>(std::sin(angle));
            }
        }
        for (size_t k = 0; k <= m_half / 2; ++k) {
            double angle = -3.14159265358979323846 * static_cast<double>(k) / static_cast<double>(m_half);
            m_cos[k] = static_cast<float>(std::cos(angle));
            m_sin[k] = static_cast<float>(std::sin(angle));
        }
    }

    void forward(const float* data, float* real, float* imag) const
    {
        for (size_t i = 0; i < m_half; ++i) {
            real[i] = data[2 * i];
            imag[i] = data[2 * i + 1];
        }
        transform(real, imag);
        float dc = real[0];
        float nyquist = imag[0];
        real[0] = dc + nyquist;
        imag[0] = dc - nyquist;
        for (size_t k = 1, m = m_half - 1; k <= m; ++k, --m) {
            float evenReal = (real[k] + real[m]) * 0.5f;
            float evenImag = (imag[k] - imag[m]) * 0.5f;
            float oddReal = (imag[k] + imag[m]) * 0.5f;
            float oddImag = (real[m] - real[k]) * 0.5f;
            float turnedReal = m_cos[k] * oddReal - m_sin[k] * oddImag;
            float turnedImag = m_cos[k] * oddImag + m_sin[k] * oddReal;
            real[k] = evenReal + turnedReal;
            imag[k] = evenImag + turnedImag;
            real[m] = evenReal - turnedReal;
            imag[m] = turnedImag - evenImag;
        }
    }

    void inverse(const float* real, const float* imag, float* data, float* scratch) const
    {
        float* workReal = scratch;
        float* workImag = scratch + m_half;
        workReal[0] = (real[0] + imag[0]) * 0.5f;
        workImag[0] = (real[0] - imag[0]) * 0.5f;
        for (size_t k = 1, m = m_half - 1; k <= m; ++k, --m) {
            float evenReal = (real[k] + real[m]) * 0.5f;
            float evenImag = (imag[k] - imag[m]) * 0.5f;
            float differenceReal = (real[k] - real[m]) * 0.5f;
            float differenceImag = (imag[k] + imag[m]) * 0.5f;
            float oddReal = m_cos[k] * differenceReal + m_sin[k] * differenceImag;
            float oddImag = m_cos[k] * differenceImag - m_sin[k] * differenceReal;
            workReal[k] = evenReal - oddImag;
            workImag[k] = evenImag + oddReal;
            workReal[m] = evenReal + oddImag;
            workImag[m] = oddReal - evenImag;
        }
        transform(workImag, workReal);
        float scale = 1.0f / static_cast<float>(m_half);
        for (size_t i = 0; i < m_half; ++i) {
            data[2 * i] = workReal[i] * scale;
            data[2 * i + 1] = workImag[i] * scale;
        }
    }

private:
    void transform(float* real, float* imag) const
    {
        for (size_t i = 0; i < m_half; ++i) {
            size_t j = m_reversed[i];
            if (i < j) {
                std::swap(real[i], real[j]);
                std::swap(imag[i], imag[j]);
            }
        }
        for (size_t n = 1; n < m_half; n *= 2) {
            const float* cosines = &m_stageCos[n];
            const float* sines = &m_stageSin[n];
            for (size_t block = 0; block < m_half; block += 2 * n) {
                float* real1 = real + block;
                float* imag1 = imag + block;
                float* real2 = real1 + n;
                float* imag2 = imag1 + n;
                size_t k = 0;
#if REALFFT_NEON
                for (; k + 4 <= n; k += 4) {
                    float32x4_t c = vld1q_f32(cosines + k);
                    float32x4_t s = vld1q_f32(sines + k);
                    float32x4_t r2 = vld1q_f32(real2 + k);
                    float32x4_t i2 = vld1q_f32(imag2 + k);
                    float32x4_t r = vmlsq_f32(vmulq_f32(r2, c), i2, s);
                    float32x4_t i = vmlaq_f32(vmulq_f32(r2, s), i2, c);
                    float32x4_t r1 = vld1q_f32(real1 + k);
                    float32x4_t i1 = vld1q_f32(imag1 + k);
                    vst1q_f32(real1 + k, vaddq_f32(r1, r));
                    vst1q_f32(imag1 + k, vaddq_f32(i1, i));
                    vst1q_f32(real2 + k, vsubq_f32(r1, r));
                    vst1q_f32(imag2 + k, vsubq_f32(i1, i));
                }
#endif
                for (; k < n; ++k) {
                    float r = real2[k] * cosines[k] - imag2[k] * sines[k];
                    float i = real2[k] * sines[k] + imag2[k] * cosines[k];
                    real2[k] = real1[k] - r;
                    imag2[k] = imag1[k] - i;
                    real1[k] += r;
                    imag1[k] += i;
                }
            }
        }
    }

    size_t m_half;
    std::vector<uint32_t> m_reversed;
    std::vector<float> m_stageCos;
    std::vector<float> m_stageSin;
    std::vector<float> m_cos;
    std::vector<float> m_sin;
};

}
