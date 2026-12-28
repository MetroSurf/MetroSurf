/*
 Copyright (C) 2012 Nokia Corporation and/or its subsidiary(-ies)

 This library is free software; you can redistribute it and/or
 modify it under the terms of the GNU Library General Public
 License as published by the Free Software Foundation; either
 version 2 of the License, or (at your option) any later version.

 This library is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 Library General Public License for more details.

 You should have received a copy of the GNU Library General Public License
 along with this library; see the file COPYING.LIB.  If not, write to
 the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "CoordinatedBackingStore.h"

#include "PhoneGraphics.h"
#if USE(COORDINATED_GRAPHICS)
#include "BitmapTexture.h"
#include "CoordinatedTileBuffer.h"
#include "GraphicsLayer.h"
#include "TextureMapper.h"
#include "TextureMapperFlags.h"
#include <wtf/SystemTracing.h>
#include <atomic>

namespace WebCore {


void CoordinatedBackingStore::createTile(uint32_t id)
{
    m_tiles.add(id, CoordinatedBackingStoreTile(m_scale));
}

void CoordinatedBackingStore::removeTile(uint32_t id)
{
    ASSERT(m_tiles.contains(id));
    m_tiles.remove(id);
}

void CoordinatedBackingStore::updateTile(uint32_t id, const IntRect& sourceRect, const IntRect& tileRect, Ref<CoordinatedTileBuffer>&& buffer, const IntPoint& offset)
{
    auto it = m_tiles.find(id);
    ASSERT(it != m_tiles.end());
    it->value.addUpdate({ WTF::move(buffer), sourceRect, tileRect, offset });
    m_hasPendingTileUpdates = true;
}

void CoordinatedBackingStore::processPendingUpdates()
{
    if (!m_hasPendingTileUpdates)
        return;

#if defined(METROSURF)
    showStagedTiles();
#endif
    for (auto& tile : m_tiles.values())
        tile.processPendingUpdates();

    m_hasPendingTileUpdates = false;
}

#if defined(METROSURF)

bool CoordinatedBackingStore::phoneProcessPendingUpdates(const std::optional<FloatRect>& rect, bool onlyBlank, MonotonicTime deadline, bool& didUpdateTile)
{
    if (!m_hasPendingTileUpdates)
        return true;

    bool skippedTiles = false;
    bool hasStagedTiles = false;
    Vector<std::pair<FloatRect, CoordinatedBackingStoreTile*>, 32> tiles;
    for (auto& tile : m_tiles.values()) {
        hasStagedTiles = hasStagedTiles || tile.isStaged();
        if (!tile.hasPendingUpdates())
            continue;
        auto tileRect = tile.pendingRect();
        if ((onlyBlank && tile.phoneHasContent()) || (rect && !tileRect.intersects(*rect))) {
            skippedTiles = true;
            continue;
        }
        tiles.append({ tileRect, &tile });
    }
    std::ranges::sort(tiles, [](auto& a, auto& b) {
        return a.first.y() != b.first.y() ? a.first.y() < b.first.y() : a.first.x() < b.first.x();
    });

    static Seconds averageTileTime = 8_ms;
    bool changesTogether = rect && !onlyBlank;
    auto start = MonotonicTime::now();
    bool isStaging = changesTogether && (hasStagedTiles || (tiles.size() > 1 && start + averageTileTime * tiles.size() > deadline));
    if (!isStaging && hasStagedTiles && !onlyBlank)
        showStagedTiles();

    static constexpr Seconds longestStaging = 500_ms;
    bool outOfTime = false;
    for (auto& [tileRect, tile] : tiles) {
        auto tileStart = MonotonicTime::now();
        if (didUpdateTile && tileStart >= deadline && (isStaging || !changesTogether)) {
            outOfTime = true;
            break;
        }
        if (isStaging) {
            if (!hasStagedTiles)
                m_stagingStartTime = tileStart;
            hasStagedTiles = tile->stagePendingUpdates() || hasStagedTiles;
        } else
            tile->processPendingUpdates();
        flushTileUpdate();
        didUpdateTile = true;
        averageTileTime = averageTileTime * 0.9 + (MonotonicTime::now() - tileStart) * 0.1;
    }
    if (isStaging && hasStagedTiles && (!outOfTime || MonotonicTime::now() - m_stagingStartTime > longestStaging))
        showStagedTiles();
    if (outOfTime)
        return false;
    m_hasPendingTileUpdates = skippedTiles || (onlyBlank && hasStagedTiles);
    return true;
}

void CoordinatedBackingStore::showStagedTiles()
{
    for (auto& tile : m_tiles.values())
        tile.showStaged();
}
#endif

void CoordinatedBackingStore::resize(const FloatSize& size, float scale)
{
    m_size = size;
    m_scale = scale;
}

void CoordinatedBackingStore::paintToTextureMapper(TextureMapper& textureMapper, const FloatRect& targetRect, const TransformationMatrix& transform, float opacity)
{
    if (m_tiles.isEmpty())
        return;

    ASSERT(!m_size.isZero());
    FloatRect layerRect = { { }, m_size };
    TransformationMatrix adjustedTransform = transform * TransformationMatrix::rectToRect(layerRect, targetRect);

#if ENABLE(DAMAGE_TRACKING)
    const auto& frameDamage = textureMapper.damage();
    const auto canUseDamageToDrawTextureFragment = [&]() {
        return frameDamage
            && !frameDamage->isEmpty()
            && frameDamage->mode() != Damage::Mode::Full
            && adjustedTransform.isIdentity()
            && opacity == 1.0;
    }();
#endif

#if defined(METROSURF)
    FloatRect screen = textureMapper.clipBounds();
#endif

    for (const auto& tile : m_tiles.values()) {
        ASSERT(tile.scale() == m_scale);
#if defined(METROSURF)
        if (!tile.phoneHasContent())
            continue;
        if (TextureMapper::isOutside(screen, adjustedTransform, tile.rect()))
            continue;
#endif
        const auto allEdgesExposed = allTileEdgesExposed(layerRect, tile.rect()) ? TextureMapper::AllEdgesExposed::Yes : TextureMapper::AllEdgesExposed::No;
#if defined(METROSURF)
        if (auto plainColor = tile.phonePlainColor()) {
            if (opacity == 1 && *plainColor)
                textureMapper.drawPlainTile(tile.rect(), adjustedTransform, asSRGBA(PackedColor::ARGB { *plainColor }), allEdgesExposed);
            else if (*plainColor)
                textureMapper.drawSolidColor(tile.rect(), adjustedTransform, Color { asSRGBA(PackedColor::ARGB { *plainColor }) }.colorWithAlphaMultipliedBy(opacity), true, allEdgesExposed);
            continue;
        }
        if (tile.phoneIsOpaque() && !tile.texture().filterOperation()) {
            textureMapper.drawOpaqueTexture(tile.texture(), tile.rect(), adjustedTransform, opacity, allEdgesExposed);
            continue;
        }
#endif

#if ENABLE(DAMAGE_TRACKING)
        if (canUseDamageToDrawTextureFragment && allEdgesExposed == TextureMapper::AllEdgesExposed::No && tile.texture().isOpaque() && !tile.texture().filterOperation()) {
            const auto tileDamageRect = intersection(tile.rect(), frameDamage->bounds());
            if (!tileDamageRect.isEmpty()) {
                const auto sourceRect = FloatRect { FloatPoint { tileDamageRect.location() - tile.rect().location() }, tileDamageRect.size() };
                textureMapper.drawTextureFragment(tile.texture(), sourceRect, tileDamageRect);
            }

            continue;
        }
#endif
        textureMapper.drawTexture(tile.texture(), tile.rect(), adjustedTransform, opacity, allEdgesExposed);
    }

}

void CoordinatedBackingStore::drawBorder(TextureMapper& textureMapper, const Color& borderColor, float borderWidth, const FloatRect& targetRect, const TransformationMatrix& transform)
{
    ASSERT(!m_size.isZero());
    FloatRect layerRect = { { }, m_size };
    TransformationMatrix adjustedTransform = transform * TransformationMatrix::rectToRect(layerRect, targetRect);
    for (const auto& tile : m_tiles.values())
        textureMapper.drawBorder(borderColor, borderWidth, tile.rect(), adjustedTransform);
}

void CoordinatedBackingStore::drawRepaintCounter(TextureMapper& textureMapper, int repaintCount, const Color& borderColor, const FloatRect& targetRect, const TransformationMatrix& transform)
{
    ASSERT(!m_size.isZero());
    FloatRect layerRect = { { }, m_size };
    TransformationMatrix adjustedTransform = transform * TransformationMatrix::rectToRect(layerRect, targetRect);
    for (const auto& tile : m_tiles.values())
        textureMapper.drawNumber(repaintCount, borderColor, tile.rect().location(), adjustedTransform);
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS)
