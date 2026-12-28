
#pragma once

#if defined(METROSURF)

namespace WebCore {

struct Cookie;

using CookieWatcher = void (*)(const Cookie&, bool isRemoved);
WEBCORE_EXPORT void setCookieWatcher(CookieWatcher);

}

#endif
