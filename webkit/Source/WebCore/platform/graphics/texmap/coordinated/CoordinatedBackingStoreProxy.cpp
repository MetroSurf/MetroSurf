/*
 * Copyright (C) 2010-2012 Nokia Corporation and/or its subsidiary(-ies)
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

#include "config.h"
#include "CoordinatedBackingStoreProxy.h"

#include "PhoneGraphics.h"
#include "PageHooks.h"
#if USE(COORDINATED_GRAPHICS)
#include "CoordinatedAnimatedBackingStoreClient.h"
#include "CoordinatedPlatformLayer.h"
#include "CoordinatedTileBuffer.h"
#include "GraphicsLayerCoordinated.h"
#include "PlatformDisplay.h"
#include "ProcessCapabilities.h"
#include <wtf/CheckedArithmetic.h>
#include <wtf/MathExtras.h>
#include <wtf/MemoryPressureHandler.h>
#include <wtf/SystemTracing.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>

#if USE(SKIA)
#include "SkiaPaintingEngine.h"
#include "SkiaRecordingResult.h"
#endif

#if USE(CAIRO)
#include "CairoPaintingContext.h"
#include "CairoPaintingEngine.h"
#endif

namespace WebCore {

#if defined(METROSURF)
WEBCORE_EXPORT std::atomic<int> g_tileCoverPercent { 500 };
WEBCORE_EXPORT std::atomic<int> g_tileRowsPerUpdate { 4 };
WEBCORE_EXPORT std::atomic<size_t> g_tileCoverBytes { 24 * MB };
WEBCORE_EXPORT std::atomic<size_t> g_tileTotalBytes { 32 * MB };
static std::atomic<int> s_layersSharingTileBudget;
#endif

WTF_MAKE_TZONE_ALLOCATED_IMPL(CoordinatedBackingStoreProxy);

static uint32_t generateTileID()
{
    static uint32_t id = 0;
    // We may get a zero ID due to wrap-around on overflow.
    if (++id)
        return id;
    return ++id;
}

CoordinatedBackingStoreProxy::Update::~Update() = default;

void CoordinatedBackingStoreProxy::Update::appendUpdate(Vector<uint32_t>&& tilesToCreate, Vector<TileUpdate>&& tilesToUpdate, Vector<uint32_t>&& tilesToRemove)
{
    // Remove any creations or updates previously registered for tiles that are going to be removed now.
    if (!tilesToRemove.isEmpty() && (!m_tilesToCreate.isEmpty() || !m_tilesToUpdate.isEmpty())) {
        Vector<uint32_t, 8> createdTilesRemoved;
        for (const auto& tileID : tilesToRemove) {
            if (m_tilesToCreate.removeAll(tileID))
                createdTilesRemoved.append(tileID);
            m_tilesToUpdate.removeAllMatching([tileID](auto& update) {
                return update.tileID == tileID;
            });
        }

        // Remove the removals of tiles also registered to be created.
        for (const auto& tileID : createdTilesRemoved)
            tilesToRemove.removeFirst(tileID);
    }

    if (m_tilesToCreate.isEmpty())
        m_tilesToCreate = WTF::move(tilesToCreate);
    else
        m_tilesToCreate.appendVector(WTF::move(tilesToCreate));

    if (m_tilesToUpdate.isEmpty())
        m_tilesToUpdate = WTF::move(tilesToUpdate);
    else
        m_tilesToUpdate.appendVector(WTF::move(tilesToUpdate));

    if (m_tilesToRemove.isEmpty())
        m_tilesToRemove = WTF::move(tilesToRemove);
    else
        m_tilesToRemove.appendVector(WTF::move(tilesToRemove));
}

void CoordinatedBackingStoreProxy::Update::waitUntilPaintingComplete()
{
    for (auto& update : m_tilesToUpdate)
        update.buffer->waitUntilPaintingComplete();
}

Ref<CoordinatedBackingStoreProxy> CoordinatedBackingStoreProxy::create()
{
    return adoptRef(*new CoordinatedBackingStoreProxy());
}

CoordinatedBackingStoreProxy::~CoordinatedBackingStoreProxy()
{
    ASSERT(!m_animatedBackingStoreClient);
#if defined(METROSURF)
    if (m_sharesTileBudget)
        --s_layersSharingTileBudget;
#endif
}

void CoordinatedBackingStoreProxy::invalidate()
{
    setAffectedByTransformAnimation(false);
}

void CoordinatedBackingStoreProxy::setAffectedByTransformAnimation(bool affectedByTransformAnimation)
{
    if (affectedByTransformAnimation && !m_animatedBackingStoreClient)
        m_animatedBackingStoreClient = CoordinatedAnimatedBackingStoreClient::create();
    else if (!affectedByTransformAnimation && m_animatedBackingStoreClient) {
        m_animatedBackingStoreClient->invalidate();
        m_animatedBackingStoreClient = nullptr;
    }
}


static constexpr auto quietTime = 300_ms;
static constexpr auto longestWait = 2_s;
static constexpr auto scrollingTime = 1_s;

bool CoordinatedBackingStoreProxy::postponesFarTiles() const
{
    if (m_visibleRect.isEmpty() || MonotonicTime::now() - m_lastScrollTime < scrollingTime)
        return false;
    return timeUntilFarTiles() > 0_s;
}

Seconds CoordinatedBackingStoreProxy::timeUntilFarTiles() const
{
    auto time = m_lastChangeTime + quietTime;
    if (m_farTilesWaitSince)
        time = std::min(time, m_farTilesWaitSince + longestWait);
    return std::max(0_s, time - MonotonicTime::now());
}

bool CoordinatedBackingStoreProxy::isFarFromVisibleRect(const Tile& tile) const
{
    auto nearRect = m_visibleRect;
    nearRect.inflateX(m_visibleRect.width() / 2);
    nearRect.inflateY(m_visibleRect.height() / 2);
    return !tile.rect.intersects(nearRect);
}

OptionSet<CoordinatedBackingStoreProxy::UpdateResult> CoordinatedBackingStoreProxy::updateIfNeeded(const IntRect& unscaledVisibleRect, const FloatSize& unscaledSize, const FloatRect& unscaledViewportRect, float contentsScale, bool contentsOpaque, bool shouldCreateAndDestroyTiles, const Vector<IntRect, 1>& dirtyRegion, Damage& damage, CoordinatedPlatformLayer& layer)
{
    assertIsMainThread();
    ASSERT(layer.owner());
    Vector<uint32_t> tilesToCreate;
    Vector<uint32_t> tilesToRemove;
    auto viewportSize = enclosingIntRect(unscaledViewportRect).size();
#if defined(METROSURF)
    viewportSize.scale(std::min(contentsScale, layer.owner()->deviceScaleFactor()));
#else
    viewportSize.scale(contentsScale);
#endif
    if (shouldCreateAndDestroyTiles)
        createOrDestroyTiles(unscaledVisibleRect, IntRect { { }, IntSize(unscaledSize) }, viewportSize, contentsScale, layer.maxTextureSize(), damage, tilesToCreate, tilesToRemove);

    if (m_animatedBackingStoreClient)
        m_animatedBackingStoreClient->update(layer.owner(), unscaledViewportRect, m_coverRect, unscaledSize, contentsScale);

    if (!m_tiles.isEmpty())
        invalidateRegion(dirtyRegion);

    OptionSet<UpdateResult> result;
    if (m_pendingTileCreation)
        result.add(UpdateResult::TilesPending);

    // Update the dirty tiles.
    IntRect tileDirtyRectUnion;
    unsigned dirtyTilesCount = 0;
    if (!dirtyRegion.isEmpty())
        m_lastChangeTime = MonotonicTime::now();
    bool postponesFar = postponesFarTiles();
    if (!postponesFar)
        m_farTilesWaitSince = { };
    for (auto& tile : m_tiles.values()) {
        if (!tile.isDirty())
            continue;

        if (isFarFromVisibleRect(tile)) {
            if (postponesFar) {
                tile.wasPostponed = true;
                result.add(UpdateResult::TilesPostponed);
                if (!m_farTilesWaitSince)
                    m_farTilesWaitSince = MonotonicTime::now();
                continue;
            }
        }
        if (std::exchange(tile.wasPostponed, false)) {
#if ENABLE(DAMAGE_TRACKING)
            damage.add(mapToContents(tile.dirtyRect));
#endif
        }

        tileDirtyRectUnion.unite(tile.dirtyRect);
        ++dirtyTilesCount;
    }


    Vector<Update::TileUpdate> tilesToUpdate;
    if (dirtyTilesCount) {
        WTFBeginSignpost(this, UpdateTiles, "dirty tiles: %u", dirtyTilesCount);

        auto& paintingEngine = layer.client().paintingEngine();

#if USE(SKIA)
        // Record only once the whole layer.
        auto recording = paintingEngine.record(*layer.owner(), tileDirtyRectUnion, contentsOpaque, contentsScale, dirtyTilesCount);
#endif

        unsigned dirtyTileIndex = 0;
        for (auto& tile : m_tiles.values()) {
            if (!tile.isDirty() || tile.wasPostponed)
                continue;

            WTFBeginSignpost(this, UpdateTile, "%u/%u, id: %d, rect: %ix%i+%i+%i, dirty: %ix%i+%i+%i", ++dirtyTileIndex, dirtyTilesCount, tile.id,
                tile.rect.x(), tile.rect.y(), tile.rect.width(), tile.rect.height(), tile.dirtyRect.x(), tile.dirtyRect.y(), tile.dirtyRect.width(), tile.dirtyRect.height());

#if USE(SKIA)
            auto buffer = paintingEngine.replay(*layer.owner(), recording.copyRef(), tile.rect, tile.dirtyRect);
#else
            FloatRect scaledDirtyRect(tile.dirtyRect);
            scaledDirtyRect.scale(1 / contentsScale);

            auto buffer = CoordinatedUnacceleratedTileBuffer::create(tile.dirtyRect.size(), contentsOpaque ? CoordinatedTileBuffer::NoFlags : CoordinatedTileBuffer::SupportsAlpha);
            paintingEngine.paint(*layer.owner(), buffer.get(), tile.dirtyRect, enclosingIntRect(scaledDirtyRect), IntRect { { }, tile.dirtyRect.size() }, contentsScale);
#endif

            IntRect updateRect(tile.dirtyRect);
            updateRect.move(-tile.rect.x(), -tile.rect.y());
            tilesToUpdate.append({ tile.id, tile.rect, WTF::move(updateRect), WTF::move(buffer) });
            tile.markClean();
            result.add(UpdateResult::BuffersChanged);

            WTFEndSignpost(this, UpdateTile);
        }

#if !HAVE(OS_SIGNPOST) && !USE(SYSPROF_CAPTURE)
        UNUSED_VARIABLE(dirtyTileIndex);
#endif

        WTFEndSignpost(this, UpdateTiles);
    }

#if !HAVE(OS_SIGNPOST) && !USE(SYSPROF_CAPTURE)
    UNUSED_VARIABLE(dirtyTilesCount);
#endif

    if (tilesToCreate.isEmpty() && tilesToUpdate.isEmpty() && tilesToRemove.isEmpty())
        return result;

#if defined(METROSURF)
    auto distanceToVisible = [&](const Update::TileUpdate& update) {
        return std::max({ 0, m_visibleRect.y() - update.tileRect.maxY(), update.tileRect.y() - m_visibleRect.maxY() });
    };
    std::ranges::stable_sort(tilesToUpdate, { }, distanceToVisible);
#endif

    result.add(UpdateResult::TilesChanged);
    {
        Locker locker { m_update.lock };
        m_update.pending.appendUpdate(WTF::move(tilesToCreate), WTF::move(tilesToUpdate), WTF::move(tilesToRemove));
    }
    return result;
}

void CoordinatedBackingStoreProxy::invalidateRegion(const Vector<IntRect, 1>& dirtyRegion)
{
    for (const auto& contentsDirtyRect : dirtyRegion) {
        IntRect dirtyRect(mapFromContents(contentsDirtyRect));
        IntRect keepRectFitToTileSize = tileRectForPosition(tilePositionForPoint(m_keepRect.minXMinYCorner()));
        keepRectFitToTileSize.unite(tileRectForPosition(tilePositionForPoint(m_keepRect.maxXMaxYCorner() - IntSize(1, 1))));

        // Only iterate on the part of the rect that we know we might have tiles.
        IntRect coveredDirtyRect = intersection(dirtyRect, keepRectFitToTileSize);
        if (coveredDirtyRect.isEmpty())
            continue;
        forEachTilePositionInRect(coveredDirtyRect, [&](IntPoint&& position) {
            auto it = m_tiles.find(position);
            if (it == m_tiles.end())
                return;

            // Pass the full rect to each tile as coveredDirtyRect might not
            // contain them completely and we don't want partial tile redraws.
            it->value.addDirtyRect(dirtyRect);
        });
    }
}

void CoordinatedBackingStoreProxy::createOrDestroyTiles(const IntRect& unscaledVisibleRect, const IntRect& unscaledContentsRect, const IntSize& viewportSize, float contentsScale, int maxTextureSize, Damage& damage, Vector<uint32_t>& tilesToCreate, Vector<uint32_t>& tilesToRemove)
{
#if !defined(METROSURF)
    float coverAreaMultiplier = MemoryPressureHandler::singleton().isUnderMemoryPressure() ? 1.0f : 2.0f;
#endif
    bool contentsScaleChanged = m_contentsScale != contentsScale;
    m_contentsScale = contentsScale;

    IntRect contentsRect = mapFromContents(unscaledContentsRect);
    IntRect visibleRect = mapFromContents(unscaledVisibleRect);
#if defined(METROSURF)
    bool sharesTileBudget = contentsRect.intersects(visibleRect) && contentsRect.height() > 2 * visibleRect.height();
    if (std::exchange(m_sharesTileBudget, sharesTileBudget) != sharesTileBudget)
        s_layersSharingTileBudget += sharesTileBudget ? 1 : -1;
    bool paintsSideways = !sharesTileBudget || s_layersSharingTileBudget.load() <= 1;
    bool paintsSidewaysChanged = std::exchange(m_paintsSideways, paintsSideways) != paintsSideways;
    float coverAreaMultiplier = g_tileCoverPercent.load() / 100.0f;
    float coverBytes = std::min<float>(g_tileCoverBytes.load(), static_cast<float>(g_tileTotalBytes.load()) / std::max(1, s_layersSharingTileBudget.load()));
    auto pressure = MemoryPressureHandler::singleton().memoryPressureStatus();
    if (pressure >= WTF::SystemMemoryPressureStatus::Critical)
        coverAreaMultiplier = std::min(coverAreaMultiplier, 2.0f);
    else if (pressure >= WTF::SystemMemoryPressureStatus::Warning)
        coverBytes /= 2;
    if (coverAreaMultiplier > 2 && !viewportSize.isEmpty())
        coverAreaMultiplier = std::clamp(coverBytes / (4.0f * viewportSize.width() * viewportSize.height()), 2.0f, coverAreaMultiplier);
#endif
    bool contentsRectChanged = contentsScaleChanged || m_contentsRect != contentsRect;
    bool geometryChanged = contentsRectChanged || m_visibleRect != visibleRect || m_coverAreaMultiplier != coverAreaMultiplier;
#if defined(METROSURF)
    geometryChanged |= paintsSidewaysChanged;
#endif
    if (!geometryChanged && !m_pendingTileCreation)
        return;

    if (geometryChanged) {
        m_contentsRect = contentsRect;
#if defined(METROSURF)
        if (contentsScaleChanged || m_visibleRect.isEmpty() || visibleRect.isEmpty())
            m_scrollDirectionY = 1;
        else if (m_visibleRect.y() != visibleRect.y())
            m_scrollDirectionY = visibleRect.y() > m_visibleRect.y() ? 1 : -1;
        if (!m_visibleRect.isEmpty() && m_visibleRect.location() != visibleRect.location())
            m_lastScrollTime = MonotonicTime::now();
#endif
        m_visibleRect = visibleRect;
        m_coverAreaMultiplier = coverAreaMultiplier;

        bool tileSizeChanged = false;
        if (!m_contentsRect.isEmpty()) {
#if defined(METROSURF)
            if (m_tallestViewport.width() != viewportSize.width() || contentsScaleChanged)
                m_tallestViewport = viewportSize;
            else
                m_tallestViewport.setHeight(std::max(m_tallestViewport.height(), viewportSize.height()));
            auto tileSize = computeTileSize(m_tallestViewport, maxTextureSize);
#else
            auto tileSize = computeTileSize(viewportSize, maxTextureSize);
#endif
            tileSizeChanged = m_tileSize != tileSize;
            m_tileSize = WTF::move(tileSize);
        }

        if (tileSizeChanged || contentsScaleChanged || m_contentsRect.isEmpty()) {
            m_coverRect = { };
            m_keepRect = { };
            if (!m_tiles.isEmpty()) {
                for (const auto& tile : m_tiles.values())
                    tilesToRemove.append(tile.id);
                m_tiles.clear();
            }

            if (m_contentsRect.isEmpty())
                return;
        }
    }

    /* We must compute cover and keep rects using the visibleRect, instead of the rect intersecting the visibleRect with m_contentsRect,
     * because TBS can be used as a backing store of GraphicsLayer and the visible rect usually does not intersect with m_contentsRect.
     * In the below case, the intersecting rect is an empty.
     *
     *  +----------------+
     *  |                |
     *  | m_contentsRect |
     *  |       +--------|----------------------+
     *  |       | HERE   |  cover or keep       |
     *  +----------------+      rect            |
     *          |         +---------+           |
     *          |         | visible |           |
     *          |         |  rect   |           |
     *          |         +---------+           |
     *          |                               |
     *          |                               |
     *          +-------------------------------+
     *
     * We must create or keep the tiles in the HERE region.
     */

    auto [coverRect, keepRect] = computeCoverAndKeepRect();
    m_coverRect = WTF::move(coverRect);
    m_keepRect = WTF::move(keepRect);

    // Drop tiles outside the new keepRect.
    m_tiles.removeIf([&](auto& iter) {
        auto& tile = iter.value;
        if (!tile.rect.intersects(m_keepRect)) {
            tilesToRemove.append(tile.id);
            return true;
        }
        return false;
    });

    // Resize tiles at the edge in case the contents size has changed, but only do so
    // after having dropped tiles outside the keep rect.
    if (contentsRectChanged) {
        m_tiles.removeIf([&](auto& iter) {
            auto& tile = iter.value;
            auto expectedTileRect = tileRectForPosition(iter.key);
            if (expectedTileRect.isEmpty()) {
                tilesToRemove.append(tile.id);
                return true;
            }

            if (expectedTileRect != tile.rect)
                tile.resize(expectedTileRect.size());
            return false;
        });
    }

    if (m_coverRect.isEmpty())
        return;

    // Search for the tile position closest to the viewport center that does not yet contain a tile.
    // Which position is considered the closest depends on the tileDistance function.
    double shortestDistance = std::numeric_limits<double>::infinity();
    IntPoint visibleCenterPosition = tilePositionForPoint(m_visibleRect.center());
    auto tileDistance = [&] (const IntPoint& tilePosition) -> double {
        if (m_visibleRect.intersects(tileRectForPosition(tilePosition)))
            return 0;

#if defined(METROSURF)
        IntPoint firstVisible = tilePositionForPoint(m_visibleRect.location());
        IntPoint lastVisible = tilePositionForPoint({ m_visibleRect.maxX() - 1, m_visibleRect.maxY() - 1 });
        double distance = std::max({ 1, firstVisible.y() - tilePosition.y(), tilePosition.y() - lastVisible.y(), firstVisible.x() - tilePosition.x(), tilePosition.x() - lastVisible.x() });
#else
        double distance = std::max(std::abs(visibleCenterPosition.y() - tilePosition.y()), std::abs(visibleCenterPosition.x() - tilePosition.x()));
#endif
#if defined(METROSURF)
        if ((tilePosition.y() - visibleCenterPosition.y()) * m_scrollDirectionY < 0)
            distance += 0.5;
#endif
        return distance;
    };

    // Cover areas (in tiles) with minimum distance from the visible rect. If the visible rect is
    // not covered already it will be covered first in one go, due to the distance being 0 for tiles
    // inside the visible rect.
    Vector<IntPoint> tilePositionsToCreate;
    unsigned requiredTileCount = 0;
    forEachTilePositionInRect(m_coverRect, [&](IntPoint&& position) {
        if (m_tiles.contains(position))
            return;

        ++requiredTileCount;
        double distance = tileDistance(position);
        if (distance > shortestDistance)
            return;

        if (distance < shortestDistance) {
            tilePositionsToCreate.clear();
            shortestDistance = distance;
        }
        tilePositionsToCreate.append(position);
    });

#if defined(METROSURF)
    if (int rows = g_tileRowsPerUpdate.load(); rows > 1 && requiredTileCount > tilePositionsToCreate.size()) {
        tilePositionsToCreate.clear();
        forEachTilePositionInRect(m_coverRect, [&](IntPoint&& position) {
            if (!m_tiles.contains(position) && tileDistance(position) < shortestDistance + rows)
                tilePositionsToCreate.append(position);
        });
    }
#endif

    if (requiredTileCount) {
        requiredTileCount -= tilePositionsToCreate.size();

        for (const auto& position : tilePositionsToCreate) {
            auto tile = Tile(generateTileID(), tileRectForPosition(position));
#if ENABLE(DAMAGE_TRACKING)
            IntRect unscaledDirtyRect = tile.dirtyRect;
            unscaledDirtyRect.scale(1 / contentsScale);
            damage.add(unscaledDirtyRect);
#else
            UNUSED_PARAM(damage);
#endif
            tilesToCreate.append(tile.id);
            m_tiles.add(position, WTF::move(tile));
        }
    }

    // Re-call createTiles on a timer to cover the visible area with the newest shortest distance.
    m_pendingTileCreation = requiredTileCount;
}

// This is based on the same heuristics used by chromium to compute the tile size.
IntSize CoordinatedBackingStoreProxy::computeTileSize(const IntSize& viewportSize, int maxTextureSize) const
{
    static IntSize overridenTileSize;
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        const char* tileSizeEnv = getenv("WEBKIT_LAYERS_TILE_SIZE");
        if (tileSizeEnv && *tileSizeEnv) {
            auto tokens = String::fromLatin1(tileSizeEnv).split('x');
            if (!tokens.isEmpty()) {
                int width = parseInteger<int>(tokens[0]).value_or(0);
                int height = tokens.size() > 1 ? parseInteger<int>(tokens[1]).value_or(0) : width;
                overridenTileSize = { width, height };
            }

            if (overridenTileSize.isEmpty())
                WTFLogAlways("Invalid value '%s' for WEBKIT_LAYERS_TILE_SIZE, ignoring", tileSizeEnv);
        }
    });
    if (!overridenTileSize.isEmpty())
        return overridenTileSize;

    IntSize tileSize;
#if defined(METROSURF)
    if (SkiaPaintingEngine::paintsTilesOnGPU()) {
#elif USE(SKIA)
    if (ProcessCapabilities::canUseAcceleratedBuffers() && PlatformDisplay::sharedDisplay().skiaGLContext()) {
#else
    if (ProcessCapabilities::canUseAcceleratedBuffers()) {
#endif
        static constexpr int minGPUTileHeight = 256;

        auto gpuTileSize = [&](const IntSize& baseSize) -> IntSize {
            int width = baseSize.width();
            int divisor = 4;
            if (m_contentsRect.width() <= baseSize.width() / 2)
                divisor = 2;
            if (m_contentsRect.width() <= baseSize.width() / 4)
                divisor = 1;
            int height = roundUpToMultipleOfNonPowerOfTwo(divisor, baseSize.height()) / divisor;
            return { width, std::max(height, minGPUTileHeight) };
        };

        IntSize baseSize = viewportSize;
        tileSize = gpuTileSize(baseSize);

        // Use half-width tiles when the contents width is greater than computed tile size.
        if (m_contentsRect.width() > tileSize.width()) {
            baseSize.setWidth((baseSize.width() + 1) / 2);
            tileSize = gpuTileSize(baseSize);
        }
    } else {
        tileSize = { s_defaultCPUTileSize, s_defaultCPUTileSize };

        static constexpr int maxUntiledContentSize = 512;
        // If the contents width is small, increase tile size vertically.
        if (m_contentsRect.width() < tileSize.width())
            tileSize.setHeight(maxUntiledContentSize);
        // If the contents height is small, increase tile size horizontally.
        if (m_contentsRect.height() < tileSize.height())
            tileSize.setWidth(maxUntiledContentSize);
        // If both are less than the untiled content size, use a single tile.
        if (m_contentsRect.width() < maxUntiledContentSize && m_contentsRect.height() < maxUntiledContentSize)
            tileSize = { maxUntiledContentSize, maxUntiledContentSize };
    }

    tileSize.clampToMaximumSize(m_contentsRect.size());
    if (maxTextureSize)
        tileSize.clampToMaximumSize({ maxTextureSize, maxTextureSize });

    return tileSize;
}

void CoordinatedBackingStoreProxy::adjustForContentsRect(IntRect& rect) const
{
#if defined(METROSURF)
    if (m_visibleRect.intersects(m_contentsRect)) {
        if (rect.y() < m_contentsRect.y())
            rect.setY(m_contentsRect.y());
        else if (rect.maxY() > m_contentsRect.maxY())
            rect.setY(std::max(m_contentsRect.y(), m_contentsRect.maxY() - rect.height()));
    }
    rect.intersect(m_contentsRect);
#else
    IntRect bounds = m_contentsRect;
    IntSize candidateSize = rect.size();

    rect.intersect(bounds);

    if (rect.size() == candidateSize)
        return;

    /*
     * In the following case, there is no intersection of the contents rect and the cover rect.
     * Thus the latter should not be inflated.
     *
     *  +----------------+
     *  | m_contentsRect |
     *  +----------------+
     *
     *          +-------------------------------+
     *          |          cover rect           |
     *          |         +---------+           |
     *          |         | visible |           |
     *          |         |  rect   |           |
     *          |         +---------+           |
     *          +-------------------------------+
     */
    if (rect.isEmpty())
        return;

    // Try to create a cover rect of the same size as the candidate, but within content bounds.
    int pixelsCovered = 0;
    if (!WTF::safeMultiply(candidateSize.width(), candidateSize.height(), pixelsCovered))
        pixelsCovered = std::numeric_limits<int>::max();

    if (rect.width() < candidateSize.width())
        rect.inflateY(((pixelsCovered / rect.width()) - rect.height()) / 2);
    if (rect.height() < candidateSize.height())
        rect.inflateX(((pixelsCovered / rect.height()) - rect.width()) / 2);

    rect.intersect(bounds);
#endif
}

std::pair<IntRect, IntRect> CoordinatedBackingStoreProxy::computeCoverAndKeepRect() const
{
    IntRect coverRect = m_visibleRect;
    IntRect keepRect = m_visibleRect;

    // If we cover more that the actual viewport we can be smart about which tiles we choose to render.
    if (m_coverAreaMultiplier > 1) {
        // The initial cover area covers equally in each direction, according to the coverAreaMultiplier.
#if defined(METROSURF)
        if (m_paintsSideways)
            coverRect.inflateX(m_visibleRect.width() * std::min(m_coverAreaMultiplier - 1, 1.0f) / 2);
#else
        coverRect.inflateX(m_visibleRect.width() * (m_coverAreaMultiplier - 1) / 2);
#endif
        coverRect.inflateY(m_visibleRect.height() * (m_coverAreaMultiplier - 1) / 2);
        keepRect = coverRect;
        ASSERT(keepRect.contains(coverRect));
#if defined(METROSURF)
        coverRect.move(0, m_scrollDirectionY * static_cast<int>(m_visibleRect.height() * (m_coverAreaMultiplier - 1) / 4));
#endif
    }

    adjustForContentsRect(coverRect);

    // The keep rect is an inflated version of the cover rect, inflated in tile dimensions.
    keepRect.unite(coverRect);
    keepRect.inflateX(m_tileSize.width() / 2);
    keepRect.inflateY(m_tileSize.height() / 2);
    keepRect.intersect(m_contentsRect);

    ASSERT(coverRect.isEmpty() || keepRect.contains(coverRect));
    return { WTF::move(coverRect), WTF::move(keepRect) };
}

CoordinatedBackingStoreProxy::Update CoordinatedBackingStoreProxy::takePendingUpdate()
{
    Locker locker { m_update.lock };
    return WTF::move(m_update.pending);
}

IntRect CoordinatedBackingStoreProxy::mapToContents(const IntRect& rect) const
{
    return enclosingIntRect(FloatRect(rect.x() / m_contentsScale,
        rect.y() / m_contentsScale,
        rect.width() / m_contentsScale,
        rect.height() / m_contentsScale));
}

IntRect CoordinatedBackingStoreProxy::mapFromContents(const IntRect& rect) const
{
    return enclosingIntRect(FloatRect(rect.x() * m_contentsScale,
        rect.y() * m_contentsScale,
        rect.width() * m_contentsScale,
        rect.height() * m_contentsScale));
}

IntRect CoordinatedBackingStoreProxy::tileRectForPosition(const IntPoint& position) const
{
    IntRect rect(position.x() * m_tileSize.width(),
        position.y() * m_tileSize.height(),
        m_tileSize.width(),
        m_tileSize.height());

    rect.intersect(m_contentsRect);
    return rect;
}

IntPoint CoordinatedBackingStoreProxy::tilePositionForPoint(const IntPoint& point) const
{
    int x = point.x() / m_tileSize.width();
    int y = point.y() / m_tileSize.height();
    return IntPoint(std::max(x, 0), std::max(y, 0));
}

void CoordinatedBackingStoreProxy::forEachTilePositionInRect(const IntRect& rect, Function<void(IntPoint&&)>&& callback)
{
    auto topLeft = tilePositionForPoint(rect.minXMinYCorner());
    auto innerBottomRight = tilePositionForPoint(rect.maxXMaxYCorner() - IntSize(1, 1));
    for (int y = topLeft.y(); y <= innerBottomRight.y(); ++y) {
        for (int x = topLeft.x(); x <= innerBottomRight.x(); ++x)
            callback(IntPoint(x, y));
    }
}

void CoordinatedBackingStoreProxy::waitUntilPaintingComplete()
{
    Locker locker { m_update.lock };
    m_update.pending.waitUntilPaintingComplete();
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS)
