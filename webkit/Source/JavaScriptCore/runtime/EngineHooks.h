
#pragma once

#if defined(METROSURF)

#include <JavaScriptCore/JSExportMacros.h>
#include <atomic>
#include <wtf/Forward.h>

namespace JSC {

class CachedBytecode;
class JSCell;
class JSGlobalObject;
class SourceCode;
class VM;

JS_EXPORT_PRIVATE extern double g_mainThreadJSSeconds;
JS_EXPORT_PRIVATE extern std::atomic<bool> g_scriptsBlocked;
JS_EXPORT_PRIVATE void dropCodeCache(VM&);
JS_EXPORT_PRIVATE JSCell* compiledProgram(VM&, const SourceCode&);
JS_EXPORT_PRIVATE RefPtr<CachedBytecode> encodeCompiledProgram(VM&, const SourceCode&, JSCell*);
JS_EXPORT_PRIVATE void pageIsGone(JSGlobalObject*);
JS_EXPORT_PRIVATE extern void* (*g_allocateMarkedBlock)(size_t blockSize);
JS_EXPORT_PRIVATE extern bool (*g_releaseMarkedBlock)(void* block);


}

#endif
