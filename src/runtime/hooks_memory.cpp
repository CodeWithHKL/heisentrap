// g++ -fsanitize=thread inserts a call before every memory access that could be shared.
// Those calls normally go to ThreadSanitizer. Here they become scheduling points, which is
// what allows a switch between the read and the write of `balance += 100`.
#include <cstddef>
#include <cstdint>

#include "scheduler.h"

using namespace heisentrap;

#define HOOK extern "C" __attribute__((visibility("default")))
#define VISIT(op)                  \
    do {                           \
        if (self) {                \
            scheduler->point();    \
            scheduler->record(op); \
        }                          \
    } while (0)

HOOK void __tsan_init() {}
HOOK void __tsan_func_entry(void*) {}
HOOK void __tsan_func_exit() {}

#define ACCESS(name, op) \
    HOOK void __tsan_##name(void*) { VISIT(op); }
ACCESS(read1, Op::Read)
ACCESS(read2, Op::Read)
ACCESS(read4, Op::Read)
ACCESS(read8, Op::Read)
ACCESS(read16, Op::Read)
ACCESS(write1, Op::Write)
ACCESS(write2, Op::Write)
ACCESS(write4, Op::Write)
ACCESS(write8, Op::Write)
ACCESS(write16, Op::Write)
ACCESS(unaligned_read2, Op::Read)
ACCESS(unaligned_read4, Op::Read)
ACCESS(unaligned_read8, Op::Read)
ACCESS(unaligned_read16, Op::Read)
ACCESS(unaligned_write2, Op::Write)
ACCESS(unaligned_write4, Op::Write)
ACCESS(unaligned_write8, Op::Write)
ACCESS(unaligned_write16, Op::Write)
ACCESS(vptr_read, Op::Read)
HOOK void __tsan_vptr_update(void**, void*) { VISIT(Op::Write); }
HOOK void __tsan_read_range(void*, size_t) { VISIT(Op::Read); }
HOOK void __tsan_write_range(void*, size_t) { VISIT(Op::Write); }

// The compiler hands atomics over completely, so these must also perform them. Every one is
// sequentially consistent, so bugs that need weaker memory ordering are out of reach.
#define RMW(bits, type, name, builtin)                                              \
    HOOK type __tsan_atomic##bits##_##name(volatile type* address, type value, int) { \
        VISIT(Op::Atomic);                                                          \
        return builtin(address, value, __ATOMIC_SEQ_CST);                           \
    }
#define CAS(bits, type, name)                                                               \
    HOOK int __tsan_atomic##bits##_##name(volatile type* address, type* expected, type value, \
                                          int, int) {                                       \
        VISIT(Op::Atomic);                                                                  \
        return __atomic_compare_exchange_n(address, expected, value, false, __ATOMIC_SEQ_CST, \
                                           __ATOMIC_SEQ_CST);                               \
    }
#define ATOMICS(bits, type)                                                          \
    HOOK type __tsan_atomic##bits##_load(const volatile type* address, int) {        \
        VISIT(Op::Atomic);                                                           \
        return __atomic_load_n(address, __ATOMIC_SEQ_CST);                           \
    }                                                                                \
    HOOK void __tsan_atomic##bits##_store(volatile type* address, type value, int) { \
        VISIT(Op::Atomic);                                                           \
        __atomic_store_n(address, value, __ATOMIC_SEQ_CST);                          \
    }                                                                                \
    RMW(bits, type, exchange, __atomic_exchange_n)                                   \
    RMW(bits, type, fetch_add, __atomic_fetch_add)                                   \
    RMW(bits, type, fetch_sub, __atomic_fetch_sub)                                   \
    RMW(bits, type, fetch_and, __atomic_fetch_and)                                   \
    RMW(bits, type, fetch_or, __atomic_fetch_or)                                     \
    RMW(bits, type, fetch_xor, __atomic_fetch_xor)                                   \
    RMW(bits, type, fetch_nand, __atomic_fetch_nand)                                 \
    CAS(bits, type, compare_exchange_strong)                                         \
    CAS(bits, type, compare_exchange_weak)
ATOMICS(8, uint8_t)
ATOMICS(16, uint16_t)
ATOMICS(32, uint32_t)
ATOMICS(64, uint64_t)

HOOK void __tsan_atomic_thread_fence(int) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
HOOK void __tsan_atomic_signal_fence(int) {}

// Annotations used by a few libstdc++ headers. They matter to ThreadSanitizer only.
HOOK void __tsan_acquire(void*) {}
HOOK void __tsan_release(void*) {}
HOOK void __tsan_mutex_create(void*, unsigned) {}
HOOK void __tsan_mutex_destroy(void*, unsigned) {}
HOOK void __tsan_mutex_pre_lock(void*, unsigned) {}
HOOK void __tsan_mutex_post_lock(void*, unsigned, int) {}
HOOK int __tsan_mutex_pre_unlock(void*, unsigned) { return 0; }
HOOK void __tsan_mutex_post_unlock(void*, unsigned) {}
HOOK void __tsan_mutex_pre_signal(void*, unsigned) {}
HOOK void __tsan_mutex_post_signal(void*, unsigned) {}
