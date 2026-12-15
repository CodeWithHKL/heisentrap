// Replacements for the libc functions that block, wake or start threads, or read the clock.
// While a program is controlled, locks and condition variables exist only as bookkeeping
// here: one thread runs at a time, so the real ones are never needed.
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <climits>
#include <unordered_map>

#include "real.h"
#include "scheduler.h"

using namespace heisentrap;

#define HOOK extern "C" __attribute__((visibility("default")))

namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kRealtimeBase = 1'767'225'600 * kSecond;  // 2026-01-01, always the same
constexpr int64_t kMonotonicBase = 1'000 * kSecond;

bool is_realtime(clockid_t clock) { return clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_COARSE; }
bool is_monotonic(clockid_t clock) {
    return clock == CLOCK_MONOTONIC || clock == CLOCK_MONOTONIC_RAW ||
           clock == CLOCK_MONOTONIC_COARSE || clock == CLOCK_BOOTTIME;
}

int64_t to_ns(const timespec& time) {
    if (time.tv_sec > kNever / kSecond - 1) return kNever;
    return time.tv_sec * kSecond + time.tv_nsec;
}

int64_t after(int64_t duration) {
    return duration > kNever - scheduler->now() ? kNever : scheduler->now() + duration;
}

int64_t absolute(clockid_t clock, const timespec& time) {
    int64_t value = to_ns(time);
    return value == kNever ? kNever : value - (is_realtime(clock) ? kRealtimeBase : kMonotonicBase);
}

struct Mutex {
    int32_t owner;
    int depth;
};
struct RwLock {
    int32_t writer = -1;
    int readers = 0;
};

// Only locks that are currently held have an entry.
std::unordered_map<const void*, Mutex>& mutexes() {
    static auto* map = new std::unordered_map<const void*, Mutex>;
    return *map;
}
std::unordered_map<const void*, RwLock>& rwlocks() {
    static auto* map = new std::unordered_map<const void*, RwLock>;
    return *map;
}

int32_t me() { return static_cast<int32_t>(self->id); }

int acquire(pthread_mutex_t* mutex, int64_t deadline) {
    for (;;) {
        auto held = mutexes().find(mutex);
        if (held == mutexes().end()) break;
        if (held->second.owner == me()) {
            int type = mutex->__data.__kind & 3;
            if (type == PTHREAD_MUTEX_RECURSIVE) {
                held->second.depth++;
                return 0;
            }
            if (type == PTHREAD_MUTEX_ERRORCHECK) return EDEADLK;
        }
        scheduler->record(Op::LockWait);
        if (!scheduler->block(WaitKind::Mutex, mutex, held->second.owner, deadline)) return ETIMEDOUT;
    }
    mutexes()[mutex] = {me(), 1};
    scheduler->record(Op::Lock);
    return 0;
}

int release(pthread_mutex_t* mutex) {
    auto held = mutexes().find(mutex);
    if (held == mutexes().end() || held->second.owner != me()) return EPERM;
    if (--held->second.depth > 0) return 0;
    mutexes().erase(held);
    scheduler->wake_all(WaitKind::Mutex, mutex);
    return 0;
}

int wait_on(pthread_cond_t* cond, pthread_mutex_t* mutex, int64_t deadline) {
    scheduler->point();
    auto held = mutexes().find(mutex);
    int depth = held == mutexes().end() ? 1 : held->second.depth;
    if (held != mutexes().end()) held->second.depth = 1;
    release(mutex);
    scheduler->record(Op::CondWait);
    bool notified = scheduler->block(WaitKind::Cond, cond, -1, deadline);
    scheduler->record(notified ? Op::CondWake : Op::CondTimeout);
    acquire(mutex, kNever);
    mutexes()[mutex].depth = depth;
    return notified ? 0 : ETIMEDOUT;
}

int notify(pthread_cond_t* cond, int count) {
    scheduler->point();
    scheduler->record(Op::Notify);
    scheduler->wake_some(WaitKind::Cond, cond, count);
    scheduler->point();
    return 0;
}

void sleep_until(int64_t deadline) {
    scheduler->record(Op::Sleep);
    scheduler->block(WaitKind::Sleep, nullptr, -1, deadline);
}

}  // namespace

// ---------------------------------------------------------------- threads

namespace {

struct StartInfo {
    void* (*function)(void*);
    void* argument;
    Thread* thread;
};

pthread_key_t exit_key;

// Destructors of thread_local objects can contain bugs too, so the thread stays under
// control until they have run. Thread-specific keys are cleaned up after them.
void on_thread_exit(void* pass) {
    static_assert(PTHREAD_DESTRUCTOR_ITERATIONS >= 2);
    if (pass == reinterpret_cast<void*>(1)) {
        pthread_setspecific(exit_key, reinterpret_cast<void*>(2));  // let other keys go first
        return;
    }
    if (self) scheduler->finish_thread();
}

void* run_thread(void* raw) {
    StartInfo info = *static_cast<StartInfo*>(raw);
    scheduler->begin_thread(info.thread);
    delete static_cast<StartInfo*>(raw);
    pthread_setspecific(exit_key, reinterpret_cast<void*>(1));
    return info.function(info.argument);
}

}  // namespace

HOOK int pthread_create(pthread_t* handle, const pthread_attr_t* attributes, void* (*function)(void*),
                        void* argument) {
    if (!self) return REAL(pthread_create)(handle, attributes, function, argument);
    static bool key_ready = pthread_key_create(&exit_key, on_thread_exit) == 0;
    (void)key_ready;
    scheduler->record(Op::Create);
    Thread* thread = scheduler->add_thread();
    auto* info = new StartInfo{function, argument, thread};
    int error = REAL(pthread_create)(handle, attributes, run_thread, info);
    if (error) {
        thread->state = Thread::State::Finished;
        thread->reclaimed = true;
        delete info;
        return error;
    }
    thread->handle = *handle;
    int detach_state = PTHREAD_CREATE_JOINABLE;
    if (attributes) pthread_attr_getdetachstate(attributes, &detach_state);
    thread->reclaimed = detach_state == PTHREAD_CREATE_DETACHED;
    scheduler->point();
    return 0;
}

HOOK int pthread_join(pthread_t handle, void** result) {
    if (!self) return REAL(pthread_join)(handle, result);
    scheduler->point();
    scheduler->record(Op::Join);
    Thread* thread = scheduler->find(handle);
    if (thread) {
        if (thread->state != Thread::State::Finished)
            scheduler->block(WaitKind::Join, thread, static_cast<int32_t>(thread->id));
        thread->reclaimed = true;
    }
    return REAL(pthread_join)(handle, result);
}

HOOK int pthread_detach(pthread_t handle) {
    if (self)
        if (Thread* thread = scheduler->find(handle)) thread->reclaimed = true;
    return REAL(pthread_detach)(handle);
}

HOOK int pthread_once(pthread_once_t* control, void (*function)()) {
    if (!self) return REAL(pthread_once)(control, function);
    // Same values as glibc: 0 not started, 1 running, 2 done.
    scheduler->point();
    while (*control == 1) scheduler->block(WaitKind::Once, control);
    if (*control == 2) return 0;
    scheduler->record(Op::Once);
    *control = 1;
    struct Finish {
        pthread_once_t* control;
        int state = 0;  // stays 0 if the function throws, so the next caller retries
        ~Finish() {
            *control = state;
            scheduler->wake_all(WaitKind::Once, control);
        }
    } finish{control};
    function();
    finish.state = 2;
    return 0;
}

// ---------------------------------------------------------------- mutexes

HOOK int pthread_mutex_lock(pthread_mutex_t* mutex) {
    if (!self) return REAL(pthread_mutex_lock)(mutex);
    scheduler->point();
    return acquire(mutex, kNever);
}

HOOK int pthread_mutex_trylock(pthread_mutex_t* mutex) {
    if (!self) return REAL(pthread_mutex_trylock)(mutex);
    scheduler->point();
    auto held = mutexes().find(mutex);
    bool recursive = (mutex->__data.__kind & 3) == PTHREAD_MUTEX_RECURSIVE;
    if (held != mutexes().end() && !(recursive && held->second.owner == me())) return EBUSY;
    return acquire(mutex, kNever);
}

HOOK int pthread_mutex_timedlock(pthread_mutex_t* mutex, const timespec* deadline) {
    if (!self) return REAL(pthread_mutex_timedlock)(mutex, deadline);
    scheduler->point();
    return acquire(mutex, absolute(CLOCK_REALTIME, *deadline));
}

HOOK int pthread_mutex_clocklock(pthread_mutex_t* mutex, clockid_t clock, const timespec* deadline) {
    if (!self) return REAL(pthread_mutex_clocklock)(mutex, clock, deadline);
    scheduler->point();
    return acquire(mutex, absolute(clock, *deadline));
}

HOOK int pthread_mutex_unlock(pthread_mutex_t* mutex) {
    if (!self) return REAL(pthread_mutex_unlock)(mutex);
    scheduler->point();
    scheduler->record(Op::Unlock);
    int result = release(mutex);
    scheduler->point();
    return result;
}

// ---------------------------------------------------------------- reader/writer locks

namespace {

int lock_rw(pthread_rwlock_t* lock, bool write, bool wait) {
    scheduler->point();
    for (;;) {
        RwLock& state = rwlocks()[lock];
        if (state.writer < 0 && (!write || state.readers == 0)) break;
        if (!wait) return EBUSY;
        scheduler->record(Op::LockWait);
        scheduler->block(WaitKind::RwLock, lock, state.writer);
    }
    RwLock& state = rwlocks()[lock];
    if (write) state.writer = me();
    else state.readers++;
    scheduler->record(Op::Lock);
    return 0;
}

}  // namespace

HOOK int pthread_rwlock_rdlock(pthread_rwlock_t* lock) {
    return self ? lock_rw(lock, false, true) : REAL(pthread_rwlock_rdlock)(lock);
}
HOOK int pthread_rwlock_wrlock(pthread_rwlock_t* lock) {
    return self ? lock_rw(lock, true, true) : REAL(pthread_rwlock_wrlock)(lock);
}
HOOK int pthread_rwlock_tryrdlock(pthread_rwlock_t* lock) {
    return self ? lock_rw(lock, false, false) : REAL(pthread_rwlock_tryrdlock)(lock);
}
HOOK int pthread_rwlock_trywrlock(pthread_rwlock_t* lock) {
    return self ? lock_rw(lock, true, false) : REAL(pthread_rwlock_trywrlock)(lock);
}
HOOK int pthread_rwlock_unlock(pthread_rwlock_t* lock) {
    if (!self) return REAL(pthread_rwlock_unlock)(lock);
    scheduler->point();
    scheduler->record(Op::Unlock);
    RwLock& state = rwlocks()[lock];
    if (state.writer >= 0) state.writer = -1;
    else if (state.readers > 0) state.readers--;
    if (state.readers == 0) rwlocks().erase(lock);
    scheduler->wake_all(WaitKind::RwLock, lock);
    scheduler->point();
    return 0;
}

// ---------------------------------------------------------------- condition variables

HOOK int pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    if (!self) return REAL(pthread_cond_wait)(cond, mutex);
    return wait_on(cond, mutex, kNever);
}

HOOK int pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const timespec* deadline) {
    if (!self) return REAL(pthread_cond_timedwait)(cond, mutex, deadline);
    // glibc keeps the clock chosen by pthread_condattr_setclock in this bit.
    clockid_t clock = cond->__data.__wrefs & 2 ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    return wait_on(cond, mutex, absolute(clock, *deadline));
}

HOOK int pthread_cond_clockwait(pthread_cond_t* cond, pthread_mutex_t* mutex, clockid_t clock,
                                const timespec* deadline) {
    if (!self) return REAL(pthread_cond_clockwait)(cond, mutex, clock, deadline);
    return wait_on(cond, mutex, absolute(clock, *deadline));
}

HOOK int pthread_cond_signal(pthread_cond_t* cond) {
    return self ? notify(cond, 1) : REAL(pthread_cond_signal)(cond);
}
HOOK int pthread_cond_broadcast(pthread_cond_t* cond) {
    return self ? notify(cond, INT_MAX) : REAL(pthread_cond_broadcast)(cond);
}

// ---------------------------------------------------------------- futexes

// std::atomic::wait, std::future, std::latch, std::counting_semaphore and function-local
// statics all end up in syscall(SYS_futex), so this one hook covers every one of them.
HOOK long syscall(long number, ...) {
    va_list list;
    va_start(list, number);
    long a[6];
    for (long& value : a) value = va_arg(list, long);
    va_end(list);

    int operation = static_cast<int>(a[1]) & FUTEX_CMD_MASK;
    bool wait = operation == FUTEX_WAIT || operation == FUTEX_WAIT_BITSET;
    bool wake = operation == FUTEX_WAKE || operation == FUTEX_WAKE_BITSET;
    if (!self || number != SYS_futex || !(wait || wake))
        return REAL(syscall)(number, a[0], a[1], a[2], a[3], a[4], a[5]);

    auto* address = reinterpret_cast<int*>(a[0]);
    scheduler->point();
    if (wake) {
        scheduler->record(Op::FutexWake);
        return scheduler->wake_some(WaitKind::Futex, address, static_cast<int>(a[2]));
    }
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != static_cast<int>(a[2])) {
        errno = EAGAIN;
        return -1;
    }
    int64_t deadline = kNever;
    if (auto* time = reinterpret_cast<const timespec*>(a[3])) {
        clockid_t clock = a[1] & FUTEX_CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC;
        deadline = operation == FUTEX_WAIT ? after(to_ns(*time)) : absolute(clock, *time);
    }
    scheduler->record(Op::FutexWait);
    if (scheduler->block(WaitKind::Futex, address, -1, deadline)) return 0;
    errno = ETIMEDOUT;
    return -1;
}

// ---------------------------------------------------------------- time

HOOK int sched_yield() {
    if (!self) return REAL(sched_yield)();
    scheduler->record(Op::Yield);
    scheduler->point(true);
    return 0;
}

HOOK int nanosleep(const timespec* duration, timespec* remaining) {
    if (!self) return REAL(nanosleep)(duration, remaining);
    sleep_until(after(to_ns(*duration)));
    return 0;
}

HOOK int clock_nanosleep(clockid_t clock, int flags, const timespec* time, timespec* remaining) {
    if (!self) return REAL(clock_nanosleep)(clock, flags, time, remaining);
    sleep_until(flags & TIMER_ABSTIME ? absolute(clock, *time) : after(to_ns(*time)));
    return 0;
}

HOOK int usleep(useconds_t microseconds) {
    if (!self) return REAL(usleep)(microseconds);
    sleep_until(after(int64_t{microseconds} * 1000));
    return 0;
}

HOOK unsigned sleep(unsigned seconds) {
    if (!self) return REAL(sleep)(seconds);
    sleep_until(after(seconds * kSecond));
    return 0;
}

HOOK int clock_gettime(clockid_t clock, timespec* result) {
    if (!self || !(is_realtime(clock) || is_monotonic(clock))) return REAL(clock_gettime)(clock, result);
    scheduler->advance(1000);  // so that loops waiting for a deadline always end
    int64_t value = scheduler->now() + (is_realtime(clock) ? kRealtimeBase : kMonotonicBase);
    result->tv_sec = value / kSecond;
    result->tv_nsec = value % kSecond;
    return 0;
}

HOOK int gettimeofday(timeval* result, void* zone) {
    if (!self) return REAL(gettimeofday)(result, zone);
    timespec time;
    clock_gettime(CLOCK_REALTIME, &time);
    result->tv_sec = time.tv_sec;
    result->tv_usec = time.tv_nsec / 1000;
    return 0;
}

HOOK time_t time(time_t* result) {
    if (!self) return REAL(time)(result);
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (result) *result = now.tv_sec;
    return now.tv_sec;
}
