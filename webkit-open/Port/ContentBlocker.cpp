#include "config.h"
#include "ContentBlocker.h"

#if defined(METROSURF)

namespace WebCore {

ContentBlocker* ContentBlocker::s_current;

void ContentBlocker::setCurrent(ContentBlocker* blocker)
{
    s_current = blocker;
}

}

#endif
