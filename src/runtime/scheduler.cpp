#include "scheduler.h"

#include <errno.h>
#include <execinfo.h>
#include <linux/futex.h>
#include <link.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "real.h"

namespace heisentrap {

thread_local Thread* self = nullptr;
Scheduler* scheduler = nullptr;

namespace {

constexpr int64_t kStepCost = 100;  // virtual nanoseconds
// A thread that runs this long without a switch is probably spinning on a flag
// that another thread has to set, so let the others run.
constexpr uint32_t kSpinLimit = 10'000;

}  // namespace

Scheduler::Scheduler(Shared* shared) : shared_(shared), random_state_(shared->seed) {
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) {
            auto& scheduler = *static_cast<Scheduler*>(data);
            scheduler.shared_->exe_base = info->dlpi_addr;
            scheduler.exe_start_ = UINT64_MAX;
            for (int i = 0; i < info->dlpi_phnum; i++) {
                const auto& segment = info->dlpi_phdr[i];
                if (segment.p_type != PT_LOAD) continue;
                uint64_t start = info->dlpi_addr + segment.p_vaddr;
                scheduler.exe_start_ = std::min(scheduler.exe_start_, start);
                scheduler.exe_end_ = std::max(scheduler.exe_end_, start + segment.p_memsz);
            }
            return 1;  // the first entry is the executable
        },
        this);

    // The first backtrace allocates. Doing it now keeps the heap identical
    // whether or not events are logged later.
    void* frame[1];
    backtrace(frame, 1);

    for (uint32_t i = 0; i < shared->plan_size; i++) {
        const Decision& decision = shared->plan[i];
        if (decision.from >= plan_.size()) plan_.resize(decision.from + 1);
        plan_[decision.from].push_back(decision);
    }
    if (shared->strategy == Strategy::Random) {
        // Some bugs need frequent switches and others need long undisturbed runs.
        static constexpr uint64_t kRates[] = {2, 8, 32, 128};
        switch_one_in_ = kRates[random() % 4];
    }
    if (shared->strategy == Strategy::Pct)
        for (uint32_t i = 0; i < shared->change_points; i++)
            change_points_.push_back(1 + random() % std::max<uint64_t>(1, shared->expected_choices));

    shared->hash = 14695981039346656037ull;
    Thread* main = add_thread();
    main->handle = pthread_self();
    self = main;
    shared->attached = 1;
}

uint64_t Scheduler::random() {  // splitmix64
    uint64_t z = (random_state_ += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

// ---------------------------------------------------------------- threads

Thread* Scheduler::add_thread() {
    auto thread = std::make_unique<Thread>();
    thread->id = static_cast<uint32_t>(threads_.size());
    thread->ready_since = now_;
    thread->priority = 1 + static_cast<int64_t>(random() >> 2);
    threads_.push_back(std::move(thread));
    shared_->thread_count = static_cast<uint32_t>(threads_.size());
    return threads_.back().get();
}

void Scheduler::begin_thread(Thread* thread) {
    wait_for_turn(*thread);
    self = thread;
}

void Scheduler::finish_thread() {
    Thread& me = *self;
    record(Op::Exit);
    me.state = Thread::State::Finished;
    me.step++;
    wake_all(WaitKind::Join, &me);
    exiting_ = gettid();
    self = nullptr;
    if (Thread* next = pick(me, false)) {
        hand_over(*next);
        return;
    }
    for (auto& thread : threads_)
        if (thread->state == Thread::State::Blocked) stop(Verdict::Deadlock);
}

Thread* Scheduler::find(pthread_t handle) {
    for (auto& thread : threads_)
        if (!thread->reclaimed && pthread_equal(thread->handle, handle)) return thread.get();
    return nullptr;
}

void Scheduler::hand_over(Thread& next) {
    streak_ = 0;
    next.token.store(1, std::memory_order_release);
    REAL(syscall)(SYS_futex, &next.token, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

void Scheduler::wait_for_turn(Thread& thread) {
    while (thread.token.load(std::memory_order_acquire) == 0)
        REAL(syscall)(SYS_futex, &thread.token, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
    thread.token.store(0, std::memory_order_relaxed);
    if (exiting_) {
        // A dying thread returns its cached memory to malloc after its last scheduling
        // point. Wait until it is really gone so that heap addresses stay repeatable.
        while (REAL(syscall)(SYS_tgkill, getpid(), exiting_, 0) == 0) REAL(sched_yield)();
        exiting_ = 0;
    }
}

// ---------------------------------------------------------------- scheduling

void Scheduler::point(bool yielding) { reschedule(yielding); }

void Scheduler::reschedule(bool yielding) {
    Thread& me = *self;
    me.step++;
    streak_++;
    now_ += kStepCost;
    if (++shared_->steps > shared_->max_steps) stop(Verdict::StepLimit);

    Thread* next = pick(me, yielding);
    if (!next) stop(Verdict::Deadlock);
    if (next == &me) return;
    if (me.state == Thread::State::Ready) me.ready_since = now_;
    // The program may be about to read errno, and that read is itself a scheduling point.
    int saved_errno = errno;
    hand_over(*next);
    wait_for_turn(me);
    errno = saved_errno;
}

// A sleeping thread may wake while others are still runnable, because a real machine can
// stall any thread for a while. max_delay_ns limits how long a runnable thread is stalled,
// so a 5 second timeout does not fire just because another thread had 1 ms of work left.
void Scheduler::collect_eligible(Thread& current) {
    int64_t oldest = kNever;
    for (auto& thread : threads_) {
        if (thread->state == Thread::State::Ready)
            oldest = std::min(oldest, thread.get() == &current ? now_ : thread->ready_since);
        else if (thread->state == Thread::State::Blocked)
            oldest = std::min(oldest, thread->deadline);
    }
    int64_t limit = oldest > kNever - shared_->max_delay_ns ? kNever : oldest + shared_->max_delay_ns;
    eligible_.clear();
    for (auto& thread : threads_) {
        bool timer = thread->state == Thread::State::Blocked && thread->deadline != kNever &&
                     (thread->deadline <= now_ || thread->deadline <= limit);
        if (thread->state == Thread::State::Ready || timer) eligible_.push_back(thread.get());
    }
}

// Keep running the same thread. If it cannot continue or should make way, take the next
// runnable one, and only if there is none let the earliest timer fire.
Thread* Scheduler::default_choice(Thread& current, bool leave) {
    bool can_stay = current.state == Thread::State::Ready;
    if (can_stay && !leave) return &current;
    Thread* best = nullptr;
    auto rank = [&](Thread* thread) {
        bool runnable = thread->state == Thread::State::Ready || thread->deadline <= now_;
        uint32_t count = static_cast<uint32_t>(threads_.size());
        uint32_t distance = (thread->id + count - current.id - 1) % count;
        return std::make_pair(runnable ? int64_t{0} : thread->deadline, distance);
    };
    for (Thread* thread : eligible_)
        if (!(can_stay && thread == &current) && (!best || rank(thread) < rank(best))) best = thread;
    return best;
}

Thread* Scheduler::pick(Thread& current, bool yielding) {
    collect_eligible(current);
    if (eligible_.empty()) return nullptr;

    bool can_stay = current.state == Thread::State::Ready;
    bool has_others = eligible_.size() > (can_stay ? 1u : 0u);
    bool leave = has_others && (yielding || streak_ >= kSpinLimit);
    if (has_others) shared_->choices++;

    Thread* fallback = default_choice(current, leave);
    Thread* chosen = fallback;
    switch (shared_->strategy) {
        case Strategy::Replay:
            if (const Decision* decision = planned(current, DecisionKind::Run)) {
                auto match = std::find_if(eligible_.begin(), eligible_.end(),
                                          [&](Thread* t) { return t->id == decision->to; });
                if (match != eligible_.end()) chosen = *match;
                else shared_->diverged = 1;
            }
            break;
        case Strategy::Random:
            if (has_others && (!can_stay || leave || random() % switch_one_in_ == 0)) {
                if (can_stay) std::erase(eligible_, &current);
                chosen = eligible_[random() % eligible_.size()];
            }
            break;
        case Strategy::Pct:
            // Probabilistic concurrency testing (Burckhardt et al., 2010): always run the
            // highest priority thread, and demote it at a few randomly chosen moments.
            if (has_others && (leave || std::find(change_points_.begin(), change_points_.end(),
                                                  shared_->choices) != change_points_.end()))
                current.priority = --lowest_priority_;
            chosen = *std::max_element(eligible_.begin(), eligible_.end(), [](Thread* a, Thread* b) {
                return a->priority < b->priority;
            });
            break;
    }
    if (chosen != fallback) remember(current, chosen->id, DecisionKind::Run);

    if (chosen->state == Thread::State::Blocked) {  // its timer fires
        now_ = std::max(now_, chosen->deadline);
        chosen->state = Thread::State::Ready;
        chosen->timed_out = true;
    }
    return chosen;
}

const Decision* Scheduler::planned(Thread& current, DecisionKind kind) {
    if (current.id >= plan_.size()) return nullptr;
    auto& plan = plan_[current.id];
    size_t& position = current.plan_position;
    while (position < plan.size() && plan[position].step < current.step) {
        position++;
        shared_->diverged = 1;
    }
    if (position == plan.size() || plan[position].step != current.step) return nullptr;
    if (plan[position].kind != kind) {
        shared_->diverged = 1;
        return nullptr;
    }
    return &plan[position++];
}

void Scheduler::remember(Thread& current, uint32_t to, DecisionKind kind) {
    if (shared_->decision_count == kMaxDecisions) stop(Verdict::StepLimit);
    shared_->decisions[shared_->decision_count++] = {current.id, current.step, to, kind};
}

// ---------------------------------------------------------------- waiting

bool Scheduler::block(WaitKind kind, const void* address, int32_t owner, int64_t deadline) {
    Thread& me = *self;
    me.state = Thread::State::Blocked;
    me.wait_kind = kind;
    me.wait_address = address;
    me.wait_owner = owner;
    me.wait_order = wait_order_++;
    me.deadline = deadline;
    me.timed_out = false;
    reschedule(false);
    me.wait_kind = WaitKind::None;
    me.deadline = kNever;
    return !me.timed_out;
}

void Scheduler::wake_all(WaitKind kind, const void* address) {
    for (auto& thread : threads_) {
        if (thread->state != Thread::State::Blocked || thread->wait_kind != kind ||
            thread->wait_address != address)
            continue;
        thread->state = Thread::State::Ready;
        thread->ready_since = now_;
    }
}

int Scheduler::wake_some(WaitKind kind, const void* address, int count) {
    int woken = 0;
    for (; woken < count; woken++) {
        std::vector<Thread*> waiters;
        for (auto& thread : threads_)
            if (thread->state == Thread::State::Blocked && thread->wait_kind == kind &&
                thread->wait_address == address)
                waiters.push_back(thread.get());
        if (waiters.empty()) break;
        std::sort(waiters.begin(), waiters.end(),
                  [](Thread* a, Thread* b) { return a->wait_order < b->wait_order; });

        Thread* chosen = waiters.front();
        // POSIX does not say which waiter wakes, so that is a choice too.
        if (waiters.size() > static_cast<size_t>(count - woken)) {
            self->step++;
            if (shared_->strategy != Strategy::Replay) {
                chosen = waiters[random() % waiters.size()];
            } else if (const Decision* decision = planned(*self, DecisionKind::Wake)) {
                auto match = std::find_if(waiters.begin(), waiters.end(),
                                          [&](Thread* t) { return t->id == decision->to; });
                if (match != waiters.end()) chosen = *match;
                else shared_->diverged = 1;
            }
            if (chosen != waiters.front()) remember(*self, chosen->id, DecisionKind::Wake);
        }
        chosen->state = Thread::State::Ready;
        chosen->ready_since = now_;
    }
    return woken;
}

// ---------------------------------------------------------------- reporting

Stack Scheduler::program_stack() const {
    // backtrace locks a mutex inside libgcc. Step out of control so that the lock is not
    // scheduled, or a logged run would differ from an unlogged one.
    Thread* me = std::exchange(self, nullptr);
    void* frames[40];
    int count = backtrace(frames, 40);
    self = me;

    Stack stack{};
    size_t used = 0;
    for (int i = 0; i < count && used < std::size(stack.pc); i++) {
        auto pc = reinterpret_cast<uint64_t>(frames[i]);
        if (pc >= exe_start_ && pc < exe_end_) stack.pc[used++] = pc;
    }
    return stack;
}

void Scheduler::record(Op op) {
    Thread& me = *self;
    for (uint64_t value : {uint64_t{me.id}, static_cast<uint64_t>(op)})
        shared_->hash = (shared_->hash ^ value) * 1099511628211ull;
    if (!shared_->log_events) return;
    me.stack = program_stack();
    shared_->events[shared_->event_count++ % kMaxEvents] = {me.id, op, me.stack};
}

void Scheduler::stop(Verdict verdict) {
    shared_->verdict = verdict;
    for (auto& thread : threads_) {
        if (thread->state != Thread::State::Blocked || shared_->blocked_count == kMaxBlocked) continue;
        shared_->blocked[shared_->blocked_count++] = {
            thread->id, thread->wait_kind, reinterpret_cast<uint64_t>(thread->wait_address),
            thread->wait_owner, 0, thread->stack};
    }
    _exit(1);
}

// Attach only when started by the command line tool. Otherwise every hook passes
// straight through to libc and the program behaves normally.
__attribute__((constructor)) static void attach() {
    const char* fd_text = std::getenv(kFdVariable);
    if (!fd_text) return;
    int fd = std::atoi(fd_text);
    unsetenv(kFdVariable);
    void* memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (memory == MAP_FAILED) return;
    scheduler = new Scheduler(static_cast<Shared*>(memory));
}

}  // namespace heisentrap
