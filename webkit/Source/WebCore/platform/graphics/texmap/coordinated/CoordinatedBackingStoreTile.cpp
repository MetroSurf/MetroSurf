/*
 * Copyright (C) 2012 Nokia Corporation and/or its subsidiary(-ies)
 * Copyright (C) 2025 Igalia S.L.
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
#include "CoordinatedBackingStoreTile.h"

#if USE(COORDINATED_GRAPHICS)
#include "BitmapTexturePool.h"
#include "CoordinatedTileBuffer.h"
#include "GraphicsLayer.h"
#include <wtf/SystemTracing.h>
#include <wtf/DataLog.h>
#include <wtf/MonotonicTime.h>
#include <atomic>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <chrono>

#if USE(SKIA)
#include "BitmapTexture.h"
#include "SkiaPaintingEngine.h"
#endif
#if defined(METROSURF) && USE(SKIA)
#include "GLContext.h"
#include "PlatformDisplay.h"
#include "CanvasQueue.h"
#include "PhoneGraphics.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkSurface.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
#include <skia/private/chromium/GrDeferredDisplayList.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <cstring>
#endif

namespace WebCore {

CoordinatedBackingStoreTile::CoordinatedBackingStoreTile(float scale)
    : m_scale(scale)
{
}

#if defined(METROSURF)
static Lock s_retiredTexturesLock;
static Vector<const BitmapTexture*>& retiredTextures() WTF_REQUIRES_LOCK(s_retiredTexturesLock)
{
    static NeverDestroyed<Vector<const BitmapTexture*>> textures;
    return textures;
}

static void retireTexture(const BitmapTexture* texture)
{
    if (!texture)
        return;
    Locker locker { s_retiredTexturesLock };
    retiredTextures().append(texture);
}

WEBCORE_EXPORT std::atomic<size_t> g_releasedTileBytes;

CoordinatedBackingStoreTile::~CoordinatedBackingStoreTile()
{
    retireTexture(m_texture.get());
    retireTexture(m_stagedTexture.get());
}
#else
CoordinatedBackingStoreTile::~CoordinatedBackingStoreTile() = default;
#endif

void CoordinatedBackingStoreTile::addUpdate(Update&& update)
{
    m_updates.append(WTF::move(update));
}

void CoordinatedBackingStoreTile::ensureTexture(const IntSize& size, CoordinatedTileBuffer& buffer)
{
    OptionSet<BitmapTexture::Flags> flags;
    if (buffer.supportsAlpha())
        flags.add(BitmapTexture::Flags::SupportsAlpha);

#if USE(SKIA) && USE(GBM)
    if (SkiaPaintingEngine::shouldUseLinearTileTextures()) {
        flags.add(BitmapTexture::Flags::BackedByDMABuf);
        flags.add(BitmapTexture::Flags::ForceLinearBuffer);
    } else if (SkiaPaintingEngine::shouldUseVivanteSuperTiledTileTextures()) {
        flags.add(BitmapTexture::Flags::BackedByDMABuf);
        flags.add(BitmapTexture::Flags::ForceVivanteSuperTiledBuffer);
    }
#endif

    WTFBeginSignpost(this, AcquireTexture);
    if (!m_texture)
        m_texture = BitmapTexturePool::singleton().acquireTexture(size, flags);
    else if (buffer.supportsAlpha() == m_texture->isOpaque())
        m_texture->reset(size, flags);
    WTFEndSignpost(this, AcquireTexture);
}

#if defined(METROSURF) && USE(SKIA)
static bool s_hasPurgeableResources;
WEBCORE_EXPORT std::atomic<unsigned> g_tilePlaybackFailures;
static bool s_tilesNeedFlush;
static MonotonicTime s_lastTileCacheCleanup;

static GLint s_savedViewport[4];
static GLint s_savedScissorBox[4];

static void beginSkiaGL(GrDirectContext* grContext)
{
    glGetIntegerv(GL_VIEWPORT, s_savedViewport);
    glGetIntegerv(GL_SCISSOR_BOX, s_savedScissorBox);
    grContext->resetContext();
}

static void endSkiaGL()
{
    static const bool hasVertexArrays = [] {
        auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        return extensions && strstr(extensions, "GL_OES_vertex_array_object");
    }();
    static auto bindVertexArray = hasVertexArrays ? reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(eglGetProcAddress("glBindVertexArrayOES")) : nullptr;
    static const GLint attributeCount = [] {
        GLint count = 0;
        glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &count);
        return std::clamp(count, 0, 16);
    }();
    if (bindVertexArray)
        bindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    for (GLint i = 0; i < attributeCount; ++i)
        glDisableVertexAttribArray(i);
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xffffffff);
    glFrontFace(GL_CCW);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glViewport(s_savedViewport[0], s_savedViewport[1], s_savedViewport[2], s_savedViewport[3]);
    glScissor(s_savedScissorBox[0], s_savedScissorBox[1], s_savedScissorBox[2], s_savedScissorBox[3]);
}

static void updateTileSkiaCacheUsage(GrDirectContext*);

void phoneBeginSkiaGL(GrDirectContext* grContext)
{
    beginSkiaGL(grContext);
}

void phoneEndSkiaGL(GrDirectContext* grContext)
{
    updateTileSkiaCacheUsage(grContext);
    endSkiaGL();
}

static void updateTileSkiaCacheUsage(GrDirectContext* grContext)
{
    size_t purgeableBytes = grContext->getResourceCachePurgeableBytes();
    s_hasPurgeableResources = purgeableBytes;
}

static std::chrono::milliseconds unusedTextureLifetime()
{
    size_t bytes = g_tileCoverBytes.load();
    return std::chrono::milliseconds(bytes >= 40 * MB ? 5000 : bytes >= 24 * MB ? 1500 : 250);
}

static void flushTilePlayback(bool tilesWentAway)
{
    bool needsFlush = std::exchange(s_tilesNeedFlush, false);
    auto now = MonotonicTime::now();
    bool needsCleanup = s_hasPurgeableResources && (tilesWentAway || now - s_lastTileCacheCleanup >= 1_s);
    if (!needsFlush && !needsCleanup)
        return;
    auto& display = PlatformDisplay::sharedDisplay();
    auto* skiaContext = display.skiaGLContext();
    auto* compositorContext = GLContext::current();
    if (!skiaContext || !compositorContext || !skiaContext->makeContextCurrent())
        return;
    auto* grContext = display.skiaGrContext();
    beginSkiaGL(grContext);
    if (needsFlush) {
        grContext->flushAndSubmit(GrSyncCpu::kNo);
    }
    if (needsCleanup) {
        s_lastTileCacheCleanup = now;
        grContext->performDeferredCleanup(unusedTextureLifetime());
    }
    updateTileSkiaCacheUsage(grContext);
    endSkiaGL();
    compositorContext->makeContextCurrent();
}

void flushTileUpdate()
{
    flushTilePlayback(false);
}

WEBCORE_EXPORT void phoneFlushTilePlayback()
{
    CanvasQueue::playForFrame();
    Vector<const BitmapTexture*> retired;
    {
        Locker locker { s_retiredTexturesLock };
        retired = std::exchange(retiredTextures(), { });
    }
    flushTilePlayback(!retired.isEmpty());
    if (!retired.isEmpty())
        g_releasedTileBytes += BitmapTexturePool::singleton().releaseRetiredTextures(retired);
}

WEBCORE_EXPORT void purgeTileSkiaResources(bool includingGlyphs)
{
    auto& display = PlatformDisplay::sharedDisplay();
    auto* skiaContext = display.skiaGLContext();
    auto* compositorContext = GLContext::current();
    if (!skiaContext || !compositorContext || !skiaContext->makeContextCurrent())
        return;
    auto* grContext = display.skiaGrContext();
    beginSkiaGL(grContext);
    if (includingGlyphs)
        grContext->freeGpuResources();
    else
        grContext->purgeUnlockedResources(GrPurgeResourceOptions::kAllResources);
    updateTileSkiaCacheUsage(grContext);
    endSkiaGL();
    compositorContext->makeContextCurrent();
}

void CoordinatedBackingStoreTile::playDisplayList(const IntSize& size, CoordinatedTileBuffer& buffer, Function<bool(SkSurface&)>&& draw)
{
    CanvasQueue::playForFrame();
    if (size.isEmpty()) {
        m_texture = nullptr;
        return;
    }
    unsigned outOfMemoryBefore = g_gpuOutOfMemoryCount.load();
    ensureTexture(size, buffer);
    bool hasOtherSize = m_texture->size() != size;
    if (hasOtherSize || !m_texture->id() || g_gpuOutOfMemoryCount.load() != outOfMemoryBefore) {
        if (hasOtherSize)
            static_cast<void>(m_texture.leakRef());
        else
            retireTexture(m_texture.get());
        m_texture = nullptr;
        g_tilePlaybackFailures++;
        return;
    }
    auto& display = PlatformDisplay::sharedDisplay();
    auto* skiaContext = display.skiaGLContext();
    auto* compositorContext = GLContext::current();
    auto step = [](int) { };
    if (!skiaContext || !compositorContext || !skiaContext->makeContextCurrent()) {
        m_texture = nullptr;
        return;
    }
    step(0);
    auto* grContext = display.skiaGrContext();
    beginSkiaGL(grContext);
    auto surface = m_texture->createSkiaSurface(grContext);
    step(1);
    bool drawn = surface && draw(*surface);
    step(2);
    endSkiaGL();
    if (drawn)
        s_tilesNeedFlush = true;
    step(3);
    step(4);
    compositorContext->makeContextCurrent();
    step(5);
    if (!drawn) {
        m_texture = nullptr;
        g_tilePlaybackFailures++;
    }
}
#endif

#if defined(METROSURF)
FloatRect CoordinatedBackingStoreTile::pendingRect() const
{
    if (m_updates.isEmpty())
        return m_rect;
    FloatRect rect(m_updates.last().tileRect);
    rect.scale(1. / m_scale);
    return rect;
}

bool CoordinatedBackingStoreTile::stagePendingUpdates()
{
    if (m_updates.isEmpty())
        return m_isStaged;
    bool canStage = (m_isStaged || phoneHasContent()) && m_updates.last().tileRect.size() == m_updates.first().tileRect.size();
    bool replacesAll = false;
    for (auto& update : m_updates) {
        canStage = canStage && update.buffer->isBackedByOpenGL();
        replacesAll = replacesAll || update.sourceRect == IntRect({ }, update.tileRect.size());
    }
    if (!canStage) {
        showStaged();
        processPendingUpdates();
        return false;
    }

    RefPtr shownTexture = m_texture;
    auto shownRect = m_rect;
    auto shownPlainColor = m_plainColor;
    bool shownIsOpaque = m_isOpaque;
    if (m_isStaged) {
        m_texture = std::exchange(m_stagedTexture, nullptr);
        m_rect = m_stagedRect;
        m_plainColor = m_stagedPlainColor;
        m_isOpaque = m_stagedIsOpaque;
    } else if (replacesAll || pendingRect() != m_rect) {
        m_texture = nullptr;
        m_plainColor = std::nullopt;
    } else if (shownTexture) {
        Ref copy = BitmapTexturePool::singleton().acquireTexture(shownTexture->size(), shownTexture->flags());
        copy->copyFromExternalTexture(shownTexture->id(), IntRect({ }, shownTexture->size()), { });
        m_texture = WTF::move(copy);
    }
    processPendingUpdates();
    m_stagedTexture = std::exchange(m_texture, WTF::move(shownTexture));
    m_stagedRect = std::exchange(m_rect, shownRect);
    m_stagedPlainColor = std::exchange(m_plainColor, shownPlainColor);
    m_stagedIsOpaque = std::exchange(m_isOpaque, shownIsOpaque);
    m_isStaged = true;
    return true;
}

void CoordinatedBackingStoreTile::showStaged()
{
    if (!std::exchange(m_isStaged, false))
        return;
    m_texture = std::exchange(m_stagedTexture, nullptr);
    m_rect = m_stagedRect;
    m_plainColor = m_stagedPlainColor;
    m_isOpaque = m_stagedIsOpaque;
}
#endif

void CoordinatedBackingStoreTile::processPendingUpdates()
{
    auto updates = WTF::move(m_updates);
    auto updatesCount = updates.size();
    if (!updatesCount)
        return;

    WTFBeginSignpost(this, CoordinatedSwapBuffers, "%zu updates", updatesCount);
    unsigned firstUpdate = 0;
#if defined(METROSURF)
    for (unsigned i = updatesCount - 1; i; --i) {
        if (updates[i].sourceRect == IntRect({ }, updates[i].tileRect.size())) {
            firstUpdate = i;
            break;
        }
    }
#endif
    for (unsigned updateIndex = firstUpdate; updateIndex < updatesCount; ++updateIndex) {
        auto& update = updates[updateIndex];

        WTFBeginSignpost(this, CoordinatedSwapBuffer, "%u/%zu, rect %ix%i+%i+%i", updateIndex + 1, updatesCount, update.tileRect.x(), update.tileRect.y(), update.tileRect.width(), update.tileRect.height());

        update.buffer->waitUntilPaintingComplete();

        FloatRect unscaledTileRect(update.tileRect);
        unscaledTileRect.scale(1. / m_scale);

        if (unscaledTileRect != m_rect) {
            m_rect = unscaledTileRect;
#if defined(METROSURF)
            retireTexture(m_texture.get());
            m_plainColor = std::nullopt;
#endif
            m_texture = nullptr;
        }

#if USE(SKIA)
        if (update.buffer->isBackedByOpenGL()) {
            WTFBeginSignpost(this, CopyTextureGPUToGPU);
            auto& buffer = static_cast<CoordinatedAcceleratedTileBuffer&>(update.buffer.get());
            buffer.serverWait();

#if defined(METROSURF)
            if (auto playback = buffer.takePlayback()) {
                bool replacesAll = update.sourceRect == IntRect({ }, update.tileRect.size());
                auto content = buffer.phoneContent();
                auto plainColor = phonePlainColor();
                bool keepsOpaque = phoneHasContent() && m_isOpaque;
                m_isOpaque = content.isOpaque && (replacesAll || keepsOpaque);
                if (content.isPlain && (replacesAll || plainColor == content.color)) {
                    retireTexture(m_texture.get());
                    m_texture = nullptr;
                    m_plainColor = content.color;
                    WTFEndSignpost(this, CopyTextureGPUToGPU);
                    WTFEndSignpost(this, CoordinatedSwapBuffer);
                    continue;
                }
                m_plainColor = std::nullopt;
                playDisplayList(update.tileRect.size(), buffer, [&](SkSurface& surface) {
                    if (plainColor && !replacesAll)
                        surface.getCanvas()->clear(static_cast<SkColor>(*plainColor));
                    playback(*surface.getCanvas());
                    return true;
                });
                WTFEndSignpost(this, CopyTextureGPUToGPU);
                WTFEndSignpost(this, CoordinatedSwapBuffer);
                continue;
            }
            m_plainColor = std::nullopt;
            m_isOpaque = false;
            if (auto displayList = buffer.takeDisplayList()) {
                playDisplayList(update.tileRect.size(), buffer, [&](SkSurface& surface) {
                    return skgpu::ganesh::DrawDDL(&surface, displayList);
                });
                WTFEndSignpost(this, CopyTextureGPUToGPU);
                WTFEndSignpost(this, CoordinatedSwapBuffer);
                continue;
            }
#endif
            auto texture = buffer.texture();
            ASSERT(texture);
            // Fast path: whole tile content changed -- take ownership of the incoming texture, replacing the existing tile buffer (avoiding texture copies).
            if (update.sourceRect.size() == update.tileRect.size()) {
                ASSERT(update.sourceRect.location().isZero());
                if (m_texture)
                    m_texture->swapTexture(*texture);
                else
                    m_texture = WTF::move(texture);
            } else {
                ensureTexture(update.tileRect.size(), buffer);
                m_texture->copyFromExternalTexture(texture->id(), update.sourceRect, toIntSize(update.bufferOffset));
            }

            WTFEndSignpost(this, CopyTextureGPUToGPU);
            WTFEndSignpost(this, CoordinatedSwapBuffer);
            continue;
        }
#endif
        auto& buffer = static_cast<CoordinatedUnacceleratedTileBuffer&>(update.buffer.get());
#if defined(METROSURF)
        m_plainColor = std::nullopt;
        m_isOpaque = false;
        unsigned outOfMemoryBefore = g_gpuOutOfMemoryCount.load();
#endif
        ensureTexture(update.tileRect.size(), buffer);

        WTFBeginSignpost(this, CopyTextureCPUToGPU);
        ASSERT(!update.buffer->isBackedByOpenGL());
        m_texture->updateContents(buffer.data(), update.sourceRect, update.bufferOffset, buffer.stride(), update.buffer->pixelFormat());
        WTFEndSignpost(this, CopyTextureCPUToGPU);
#if defined(METROSURF)
        if (g_gpuOutOfMemoryCount.load() != outOfMemoryBefore)
            m_texture = nullptr;
#endif

        WTFEndSignpost(this, CoordinatedSwapBuffer);
    }
    WTFEndSignpost(this, CoordinatedSwapBuffers);
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS)
