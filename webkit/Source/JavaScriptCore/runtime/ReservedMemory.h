#pragma once

#include <wtf/Platform.h>

#if OS(WINDOWS) && CPU(ADDRESS32)

#include <wtf/HashMap.h>
#include <wtf/Lock.h>

namespace JSC {

class ReservedMemory {
public:
    static ReservedMemory& singleton();

    void* tryAllocate(size_t, size_t maximum);
    bool tryGrow(void*, size_t oldSize, size_t newSize);
    bool free(void*);

private:
    Lock m_lock;
    HashMap<uintptr_t, size_t> m_ranges WTF_GUARDED_BY_LOCK(m_lock);
};

}

#endif
