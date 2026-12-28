
#pragma once

#if defined(METROSURF)

#include <atomic>
#include <wtf/CompletionHandler.h>
#include <wtf/URL.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

class SecurityOrigin;

struct HTTPLogin {
    String username;
    String password;
    bool isDigest { false };
};

struct NetworkHooks {
    std::optional<HTTPLogin> (*loginFor)(const URL&, bool isPrivate) { nullptr };
    void (*askForLogin)(const URL&, bool isDigest, bool isPrivate, CompletionHandler<void(std::optional<HTTPLogin>&&)>&&) { nullptr };
    bool (*isOnlySecure)(const URL&, bool isPrivate) { nullptr };
    void (*didReceiveStrictTransportSecurity)(const URL&, const String& header, bool isPrivate) { nullptr };
    bool (*allowsThirdPartyCookies)(const URL& firstParty) { nullptr };
    std::atomic<bool> sendsGlobalPrivacyControl { false };
    bool (*servesItself)(const URL&) { nullptr };
    bool (*canDisplay)(const SecurityOrigin&, const URL&) { nullptr };
};

WEBCORE_EXPORT NetworkHooks& networkHooks();

}

#endif
