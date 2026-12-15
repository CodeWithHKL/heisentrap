// Runs the program's threads one at a time and decides who goes next.
#pragma once
#include <pthread.h>
#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "../shared.h"

namespace heisentrap {

inline constexpr int64_t kNever = std::numeric_limits<int64_t>::max();

struct Thread {
    enum class State { Ready, Blocked, Finished };

    uint32_t id = 0;
    State state = State::Ready;
    pthread_t handle{};
    bool reclaimed = false;  // joined or detached, so `handle` may be reused

    // Why the thread is blocked, if it is.
    WaitKind wait_kind = WaitKind::None;
    const void* wait_address = nullptr;
    int32_t wait_owner = -1;
    uint64_t wait_order = 0;
    int64_t deadline = kNever;
    bool timed_out = false;

    uint32_t step = 0;         // scheduling points reached so far
    int64_t ready_since = 0;   // virtual time at which it could last have run
    int64_t priority = 0;      // PCT only
    Stack stack{};
    size_t plan_position = 0;

    std::atomic<uint32_t> token{0};  // 1 means "your turn"
};

class Scheduler {
public:
    explicit Scheduler(Shared* shared);

    // A place where another thread may be switched in.
    void point(bool yielding = false);
    // Logs something the running thread is doing.
    void record(Op op);
    // Blocks the running thread. Returns false if it woke because of the deadline.
    bool block(WaitKind kind, const void* address, int32_t owner = -1, int64_t deadline = kNever);
    void wake_all(WaitKind kind, const void* address);
    // Wakes up to `count` waiters, in an order chosen by the strategy.
    int wake_some(WaitKind kind, const void* address, int count);

    Thread* add_thread();
    void begin_thread(Thread* thread);  // called on the new thread
    void finish_thread();               // called on the dying thread
    Thread* find(pthread_t handle);

    int64_t now() const { return now_; }
    void advance(int64_t nanoseconds) { now_ += nanoseconds; }

private:
    void reschedule(bool yielding);
    Thread* pick(Thread& current, bool yielding);
    Thread* default_choice(Thread& current, bool leave);
    void collect_eligible(Thread& current);
    const Decision* planned(Thread& current, DecisionKind kind);
    void remember(Thread& current, uint32_t to, DecisionKind kind);
    void hand_over(Thread& next);
    void wait_for_turn(Thread& thread);
    [[noreturn]] void stop(Verdict verdict);
    uint64_t random();
    Stack program_stack() const;

    Shared* shared_;
    std::vector<std::unique_ptr<Thread>> threads_;
    std::vector<Thread*> eligible_;
    std::vector<std::vector<Decision>> plan_;  // indexed by thread
    std::vector<uint64_t> change_points_;
    uint64_t random_state_;
    uint64_t switch_one_in_ = 2;
    int64_t lowest_priority_ = 0;
    int64_t now_ = 0;
    uint64_t wait_order_ = 0;
    uint32_t streak_ = 0;
    pid_t exiting_ = 0;
    uint64_t exe_start_ = 0, exe_end_ = 0;
};

// The thread being controlled, or null if this thread (or the whole program) is not.
extern thread_local Thread* self __attribute__((tls_model("initial-exec")));
extern Scheduler* scheduler;

}  // namespace heisentrap
