/*
 * Copyright (C) 2024 Igalia S.L.
 * Copyright (C) 2012 Nokia Corporation and/or its subsidiary(-ies)
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#pragma once

#if USE(COORDINATED_GRAPHICS)
#include "FloatRect.h"
#include "IntRect.h"
#include <optional>
#include <wtf/Vector.h>
#if defined(METROSURF) && USE(SKIA)
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkRefCnt.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
class GrDeferredDisplayList;
class SkSurface;
#endif

namespace WebCore {
class BitmapTexture;
class CoordinatedTileBuffer;

class CoordinatedBackingStoreTile {
public:
    explicit CoordinatedBackingStoreTile(float scale = 1);
    ~CoordinatedBackingStoreTile();

    BitmapTexture& texture() const { ASSERT(canBePainted()); return *m_texture; }
    float scale() const { return m_scale; }
    const FloatRect& rect() const LIFETIME_BOUND { return m_rect; }

    struct Update {
        Ref<CoordinatedTileBuffer> buffer;
        IntRect sourceRect;
        IntRect tileRect;
        IntPoint bufferOffset;
    };
    void addUpdate(Update&&);

    void processPendingUpdates();
#if defined(METROSURF)
    bool hasPendingUpdates() const { return !m_updates.isEmpty(); }
    FloatRect pendingRect() const;
    bool stagePendingUpdates();
    void showStaged();
    bool isStaged() const { return m_isStaged; }
#endif

    bool canBePainted() const { return !!m_texture; }
#if defined(METROSURF)
    std::optional<uint32_t> phonePlainColor() const { return m_texture ? std::nullopt : m_plainColor; }
    bool phoneHasContent() const { return m_texture || m_plainColor; }
    bool phoneIsOpaque() const { return m_isOpaque; }
#endif

private:
    void ensureTexture(const IntSize&, CoordinatedTileBuffer&);
#if defined(METROSURF) && USE(SKIA)
    void playDisplayList(const IntSize&, CoordinatedTileBuffer&, Function<bool(SkSurface&)>&&);
#endif

    RefPtr<BitmapTexture> m_texture;
    Vector<Update> m_updates;
    float m_scale { 1. };
    FloatRect m_rect;
#if defined(METROSURF)
    RefPtr<BitmapTexture> m_stagedTexture;
    FloatRect m_stagedRect;
    bool m_isStaged { false };
    std::optional<uint32_t> m_plainColor;
    std::optional<uint32_t> m_stagedPlainColor;
    bool m_isOpaque { false };
    bool m_stagedIsOpaque { false };
#endif
};

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS)
