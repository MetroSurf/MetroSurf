
#pragma once

#if defined(METROSURF)

#include <atomic>
#include <wtf/ExportMacros.h>
#include <wtf/Function.h>
#include <wtf/text/ASCIILiteral.h>

namespace WTF {

WTF_EXPORT_PRIVATE extern std::atomic<bool> g_isScrolling;

WTF_EXPORT_PRIVATE void dispatchInput(Function<void()>&&);
WTF_EXPORT_PRIVATE void dispatchReadyScript(Function<void()>&&);
WTF_EXPORT_PRIVATE bool phoneHasInput();
void handleInput();

WTF_EXPORT_PRIVATE void commitHeapInSmallSteps();
WTF_EXPORT_PRIVATE void releaseFreeMemoryInRunLoopThreads();
WTF_EXPORT_PRIVATE void phoneTrimHeapPages();
WTF_EXPORT_PRIVATE size_t trimmedHeapBytes();


}

using WTF::g_isScrolling;

#endif
