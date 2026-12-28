
#pragma once

#if defined(METROSURF)

#include <wtf/CompletionHandler.h>
#include <wtf/Forward.h>

namespace WebCore {

class ResourceError;
class ResourceLoader;
class ResourceRequest;
class ResourceResponse;

class RequestWatcher {
public:
    WEBCORE_EXPORT static RequestWatcher* current();
    WEBCORE_EXPORT static void setCurrent(RequestWatcher*);

    virtual ~RequestWatcher() = default;

    enum class Step : uint8_t { Start, Redirect, Response };
    virtual bool watches(ResourceLoader&, const URL&, Step) = 0;
    virtual void willSend(ResourceLoader&, ResourceRequest&&, const ResourceResponse& redirect, CompletionHandler<void(ResourceRequest&&)>&&) = 0;
    virtual void didReceiveResponse(ResourceLoader&, ResourceResponse&&, CompletionHandler<void(ResourceResponse&&)>&&) = 0;
    virtual void didEnd(ResourceLoader&, const ResourceError*) = 0;
};

}

#endif
