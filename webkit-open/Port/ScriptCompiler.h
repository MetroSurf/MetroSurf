
#pragma once

#if defined(METROSURF)

#include <wtf/Forward.h>
#include <wtf/Function.h>

namespace JSC {
class SourceCode;
}

namespace WebCore {

class CachedScript;
class ScriptSourceCode;

void phoneMapScriptText(String&& text, String&& url);
void compilePreloadedScript(CachedScript&);
bool compileModuleAhead(CachedScript&, Function<void()>&& didCompile);
bool compileClassicScriptAhead(CachedScript&, bool isAsync, const ScriptSourceCode&, Function<void()>&& didCompile);
void willMakeModule(CachedScript&, const JSC::SourceCode&);
void didRunClassicScript(CachedScript&, const ScriptSourceCode&);

}

#endif
