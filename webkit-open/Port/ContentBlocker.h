
#pragma once

#if defined(METROSURF)

#include <WebCore/CachedResource.h>
#include <wtf/Forward.h>

namespace WebCore {

class Document;
class Element;
class LocalFrame;

class ContentBlocker {
public:
    WEBCORE_EXPORT static void setCurrent(ContentBlocker*);
    static ContentBlocker* current() { return s_current; }

    enum class Load : uint8_t { Image, Media, Ping, WebSocket, Popup };

    virtual void didBeginDocument(Document&) = 0;
    virtual bool shouldBlock(Document&, const URL&, CachedResource::Type) = 0;
    virtual bool shouldBlock(Document&, const URL&, Load) = 0;
    virtual bool shouldBlockFrame(LocalFrame&, const URL&) = 0;
    virtual void didRequestImage(Element&, const URL&, bool failed) = 0;

    virtual bool hides(const Element&) = 0;
    virtual bool mayHide(const Document&, const AtomString& name, char kind) = 0;

protected:
    ~ContentBlocker() = default;

private:
    static ContentBlocker* s_current;
};

}

#endif
