/*
 * Copyright (C) 2024 Igalia S.L.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "CoordinatedSceneState.h"

#if USE(COORDINATED_GRAPHICS)
#include <WebCore/CoordinatedPlatformLayer.h>
#include <WebCore/TextureMapperLayer.h>
#include <atomic>
#include <wtf/MainThread.h>
#include <wtf/MonotonicTime.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {
using namespace WebCore;

WTF_MAKE_TZONE_ALLOCATED_IMPL(CoordinatedSceneState);

CoordinatedSceneState::CoordinatedSceneState()
    : m_rootLayer(CoordinatedPlatformLayer::create())
{
    ASSERT(isMainRunLoop());
}

CoordinatedSceneState::~CoordinatedSceneState()
{
    ASSERT(m_layers.isEmpty());
    ASSERT(m_pendingLayers.isEmpty());
    ASSERT(m_pendingLayersToRemove.isEmpty());
    ASSERT(m_committedLayers.isEmpty());
}

void CoordinatedSceneState::setRootLayerChildren(Vector<Ref<CoordinatedPlatformLayer>>&& children)
{
    ASSERT(isMainRunLoop());

    {
        Locker locker { m_rootLayer->lock() };
        m_rootLayer->setChildren(WTF::move(children));
    }
    m_didChangeLayers = true;
}

void CoordinatedSceneState::addLayer(CoordinatedPlatformLayer& layer)
{
    ASSERT(isMainRunLoop());
    {
        Locker locker { m_layersLock };
        m_layers.add(layer);
    }
    m_didChangeLayers = true;
}

void CoordinatedSceneState::removeLayer(CoordinatedPlatformLayer& layer)
{
    ASSERT(isMainRunLoop());
    {
        Locker locker { m_layersLock };
        m_layers.remove(layer);
    }
    m_layersToRemove.add(layer);
    m_didChangeLayers = true;
}

bool CoordinatedSceneState::flush()
{
    ASSERT(isMainRunLoop());

    bool didChangeLayers = m_didChangeLayers.exchange(false);
    if (didChangeLayers) {
        Locker pendingLayersLock { m_pendingLayersLock };
        {
            Locker locker { m_layersLock };
            m_pendingLayers = m_layers;
        }
        if (m_pendingLayersToRemove.isEmpty())
            m_pendingLayersToRemove = WTF::move(m_layersToRemove);
        else
            m_pendingLayersToRemove.addAll(std::exchange(m_layersToRemove, { }));
    }

    flushPendingState();

    return didChangeLayers;
}

void CoordinatedSceneState::flushPendingState()
{
    Locker stateLock { m_stateLock };
    Locker layersLock { m_layersLock };
    for (Ref layer : m_layers)
        layer->flushPendingState();
}

void CoordinatedSceneState::commitPendingLayers()
{
    ASSERT(!isMainRunLoop());
    Locker pendingLayersLock { m_pendingLayersLock };
    while (!m_pendingLayersToRemove.isEmpty()) {
        auto layer = m_pendingLayersToRemove.takeAny();
        m_uncoveredRect.unite(layer->drawnRect());
        layer->invalidateTarget();
    }

    if (!m_pendingLayers.isEmpty())
        m_committedLayers = WTF::move(m_pendingLayers);
}

#if defined(METROSURF)
__declspec(dllexport) std::atomic<unsigned> g_commitUs[3];
#endif

bool CoordinatedSceneState::flushCompositingState(const OptionSet<CompositionReason>& reasons, bool useSkia, Seconds tileBudget, const FloatRect& screen, Seconds screenBudget, bool updatesWholeScreen, bool* screenIsFilled, bool onlyUrgentTiles, bool contentHasMoved)
{
    auto commitStart = MonotonicTime::now();
    commitPendingLayers();

    {
        Locker stateLock { m_stateLock };
        m_rootLayer->flushPositionChanges(reasons, useSkia);
        for (auto& layer : m_committedLayers)
            layer->flushPositionChanges(reasons, useSkia);
    }

    Vector<Ref<CoordinatedPlatformLayer>, 16> layersWithPendingTileUpdates;
    g_commitUs[0] = (MonotonicTime::now() - commitStart).microsecondsAs<unsigned>();
    Seconds slowestLayer;
    m_rootLayer->flushCompositingState(reasons, useSkia);
    for (auto& layer : m_committedLayers) {
        auto layerStart = MonotonicTime::now();
        layer->flushCompositingState(reasons, useSkia);
        slowestLayer = std::max(slowestLayer, MonotonicTime::now() - layerStart);
        if (layer->hasPendingBackingStoreTileUpdates())
            layersWithPendingTileUpdates.append(Ref { layer });
    }

    g_commitUs[1] = (MonotonicTime::now() - commitStart).microsecondsAs<unsigned>();
    g_commitUs[2] = slowestLayer.microsecondsAs<unsigned>();
    if (tileBudget > 0_s && !useSkia) {
        auto start = MonotonicTime::now();
        if (updatesWholeScreen && !layersWithPendingTileUpdates.isEmpty() && reasons.contains(CompositionReason::RenderingUpdate))
            m_rootLayer->ensureTarget().computeTransforms();
        auto nearScreen = screen;
        nearScreen.inflateY(screen.height());
        if (contentHasMoved) {
            bool didUpdateTile = false;
            for (auto& layer : layersWithPendingTileUpdates)
                layer->phoneProcessPendingBackingStoreTileUpdates(screen, false, start + screenBudget, didUpdateTile);
            auto comingUp = screen;
            comingUp.inflateY(screen.height() / 2);
            auto deadline = MonotonicTime::now() + 40_ms;
            for (auto& layer : layersWithPendingTileUpdates) {
                if (!layer->phoneProcessPendingBackingStoreTileUpdates(comingUp, false, deadline, didUpdateTile))
                    break;
            }
        }
        if (auto uncovered = intersection(std::exchange(m_uncoveredRect, { }), screen); !uncovered.isEmpty() && !contentHasMoved) {
            bool didUpdateTile = false;
            for (auto& layer : layersWithPendingTileUpdates) {
                if (!layer->phoneProcessPendingBackingStoreTileUpdates(uncovered, false, start + 60_ms, didUpdateTile))
                    break;
            }
        }
        struct Pass {
            std::optional<FloatRect> rect;
            bool onlyBlank;
            Seconds budget;
        };
        const Pass passes[] = {
            { screen, !updatesWholeScreen, std::max(tileBudget, screenBudget) },
            { nearScreen, true, updatesWholeScreen ? std::max(tileBudget, 12_ms) : tileBudget + 3_ms },
            { screen, false, tileBudget },
            { std::nullopt, false, tileBudget },
        };
        bool didUpdateTile = false;
        if (screenIsFilled)
            *screenIsFilled = false;
        if (onlyUrgentTiles && !updatesWholeScreen) {
            auto urgent = screen;
            urgent.inflateY(screen.height() * 0.3f);
            bool hasTilesLeft = false;
            for (auto& layer : layersWithPendingTileUpdates) {
                if (!layer->phoneProcessPendingBackingStoreTileUpdates(urgent, true, start + screenBudget, didUpdateTile))
                    return true;
                hasTilesLeft = hasTilesLeft || layer->hasPendingBackingStoreTileUpdates();
            }
            if (screenIsFilled)
                *screenIsFilled = true;
            return hasTilesLeft;
        }
        for (auto& pass : passes) {
            for (auto& layer : layersWithPendingTileUpdates) {
                if (!layer->phoneProcessPendingBackingStoreTileUpdates(pass.rect, pass.onlyBlank, start + pass.budget, didUpdateTile))
                    return true;
            }
            if (screenIsFilled)
                *screenIsFilled = true;
        }
        return false;
    }

    for (auto& layer : layersWithPendingTileUpdates)
        layer->processPendingBackingStoreTileUpdates();
    if (screenIsFilled)
        *screenIsFilled = true;
    return false;
}

void CoordinatedSceneState::invalidateCommittedLayers()
{
    ASSERT(!isMainRunLoop());
    commitPendingLayers();
    m_rootLayer->invalidateTarget();
    while (!m_committedLayers.isEmpty()) {
        auto layer = m_committedLayers.takeAny();
        layer->invalidateTarget();
    }
}

void CoordinatedSceneState::invalidate()
{
    ASSERT(isMainRunLoop());
    // Root layer doesn't have client nor backing stores to invalidate.
    HashSet<Ref<CoordinatedPlatformLayer>> layers;
    {
        Locker locker { m_layersLock };
        layers = WTF::move(m_layers);
    }
    for (Ref layer : layers)
        layer->invalidateClient();

    Locker pendingLayersLock { m_pendingLayersLock };
    m_pendingLayers = { };
    m_pendingLayersToRemove = { };
}

void CoordinatedSceneState::waitUntilPaintingComplete()
{
    ASSERT(isMainRunLoop());
    Locker pendingLayersLock { m_pendingLayersLock };
    for (auto& layer : m_pendingLayers)
        layer->waitUntilPaintingComplete();
}

void CoordinatedSceneState::willPaintTile()
{
    m_pendingTiles++;
}

void CoordinatedSceneState::didPaintTile()
{
    ASSERT(m_pendingTiles.load() > 0);
    m_pendingTiles--;
}

} // namespace WebKit

#endif // USE(COORDINATED_GRAPHICS)
