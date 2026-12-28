
#pragma once

#if defined(METROSURF)

#include <WebCore/PlatformExportMacros.h>
#include <atomic>
#include <span>
#include <wtf/Forward.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkFont.h>
#include <skia/gpu/ganesh/GrContextOptions.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

class GrDirectContext;

bool designGlyphMetrics(const SkFont&, SkGlyphID, SkScalar* advance, SkRect* bounds);

namespace WebCore {

class GLContext;

WEBCORE_EXPORT extern std::atomic<int> g_tileCoverPercent;
WEBCORE_EXPORT extern std::atomic<int> g_tileRowsPerUpdate;
WEBCORE_EXPORT extern std::atomic<size_t> g_tileCoverBytes;
WEBCORE_EXPORT extern std::atomic<size_t> g_tileTotalBytes;
WEBCORE_EXPORT extern std::atomic<size_t> g_texturePoolLimitBytes;
WEBCORE_EXPORT extern GrContextOptions::PersistentCache* g_skiaPersistentCache;
WEBCORE_EXPORT extern size_t g_skiaResourceCacheBytes;
WEBCORE_EXPORT extern int g_skiaProgramCacheSize;

WEBCORE_EXPORT extern bool (*g_loadShaderProgram)(unsigned program, std::span<const char> vertex, std::span<const char> fragment);
WEBCORE_EXPORT extern void (*g_storeShaderProgram)(unsigned program, std::span<const char> vertex, std::span<const char> fragment);

WEBCORE_EXPORT void phoneFlushTilePlayback();
void flushTileUpdate();
WEBCORE_EXPORT void purgeTileSkiaResources(bool includingGlyphs);
WEBCORE_EXPORT void deletePendingGLObjects();
WEBCORE_EXPORT void forgetPendingGLObjects(GLContext*);
void phoneBeginSkiaGL(GrDirectContext*);
void phoneEndSkiaGL(GrDirectContext*);

WEBCORE_EXPORT extern std::atomic<size_t> g_releasedTileBytes;
WEBCORE_EXPORT extern std::atomic<unsigned> g_tilePlaybackFailures;
WEBCORE_EXPORT extern std::atomic<unsigned> g_gpuOutOfMemoryCount;

WEBCORE_EXPORT void prepareTileProgramWarmUp();
WEBCORE_EXPORT bool warmUpTilePrograms(unsigned step);
WEBCORE_EXPORT bool warmUpCompositorProgram(unsigned step);


}

#endif
