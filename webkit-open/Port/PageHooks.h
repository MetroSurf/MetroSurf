
#pragma once

#if defined(METROSURF)

#include <WebCore/PlatformExportMacros.h>
#include <atomic>
#include <wtf/Forward.h>

namespace WebCore {

WEBCORE_EXPORT extern bool g_keepingTab;
WEBCORE_EXPORT extern std::atomic<size_t> g_decodedImageLimit;
WEBCORE_EXPORT extern std::atomic<size_t> g_decodedImageBytes;

WEBCORE_EXPORT extern std::atomic<unsigned> g_imageRequestsPerHost;

WEBCORE_EXPORT void setMaxTouchPoints(int);


}

#endif
