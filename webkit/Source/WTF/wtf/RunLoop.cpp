/*
 * Copyright (C) 2010 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/RunLoop.h>

#include <wtf/FastMalloc.h>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Ref.h>
#include <wtf/StdLibExtras.h>
#include <wtf/ThreadSpecific.h>
#include <wtf/Vector.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/threads/BinarySemaphore.h>

#if defined(METROSURF)
extern "C" void mi_trim_this_thread(void);
extern "C" void mi_adopt_abandoned_pages(void);
extern "C" size_t mi_trimmed_bytes(void);
extern "C" void mi_commit_in_small_steps(void);
#endif

#if defined(METROSURF)
#include <atomic>
#include <wtf/PhoneRunLoop.h>
#endif

namespace WTF {

#if defined(METROSURF)
std::atomic<bool> g_isScrolling;

struct UrgentFunctions {
    Lock lock;
    Deque<Function<void()>> input WTF_GUARDED_BY_LOCK(lock);
    Deque<Function<void()>> scripts WTF_GUARDED_BY_LOCK(lock);
    std::atomic<bool> hasInput { false };
    std::atomic<double> inputWaitsUntil { 0 };
};

static UrgentFunctions& urgentFunctions()
{
    static LazyNeverDestroyed<UrgentFunctions> functions;
    static std::once_flag onceKey;
    std::call_once(onceKey, [] {
        functions.construct();
    });
    return functions;
}

void dispatchInput(Function<void()>&& function)
{
    auto& functions = urgentFunctions();
    {
        Locker locker { functions.lock };
        functions.input.append(WTF::move(function));
        functions.hasInput = true;
    }
    RunLoop::mainSingleton().wakeUp();
}

void dispatchReadyScript(Function<void()>&& function)
{
    auto& functions = urgentFunctions();
    {
        Locker locker { functions.lock };
        functions.scripts.append(WTF::move(function));
    }
    RunLoop::mainSingleton().wakeUp();
}

bool phoneHasInput()
{
    auto& functions = urgentFunctions();
    return functions.hasInput.load(std::memory_order_relaxed)
        && MonotonicTime::now().secondsSinceEpoch().value() >= functions.inputWaitsUntil.load(std::memory_order_relaxed);
}

void handleInput()
{
    static constexpr auto longestTurn = 100_ms;
    static constexpr auto shortestWait = 16_ms;
    static constexpr auto longestWait = 500_ms;

    auto& functions = urgentFunctions();
    if (!phoneHasInput())
        return;
    auto start = MonotonicTime::now();
    while (functions.hasInput.load()) {
        Function<void()> function;
        {
            Locker locker { functions.lock };
            if (functions.input.isEmpty())
                return;
            function = functions.input.takeFirst();
            functions.hasInput = !functions.input.isEmpty();
        }
        function();
        auto now = MonotonicTime::now();
        if (now - start >= longestTurn) {
            functions.inputWaitsUntil = (now + std::clamp(now - start, shortestWait, longestWait)).secondsSinceEpoch().value();
            return;
        }
    }
}

static void runReadyScript()
{
    auto& functions = urgentFunctions();
    Function<void()> function;
    {
        Locker locker { functions.lock };
        if (functions.scripts.isEmpty())
            return;
        function = functions.scripts.takeFirst();
    }
    function();
}

static MonotonicTime& queueServedAt()
{
    static NeverDestroyed<MonotonicTime> time;
    return time;
}

bool endInputWait();
bool endInputWait()
{
    auto& functions = urgentFunctions();
    if (!functions.hasInput.load())
        return false;
    functions.inputWaitsUntil = 0;
    return true;
}

void mainRunLoopWasIdle();
void mainRunLoopWasIdle()
{
    queueServedAt() = MonotonicTime::now();
}

static bool hasReadyScript()
{
    auto& functions = urgentFunctions();
    Locker locker { functions.lock };
    return !functions.scripts.isEmpty();
}
#endif

SUPPRESS_UNCOUNTED_LOCAL static RunLoop* s_mainRunLoop;
#if USE(WEB_THREAD)
SUPPRESS_UNCOUNTED_LOCAL static RunLoop* s_webRunLoop;
#endif

// Helper class for ThreadSpecificData.
class RunLoop::Holder {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(RunLoop);
public:
    Holder()
        : m_runLoop(adoptRef(*new RunLoop))
    {
    }

    ~Holder()
    {
        m_runLoop->threadWillExit();
    }

    RunLoop& NODELETE runLoop() { return m_runLoop; }

private:
    const Ref<RunLoop> m_runLoop;
};

void RunLoop::initializeMain()
{
    RELEASE_ASSERT(!s_mainRunLoop);
    s_mainRunLoop = &RunLoop::currentSingleton();
}

auto RunLoop::runLoopHolder() -> ThreadSpecific<Holder>&
{
    static NeverDestroyed<ThreadSpecific<Holder>> runLoopHolder;
    return runLoopHolder;
}

RunLoop& RunLoop::currentSingleton()
{
    return runLoopHolder()->runLoop();
}

RunLoop& RunLoop::mainSingleton()
{
    ASSERT(s_mainRunLoop);
    return *s_mainRunLoop;
}

#if USE(WEB_THREAD)
void RunLoop::initializeWeb()
{
    RELEASE_ASSERT(!s_webRunLoop);
    s_webRunLoop = &RunLoop::currentSingleton();
}

RunLoop& RunLoop::webSingleton()
{
    ASSERT(s_webRunLoop);
    return *s_webRunLoop;
}

RunLoop* RunLoop::webIfExists()
{
    return s_webRunLoop;
}
#endif

#if defined(METROSURF)
static Lock s_createdRunLoopsLock;
static Vector<RunLoop*>& createdRunLoops() WTF_REQUIRES_LOCK(s_createdRunLoopsLock)
{
    static NeverDestroyed<Vector<RunLoop*>> runLoops;
    return runLoops;
}

void releaseFreeMemoryInRunLoopThreads()
{
    Locker locker { s_createdRunLoopsLock };
    for (auto* runLoop : createdRunLoops())
        runLoop->dispatch([] { releaseFastMallocFreeMemoryForThisThread(); });
}

void phoneTrimHeapPages()
{
    mi_adopt_abandoned_pages();
    mi_trim_this_thread();
    Locker locker { s_createdRunLoopsLock };
    for (auto* runLoop : createdRunLoops())
        runLoop->dispatch([] { mi_trim_this_thread(); });
}

void commitHeapInSmallSteps()
{
    mi_commit_in_small_steps();
}

size_t trimmedHeapBytes()
{
    return mi_trimmed_bytes();
}
#endif

Ref<RunLoop> RunLoop::create(ASCIILiteral threadName, ThreadType threadType, ThreadQOS qos)
{
    RefPtr<RunLoop> runLoop;
    BinarySemaphore semaphore;
    Thread::create(threadName, [&] SUPPRESS_UNCOUNTED_LAMBDA_CAPTURE {
        auto& current = RunLoop::currentSingleton();
        runLoop = &current;
#if defined(METROSURF)
        {
            Locker locker { s_createdRunLoopsLock };
            createdRunLoops().append(&current);
        }
#endif
        semaphore.signal();
#if defined(METROSURF)
        switch (qos) {
        case ThreadQOS::UserInteractive:
            break;
        case ThreadQOS::UserInitiated:
        case ThreadQOS::Default:
            Thread::currentSingleton().changePriority(0);
            break;
        case ThreadQOS::Utility:
            Thread::currentSingleton().changePriority(-1);
            break;
        case ThreadQOS::Background:
            Thread::currentSingleton().changePriority(-2);
            break;
        }
#endif
        current.run();
#if defined(METROSURF)
        Locker locker { s_createdRunLoopsLock };
        createdRunLoops().removeFirst(&current);
#endif
#if defined(METROSURF)
    }, threadType, ThreadQOS::UserInteractive)->detach();
#else
    }, threadType, qos)->detach();
#endif
    semaphore.wait();
    return runLoop.releaseNonNull();
}

bool RunLoop::isCurrent() const
{
    // Avoid constructing the RunLoop for the current thread if it has not been created yet.
    return runLoopHolder().isSet() && this == &RunLoop::currentSingleton();
}

void RunLoop::performWork()
{
    bool didSuspendFunctions = false;

    {
        Locker locker { m_nextIterationLock };

        // If the RunLoop re-enters or re-schedules, we're expected to execute all functions in order.
        while (!m_currentIteration.isEmpty())
            m_nextIteration.prepend(m_currentIteration.takeLast());

        m_currentIteration = std::exchange(m_nextIteration, { });
    }

#if defined(METROSURF)
    bool limitsTime = isMain();
    bool runsScripts = false;
    if (limitsTime) {
        Locker locker { m_loopLock };
        runsScripts = m_mainLoops.size() == 1;
    }
    if (limitsTime && !m_isFunctionDispatchSuspended) {
        handleInput();
        if (runsScripts)
            runReadyScript();
    }
    auto timeToYield = MonotonicTime::now();
    if (limitsTime)
        timeToYield += g_isScrolling.load() ? 16_ms : std::clamp((timeToYield - queueServedAt()) / 2, 16_ms, 100_ms);
#endif

    while (!m_currentIteration.isEmpty()) {
        if (m_isFunctionDispatchSuspended) {
            didSuspendFunctions = true;
            break;
        }

        auto function = m_currentIteration.takeFirst();
        function();

#if defined(METROSURF)
        if (limitsTime && !m_isFunctionDispatchSuspended)
            handleInput();
        if (limitsTime && !m_currentIteration.isEmpty() && MonotonicTime::now() >= timeToYield) {
            didSuspendFunctions = true;
            break;
        }
#endif
    }

#if defined(METROSURF)
    if (limitsTime)
        mainRunLoopWasIdle();
#endif

    // Suspend only for a single cycle.
    m_isFunctionDispatchSuspended = false;
    m_hasSuspendedFunctions = didSuspendFunctions;

    if (m_hasSuspendedFunctions)
        wakeUp();
#if defined(METROSURF)
    else if (runsScripts && hasReadyScript())
        wakeUp();
#endif
}

void RunLoop::dispatch(Function<void()>&& function)
{
    RELEASE_ASSERT(function);
    bool needsWakeup = false;

    {
        Locker locker { m_nextIterationLock };
        needsWakeup = m_nextIteration.isEmpty();
        m_nextIteration.append(WTF::move(function));
    }

    if (needsWakeup)
        wakeUp();
}

Ref<RunLoop::DispatchTimer> RunLoop::dispatchAfter(Seconds delay, Function<void()>&& function)
{
    RELEASE_ASSERT(function);
    Ref<DispatchTimer> timer = adoptRef(*new DispatchTimer(*this));
    timer->setFunction([timer = timer.copyRef(), function = WTF::move(function)]() mutable {
        Ref<DispatchTimer> protectedTimer { WTF::move(timer) };
        function();
        protectedTimer->stop();
    });
    timer->startOneShot(delay);
    return timer;
}

void RunLoop::suspendFunctionDispatchForCurrentCycle()
{
    // Don't suspend if there are already suspended functions to avoid unexecuted function pile-up.
    if (m_isFunctionDispatchSuspended || m_hasSuspendedFunctions)
        return;

    m_isFunctionDispatchSuspended = true;
    // Wake up (even if there is nothing to do) to disable suspension.
    wakeUp();
}

void RunLoop::threadWillExit()
{
    m_currentIteration.clear();
    {
        Locker locker { m_nextIterationLock };
        m_nextIteration.clear();
    }
}

void RunLoop::registerTimer(TimerBase& timer)
{
    Locker locker { m_registeredTimerLock };
    m_registeredTimers.add(&timer);
}

void RunLoop::unregisterTimer(TimerBase& timer)
{
    Locker locker { m_registeredTimerLock };
    m_registeredTimers.remove(&timer);
}

String RunLoop::listActiveTimersForLogging() const
{
    Vector<ASCIILiteral> timers;
    {
        Locker locker { m_registeredTimerLock };
        for (auto* timer : m_registeredTimers)
            timers.append(timer->description());
    }

    if (timers.isEmpty())
        return "{ }"_s;

    StringBuilder builder;
    builder.append("{ "_s);
    for (size_t i = 0; i < timers.size() - 1; ++i) {
        builder.append(timers[i]);
        builder.append(", "_s);
    }
    builder.append(timers.last());
    builder.append(" }"_s);
    return builder.toString();
}

} // namespace WTF
