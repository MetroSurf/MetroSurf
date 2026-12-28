#pragma once

#if USE(SKIA) && USE(COORDINATED_GRAPHICS) && defined(METROSURF)

#include "CoordinatedTileBuffer.h"
#include "IntSize.h"

class SkPicture;
struct SkRect;

namespace WebCore {

CoordinatedAcceleratedTileBuffer::PhoneContent tileContent(const SkPicture&, const IntSize& tileSize, const SkRect& area, const IntSize& offset, bool wantsOpacity);

}

#endif
