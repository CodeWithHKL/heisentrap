// Runs the program once under a given schedule.
#pragma once
#include <sys/types.h>

#include <map>
#include <string>
#include <vector>

#include "../shared.h"

namespace heisentrap {

enum class Failure { None, ExitCode, Signal, Deadlock, StepLimit, Stuck, NotAttached };

struct Options {
    uint64_t max_steps = 2'000'000;
    int64_t max_delay_ms = 100;
    int timeout_seconds = 10;
};

struct Schedule {
    Strategy strategy = Strategy::Replay;  // with an empty plan: the default schedule
    uint64_t seed = 0;
    uint32_t change_points = 0;
    uint64_t expected_choices = 0;
    std::vector<Decision> plan;
};

struct Result {
    Failure failure = Failure::None;
    int code = 0;  // exit code or signal number
    bool diverged = false;
    uint64_t steps = 0, choices = 0, hash = 0, exe_base = 0;
    uint32_t threads = 0;
    std::vector<Decision> decisions;
    std::vector<BlockedThread> blocked;
    std::vector<Event> events;

    // Step limits and timeouts are suspicious, but they do not prove a bug.
    bool is_bug() const {
        return failure == Failure::ExitCode || failure == Failure::Signal || failure == Failure::Deadlock;
    }
    bool same_failure(const Result& other) const { return failure == other.failure && code == other.code; }
};

std::string describe(const Result& result);

class Runner {
public:
    Runner(std::vector<std::string> command, Options options);

    pid_t start(const Schedule& schedule, bool show_output = false, bool log_events = false);
    // Waits for any started run to finish.
    std::pair<pid_t, Result> wait();
    Result run(const Schedule& schedule, bool show_output = false, bool log_events = false);

    const std::vector<std::string>& command() const { return command_; }

private:
    std::vector<std::string> command_;
    Options options_;
    std::string library_;
    std::map<pid_t, Shared*> running_;
};

}  // namespace heisentrap
