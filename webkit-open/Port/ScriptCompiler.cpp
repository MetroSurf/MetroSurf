#include "config.h"
#include "ScriptCompiler.h"

#if defined(METROSURF)

#include "CachedScript.h"
#include "CommonVM.h"
#include "CurlDiskCache.h"
#include "ScriptSourceCode.h"
#include "Timer.h"
#include <JavaScriptCore/CachedTypes.h>
#include <JavaScriptCore/EngineHooks.h>
#include <JavaScriptCore/JSCBytecodeCacheVersion.h>
#include <JavaScriptCore/JSLock.h>
#include <JavaScriptCore/StrongInlines.h>
#include <JavaScriptCore/VM.h>
#include <wtf/AvailableMemory.h>
#include <wtf/CPUTime.h>
#include <wtf/Condition.h>
#include <wtf/DataLog.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/MemoryPressureHandler.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RAMSize.h>
#include <wtf/PhoneRunLoop.h>
#include <wtf/Threading.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringImpl.h>

namespace WebCore {

void didMapScriptText(const String& url, unsigned hash, FileSystem::MappedFileData&&, unsigned length, bool is8Bit);

static constexpr size_t smallestSizeToCompileAhead = 8 * KB;
static constexpr size_t largestSizeToCompileAhead = 16 * MB;

namespace {

enum class CompilePriority : uint8_t { Preload, Async, Blocking };

struct ScriptToCompile {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(ScriptToCompile);
    String source;
    URL url;
    String sourceURL;
    CompilePriority priority;
    CachedScript::CodeKind kind;
    bool canBeSaved;
    const CachedScript* key;
};

struct ScriptBeingCompiled {
    CachedResourceHandle<CachedScript> resource;
    CachedScript::CodeKind kind;
    Vector<Function<void()>> waiting;
};

HashMap<const CachedScript*, ScriptBeingCompiled>& scriptsBeingCompiled()
{
    ASSERT(isMainThread());
    static NeverDestroyed<HashMap<const CachedScript*, ScriptBeingCompiled>> scripts;
    return scripts;
}

Lock scriptsLock;
Condition scriptsCondition;
bool isCompilerRunning WTF_GUARDED_BY_LOCK(scriptsLock) { false };

Vector<std::unique_ptr<ScriptToCompile>>& scriptsToCompile() WTF_REQUIRES_LOCK(scriptsLock)
{
    static NeverDestroyed<Vector<std::unique_ptr<ScriptToCompile>>> scripts;
    return scripts;
}

enum class DataOnDisk : uint8_t { FirstCode, Code, ModuleAnalysis };

uint64_t nameOnDisk(DataOnDisk data, CachedScript::CodeKind kind, const String& url, StringView source)
{
    auto suffix = ""_s;
    bool isModule = kind == CachedScript::CodeKind::Module;
    switch (data) {
    case DataOnDisk::FirstCode:
        suffix = isModule ? "#first-module"_s : "#first"_s;
        break;
    case DataOnDisk::Code:
        suffix = isModule ? "#module"_s : ""_s;
        break;
    case DataOnDisk::ModuleAnalysis:
        suffix = "#analysis"_s;
        break;
    }
    return DiskCache::nameForData(makeString(url, suffix), source.hash() ^ JSC::computeJSCBytecodeCacheVersion(), source.length());
}

bool canBeSaved(const CachedScript& script)
{
    return DiskCache::isEnabled() && !script.requiresPrivacyProtections() && script.response().url().protocolIsInHTTPFamily() && !script.response().cacheControlContainsNoStore();
}

Vector<uint8_t> retrieveModuleAnalysis(uint64_t name)
{
    Vector<uint8_t> data;
    if (!DiskCache::retrieveData(name, [&](size_t size) {
        data.grow(size);
        return data.mutableSpan();
    }))
        return { };
    return data;
}

RefPtr<JSC::CachedBytecode> retrieveCompiledScript(uint64_t name)
{
    if (auto mapped = DiskCache::mapData(name))
        return JSC::CachedBytecode::create(WTF::move(*mapped), { });
    MallocSpan<uint8_t, JSC::VMMalloc> data;
    if (!DiskCache::retrieveData(name, [&](size_t size) {
        data = MallocSpan<uint8_t, JSC::VMMalloc>::malloc(size);
        return data.mutableSpan();
    }))
        return nullptr;
    return JSC::CachedBytecode::create(WTF::move(data), { });
}

class CompiledScriptSaver {
public:
    static CompiledScriptSaver& singleton()
    {
        static NeverDestroyed<CompiledScriptSaver> saver;
        return saver;
    }

    CompiledScriptSaver()
        : m_timer([this] { timerFired(); })
    {
    }

    void add(CachedScript::CodeKind kind, JSC::SourceCode&& source, const String& url)
    {
        static constexpr size_t maximumCount = 48;
        if (m_scripts.size() >= maximumCount)
            return;
        auto now = MonotonicTime::now();
        if (m_scripts.isEmpty())
            m_waitingSince = now;
        m_lastAdded = now;
        m_scripts.append({ kind, WTF::move(source), url, { } });
        holdPrograms();
        if (!m_timer.isActive()) {
            startSample();
            m_timer.startOneShot(sampleInterval);
        }
    }

private:
    static constexpr Seconds sampleInterval { 1_s };

    void holdPrograms()
    {
        auto& vm = commonVM();
        JSC::JSLockHolder lock(vm);
        size_t held = 0;
        for (auto& script : m_scripts) {
            if (script.program)
                held += script.source.length();
        }
        size_t maximum = WTF::availableMemory() / 32;
        for (auto& script : m_scripts) {
            if (script.program || held + script.source.length() > maximum)
                continue;
            if (auto* program = JSC::compiledProgram(vm, script.source)) {
                script.program.set(vm, program);
                held += script.source.length();
            }
        }
    }

    void letGo()
    {
        JSC::JSLockHolder lock(commonVM());
        m_scripts.clear();
    }

    void startSample()
    {
        m_sampleStart = MonotonicTime::now();
        m_sampleCPUTime = CPUTime::forCurrentThread();
    }

    bool isPageResting()
    {
        auto now = MonotonicTime::now();
        double busy = (CPUTime::forCurrentThread() - m_sampleCPUTime) / std::max(now - m_sampleStart, 100_ms);
        startSample();
        double limit = now - m_waitingSince < 40_s ? 0.2 : 0.5;
        if (busy > limit || g_isScrolling || now - m_lastAdded < 3_s || !scriptsBeingCompiled().isEmpty())
            m_restingSamples = 0;
        else
            ++m_restingSamples;
        return m_restingSamples >= 2;
    }

    void timerFired()
    {
        if (MemoryPressureHandler::singleton().memoryPressureStatus() != WTF::SystemMemoryPressureStatus::Normal || MonotonicTime::now() - m_waitingSince > 180_s)
            letGo();
        if (m_scripts.isEmpty())
            return;
        holdPrograms();
        if (!isPageResting()) {
            m_timer.startOneShot(sampleInterval);
            return;
        }
        size_t biggest = 0;
        for (size_t i = 1; i < m_scripts.size(); ++i) {
            if (m_scripts[i].source.length() > m_scripts[biggest].source.length())
                biggest = i;
        }
        JSC::JSLockHolder lock(commonVM());
        auto script = WTF::move(m_scripts[biggest]);
        m_scripts.removeAt(biggest);
        size_t size = 0;
        auto* program = script.program ? script.program.get() : JSC::compiledProgram(commonVM(), script.source);
        if (RefPtr bytecode = JSC::encodeCompiledProgram(commonVM(), script.source, program)) {
            size = bytecode->size();
            auto text = script.source.provider()->source();
            DiskCache::storeData(nameOnDisk(DataOnDisk::Code, script.kind, script.url, text), Vector<uint8_t> { bytecode->span() });
            DiskCache::removeData(nameOnDisk(DataOnDisk::FirstCode, script.kind, script.url, text));
        }
        startSample();
        m_restingSamples = 1;
        if (!m_scripts.isEmpty())
            m_timer.startOneShot(300_ms);
    }

    struct Script {
        CachedScript::CodeKind kind;
        JSC::SourceCode source;
        String url;
        JSC::Strong<JSC::JSCell> program;
    };
    Vector<Script> m_scripts;
    MonotonicTime m_waitingSince;
    MonotonicTime m_lastAdded;
    MonotonicTime m_sampleStart;
    Seconds m_sampleCPUTime;
    unsigned m_restingSamples { 0 };
    Timer m_timer;
};

void didCompileScript(const CachedScript* key, RefPtr<JSC::CachedBytecode>&& bytecode, Vector<uint8_t>&& moduleAnalysis, bool isFinal)
{
    auto entry = scriptsBeingCompiled().take(key);
    CachedResourceHandle resource = WTF::move(entry.resource);
    if (!resource)
        return;
    if (bytecode)
        resource->setBytecode(entry.kind, WTF::move(bytecode), isFinal);
    if (!moduleAnalysis.isEmpty())
        resource->setModuleAnalysis(WTF::move(moduleAnalysis));
    for (auto& didCompile : entry.waiting)
        didCompile();
}

void mapScriptText(const String& text, const String& url)
{
    bool is8Bit = text.is8Bit();
    auto bytes = is8Bit ? asBytes(text.span8()) : asBytes(text.span16());
    unsigned hash = text.hash();
    auto name = DiskCache::nameForData(makeString(url, is8Bit ? "#text8"_s : "#text"_s), hash, text.length());
    auto isSameText = [&](auto& mapped) {
        return mapped && mapped->size() >= bytes.size() && equalSpans(std::as_const(*mapped).span().first(bytes.size()), bytes);
    };
    auto mapped = DiskCache::mapData(name);
    if (!isSameText(mapped))
        mapped = DiskCache::storeAndMapData(name, bytes);
    if (!isSameText(mapped))
        return;
    callOnMainThread([url = url.isolatedCopy(), hash, mapped = WTF::move(*mapped), length = text.length(), is8Bit]() mutable {
        didMapScriptText(url, hash, WTF::move(mapped), length, is8Bit);
    });
}

void compileScripts()
{
    static constexpr Seconds functionBudget { 150_ms };
    const Seconds idleTime = ramSize() < 600 * MB ? 1_s : 10_s;
    RefPtr<JSC::VM> vm;
    while (true) {
        std::unique_ptr<ScriptToCompile> item;
        {
            Locker locker { scriptsLock };
            if (scriptsToCompile().isEmpty()) {
                scriptsCondition.waitFor(scriptsLock, idleTime, [] {
                    assertIsHeld(scriptsLock);
                    return !scriptsToCompile().isEmpty();
                });
            }
            if (scriptsToCompile().isEmpty()) {
                isCompilerRunning = false;
                break;
            }
            item = WTF::move(scriptsToCompile().first());
            scriptsToCompile().removeAt(0);
        }
        RefPtr<JSC::CachedBytecode> bytecode;
        bool isModule = item->kind == CachedScript::CodeKind::Module;
        Vector<uint8_t> moduleAnalysis;
        bool isFinal = false;
        if (item->canBeSaved) {
            auto name = [&](DataOnDisk data) {
                return nameOnDisk(data, item->kind, item->sourceURL, item->source);
            };
            if (isModule)
                moduleAnalysis = retrieveModuleAnalysis(name(DataOnDisk::ModuleAnalysis));
            bytecode = retrieveCompiledScript(name(DataOnDisk::Code));
            isFinal = !!bytecode;
            if (!bytecode)
                bytecode = retrieveCompiledScript(name(DataOnDisk::FirstCode));
        }
        if (!bytecode || (isModule && moduleAnalysis.isEmpty())) {
            if (!vm)
                vm = JSC::VM::create();
            JSC::SourceCode source { JSC::StringSourceProvider::create(WTF::move(item->source), JSC::SourceOrigin { WTF::move(item->url) }, WTF::move(item->sourceURL), JSC::SourceTaintedOrigin::Untainted, TextPosition { }, isModule ? JSC::SourceProviderSourceType::Module : JSC::SourceProviderSourceType::Program) };
            auto name = [&](DataOnDisk data) {
                return nameOnDisk(data, item->kind, source.provider()->sourceURL(), source.provider()->source());
            };
            bool isValid = true;
            if (isModule && moduleAnalysis.isEmpty()) {
                moduleAnalysis = JSC::analyzeModule(*vm, source);
                isValid = !moduleAnalysis.isEmpty();
                if (isValid && item->canBeSaved)
                    DiskCache::storeData(name(DataOnDisk::ModuleAnalysis), Vector<uint8_t> { moduleAnalysis });
            }
            if (!bytecode && isValid) {
                bytecode = JSC::generateProgramBytecodeWithinBudget(*vm, source, functionBudget);
                static constexpr size_t smallestSizeToMap = 64 * KB;
                if (bytecode && item->canBeSaved) {
                    if (bytecode->size() >= smallestSizeToMap && ramSize() < 600 * MB) {
                        if (auto mapped = DiskCache::storeAndMapData(name(DataOnDisk::FirstCode), bytecode->span()))
                            bytecode = JSC::CachedBytecode::create(WTF::move(*mapped), { });
                    } else
                        DiskCache::storeData(name(DataOnDisk::FirstCode), Vector<uint8_t> { bytecode->span() });
                }
            }
        }
        WTF::dispatchReadyScript([key = item->key, bytecode = WTF::move(bytecode), moduleAnalysis = WTF::move(moduleAnalysis), isFinal]() mutable {
            didCompileScript(key, WTF::move(bytecode), WTF::move(moduleAnalysis), isFinal);
        });
        item = nullptr;
    }
    if (vm) {
        JSC::JSLockHolder lock(*vm);
        vm = nullptr;
    }
}

void insertByPriority(Vector<std::unique_ptr<ScriptToCompile>>& scripts, std::unique_ptr<ScriptToCompile>&& item)
{
    size_t position = scripts.size();
    while (position && scripts[position - 1]->priority < item->priority)
        --position;
    scripts.insert(position, WTF::move(item));
}

CachedScript::ShouldDecodeAsUTF8Only decodingFor(CachedScript::CodeKind kind)
{
    return kind == CachedScript::CodeKind::Module ? CachedScript::ShouldDecodeAsUTF8Only::Yes : CachedScript::ShouldDecodeAsUTF8Only::No;
}

void enqueue(CachedScript& cachedScript, CachedScript::CodeKind kind, CompilePriority priority)
{
    auto item = makeUnique<ScriptToCompile>();
    item->source = cachedScript.textForOtherThread(decodingFor(kind));
    item->kind = kind;
    item->canBeSaved = canBeSaved(cachedScript);
    item->url = cachedScript.response().url().isolatedCopy();
    item->sourceURL = cachedScript.response().url().string().isolatedCopy();
    item->priority = priority;
    item->key = &cachedScript;
    scriptsBeingCompiled().add(&cachedScript, ScriptBeingCompiled { CachedResourceHandle<CachedScript> { &cachedScript }, kind, { } });

    Locker locker { scriptsLock };
    insertByPriority(scriptsToCompile(), WTF::move(item));
    if (!isCompilerRunning) {
        isCompilerRunning = true;
        Thread::create("Script compiler"_s, [] { compileScripts(); }, ThreadType::JavaScript);
    } else
        scriptsCondition.notifyOne();
}

void raisePriority(const CachedScript& cachedScript, CompilePriority priority)
{
    Locker locker { scriptsLock };
    auto& scripts = scriptsToCompile();
    auto index = scripts.findIf([&](auto& item) {
        return item->key == &cachedScript;
    });
    if (index == notFound || scripts[index]->priority >= priority)
        return;
    auto item = WTF::move(scripts[index]);
    scripts.removeAt(index);
    item->priority = priority;
    insertByPriority(scripts, WTF::move(item));
}

bool isWorthCompilingAhead(size_t length)
{
    return length >= smallestSizeToCompileAhead && length <= largestSizeToCompileAhead;
}

}

void phoneMapScriptText(String&& text, String&& url)
{
    static constexpr unsigned smallestLengthToMap = 32 * KB;
    if (ramSize() >= 600 * MB || !DiskCache::isEnabled() || text.length() < smallestLengthToMap)
        return;
    static NeverDestroyed<Ref<WorkQueue>> queue = WorkQueue::create("Script text"_s, WorkQueue::QOS::Utility);
    queue.get()->dispatch([text = WTF::move(text), url = WTF::move(url)] {
        mapScriptText(text, url);
    });
}

void compilePreloadedScript(CachedScript& cachedScript)
{
    ASSERT(isMainThread());
    auto kind = cachedScript.isPreloadedModule() ? CachedScript::CodeKind::Module : CachedScript::CodeKind::Classic;
    if (cachedScript.errorOccurred() || cachedScript.wasCanceled() || cachedScript.response().httpStatusCode() != 200
        || cachedScript.requiresPrivacyProtections() || cachedScript.hasBytecode(kind) || scriptsBeingCompiled().contains(&cachedScript)
        || MemoryPressureHandler::singleton().isUnderMemoryPressure())
        return;
    if (auto text = cachedScript.script(decodingFor(kind)); isWorthCompilingAhead(text.length()))
        enqueue(cachedScript, kind, CompilePriority::Preload);
}

bool compileModuleAhead(CachedScript& cachedScript, Function<void()>&& didCompile)
{
    ASSERT(isMainThread());
    static constexpr auto kind = CachedScript::CodeKind::Module;
    if (cachedScript.requiresPrivacyProtections())
        return false;
    if (auto entry = scriptsBeingCompiled().find(&cachedScript); entry != scriptsBeingCompiled().end()) {
        if (entry->value.kind != kind)
            return false;
        raisePriority(cachedScript, CompilePriority::Blocking);
        entry->value.waiting.append(WTF::move(didCompile));
        return true;
    }
    if (MemoryPressureHandler::singleton().isUnderMemoryPressure())
        return false;
    auto text = cachedScript.script(CachedScript::ShouldDecodeAsUTF8Only::Yes);
    if (!isWorthCompilingAhead(text.length()))
        return false;
    if (!cachedScript.moduleAnalysis().isEmpty()) {
        if (cachedScript.hasBytecode(kind))
            return false;
        JSC::SourceCode source { JSC::StringSourceProvider::create(cachedScript.textForOtherThread(CachedScript::ShouldDecodeAsUTF8Only::Yes), JSC::SourceOrigin { cachedScript.response().url() }, String { cachedScript.response().url().string() }, JSC::SourceTaintedOrigin::Untainted, TextPosition { }, JSC::SourceProviderSourceType::Module) };
        if (JSC::hasCompiledProgram(commonVM(), source))
            return false;
    }
    enqueue(cachedScript, kind, CompilePriority::Blocking);
    scriptsBeingCompiled().find(&cachedScript)->value.waiting.append(WTF::move(didCompile));
    return true;
}

void willMakeModule(CachedScript& cachedScript, const JSC::SourceCode& source)
{
    ASSERT(isMainThread());
    static constexpr auto kind = CachedScript::CodeKind::Module;
    if (!cachedScript.moduleAnalysis().isEmpty())
        JSC::setModuleAnalysis(*source.provider(), cachedScript.moduleAnalysis());
    if (!cachedScript.isCodeOnDisk(kind) && canBeSaved(cachedScript) && isWorthCompilingAhead(source.length()))
        CompiledScriptSaver::singleton().add(kind, JSC::SourceCode { source }, cachedScript.response().url().string());
}

bool compileClassicScriptAhead(CachedScript& cachedScript, bool isAsync, const ScriptSourceCode& code, Function<void()>&& didCompile)
{
    ASSERT(isMainThread());
    static constexpr auto kind = CachedScript::CodeKind::Classic;
    if (cachedScript.requiresPrivacyProtections() || cachedScript.hasBytecode(kind))
        return false;
    auto priority = isAsync ? CompilePriority::Async : CompilePriority::Blocking;
    if (auto entry = scriptsBeingCompiled().find(&cachedScript); entry != scriptsBeingCompiled().end()) {
        if (entry->value.kind != kind)
            return false;
        raisePriority(cachedScript, priority);
    } else {
        if (MemoryPressureHandler::singleton().isUnderMemoryPressure())
            return false;
        if (!isWorthCompilingAhead(cachedScript.script().length()) || JSC::hasCompiledProgram(commonVM(), code.jsSourceCode()))
            return false;
        enqueue(cachedScript, kind, priority);
    }
    scriptsBeingCompiled().find(&cachedScript)->value.waiting.append(WTF::move(didCompile));
    return true;
}

void didRunClassicScript(CachedScript& cachedScript, const ScriptSourceCode& code)
{
    static constexpr auto kind = CachedScript::CodeKind::Classic;
    if (!cachedScript.isCodeOnDisk(kind) && canBeSaved(cachedScript) && isWorthCompilingAhead(cachedScript.script().length()))
        CompiledScriptSaver::singleton().add(kind, JSC::SourceCode { code.jsSourceCode() }, cachedScript.response().url().string());
}

}

#endif
