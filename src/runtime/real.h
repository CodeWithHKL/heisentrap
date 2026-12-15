// Access to the libc functions that this library replaces.
#pragma once
#include <dlfcn.h>

#include <atomic>
#include <cstring>

namespace heisentrap {

inline void* resolve(const char* name) {
    // glibc still ships a pre-2003 condition variable ABI, and plain dlsym may return it.
    if (std::strncmp(name, "pthread_cond_", 13) == 0)
        if (void* found = dlvsym(RTLD_NEXT, name, "GLIBC_2.3.2")) return found;
    return dlsym(RTLD_NEXT, name);
}

}  // namespace heisentrap

#define REAL(fn)                                                  \
    ([] {                                                         \
        static std::atomic<void*> cached{nullptr};                \
        void* found = cached.load(std::memory_order_relaxed);     \
        if (!found) {                                             \
            found = ::heisentrap::resolve(#fn);                   \
            cached.store(found, std::memory_order_relaxed);       \
        }                                                         \
        return reinterpret_cast<decltype(&::fn)>(found);          \
    }())
