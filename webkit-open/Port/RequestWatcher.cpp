#include "config.h"
#include "RequestWatcher.h"

#if defined(METROSURF)

namespace WebCore {

static RequestWatcher* s_current;

RequestWatcher* RequestWatcher::current()
{
    return s_current;
}

void RequestWatcher::setCurrent(RequestWatcher* watcher)
{
    s_current = watcher;
}

}

#endif
