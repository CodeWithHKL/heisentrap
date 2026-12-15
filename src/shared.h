// Memory layout shared between the command line tool and the program under test.
// It lives in a memfd, so everything recorded survives even if the program crashes.
#pragma once
#include <cstddef>
#include <cstdint>

namespace heisentrap {

inline constexpr char kFdVariable[] = "HEISENTRAP_FD";
inline constexpr uint32_t kMaxDecisions = 1u << 20;
inline constexpr uint32_t kMaxEvents = 1u << 20;
inline constexpr uint32_t kMaxBlocked = 64;

enum class Strategy : uint32_t { Replay, Random, Pct };

// Set by the runtime when it ends the program itself.
enum class Verdict : uint32_t { None, Deadlock, StepLimit };

enum class Op : uint32_t {
    Read, Write, Atomic, Lock, LockWait, Unlock, CondWait, CondWake, CondTimeout, Notify,
    Create, Join, Sleep, Yield, FutexWait, FutexWake, Once, Exit,
};

enum class WaitKind : uint32_t { None, Mutex, RwLock, Cond, Join, Sleep, Futex, Once };

enum class DecisionKind : uint32_t { Run, Wake };

// "When thread `from` reached its `step`-th scheduling point, pick thread `to`."
// Only choices that differ from the default policy are stored. Counting steps per
// thread keeps the other decisions meaningful when the shrinker deletes one.
struct Decision {
    uint32_t from;
    uint32_t step;
    uint32_t to;
    DecisionKind kind;
    bool operator==(const Decision&) const = default;
};

// Innermost frames inside the program. Several are kept because the first ones may belong to
// library templates that were compiled into it.
struct Stack {
    uint64_t pc[6];
};

struct Event {
    uint32_t thread;
    Op op;
    Stack stack;
};

struct BlockedThread {
    uint32_t thread;
    WaitKind kind;
    uint64_t address;
    int32_t owner;  // thread holding the lock, or -1
    uint32_t unused;
    Stack stack;
};

struct Shared {
    // Written by the tool before the program starts.
    Strategy strategy;
    uint32_t log_events;
    uint64_t seed;
    uint32_t change_points;   // PCT: how many times to demote the running thread
    uint32_t plan_size;
    uint64_t expected_choices;  // PCT: where change points may fall
    uint64_t max_steps;
    int64_t max_delay_ns;

    // Written by the runtime while the program runs.
    uint32_t attached;
    Verdict verdict;
    uint32_t diverged;
    uint32_t thread_count;
    uint32_t decision_count;
    uint32_t blocked_count;
    uint64_t steps;
    uint64_t choices;  // steps at which more than one thread could have run
    uint64_t hash;     // fingerprint of the whole interleaving
    uint64_t event_count;
    uint64_t exe_base;

    BlockedThread blocked[kMaxBlocked];
    Decision plan[kMaxDecisions];
    Decision decisions[kMaxDecisions];
    Event events[kMaxEvents];  // ring buffer, newest events win
};

}  // namespace heisentrap
