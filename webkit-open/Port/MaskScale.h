
#pragma once

#include "FloatSize.h"
#include <cmath>

namespace WebCore {

inline void limitMaskScale(const FloatSize& size, FloatSize& scale)
{
    static constexpr float maximumPixels = 1.5f * 1024 * 1024;
    float pixels = size.width() * scale.width() * size.height() * scale.height();
    if (pixels > maximumPixels)
        scale.scale(std::sqrt(maximumPixels / pixels));
}

}
