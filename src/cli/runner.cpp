#include "runner.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <stdexcept>

namespace heisentrap {

std::string describe(const Result& result) {
    switch (result.failure) {
        case Failure::None: return "passed";
        case Failure::ExitCode: return "exited with code " + std::to_string(result.code);
        case Failure::Signal: {
            const char* name = sigabbrev_np(result.code);
            return "crashed with " + (name ? "SIG" + std::string(name) : "signal " + std::to_string(result.code));
        }
        case Failure::Deadlock: return "deadlocked";
        case Failure::StepLimit: return "hit the step limit";
        case Failure::Stuck: return "timed out";
        case Failure::NotAttached: return "could not be controlled";
    }
    return "";
}

Runner::Runner(std::vector<std::string> command, Options options)
    : command_(std::move(command)), options_(options) {
    auto folder = std::filesystem::read_symlink("/proc/self/exe").parent_path();
    library_ = (folder / "libheisentrap.so").string();
    if (!std::filesystem::exists(library_)) throw std::runtime_error("cannot find " + library_);
    if (access(command_.at(0).c_str(), X_OK) != 0)
        throw std::runtime_error("cannot run " + command_[0] + ": " + strerror(errno));
}

pid_t Runner::start(const Schedule& schedule, bool show_output, bool log_events) {
    int fd = memfd_create("heisentrap", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, sizeof(Shared)) != 0) throw std::runtime_error("cannot create shared memory");
    void* memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED) throw std::runtime_error("cannot map shared memory");

    auto* shared = static_cast<Shared*>(memory);
    shared->strategy = schedule.strategy;
    shared->seed = schedule.seed;
    shared->change_points = schedule.change_points;
    shared->expected_choices = schedule.expected_choices;
    shared->max_steps = options_.max_steps;
    shared->max_delay_ns = options_.max_delay_ms * 1'000'000;
    shared->log_events = log_events;
    shared->plan_size = static_cast<uint32_t>(schedule.plan.size());
    std::copy(schedule.plan.begin(), schedule.plan.end(), shared->plan);

    std::vector<char*> arguments;
    for (auto& argument : command_) arguments.push_back(argument.data());
    arguments.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("cannot start a process");
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        personality(ADDR_NO_RANDOMIZE);  // identical addresses on every run
        rlimit core{1, 1};               // 1 is the kernel's way to skip core dump handlers
        setrlimit(RLIMIT_CORE, &core);
        itimerval timer{{0, 0}, {options_.timeout_seconds, 0}};
        setitimer(ITIMER_REAL, &timer, nullptr);  // SIGALRM ends a run that gets stuck
        if (!show_output) {
            int null = open("/dev/null", O_RDWR);
            for (int target : {0, 1, 2}) dup2(null, target);
        }
        fcntl(fd, F_SETFD, 0);
        // Fixed width, because the environment's size shifts the program's stack.
        char text[16];
        snprintf(text, sizeof text, "%06d", fd);
        setenv(kFdVariable, text, 1);
        setenv("LD_PRELOAD", library_.c_str(), 1);
        execv(arguments[0], arguments.data());
        _exit(127);
    }
    close(fd);
    running_[pid] = shared;
    return pid;
}

std::pair<pid_t, Result> Runner::wait() {
    int status = 0;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) throw std::runtime_error("lost track of a process");
    Shared* shared = running_.at(pid);
    running_.erase(pid);

    Result result;
    if (!shared->attached) {
        result.failure = Failure::NotAttached;
    } else if (shared->verdict == Verdict::Deadlock) {
        result.failure = Failure::Deadlock;
    } else if (shared->verdict == Verdict::StepLimit) {
        result.failure = Failure::StepLimit;
    } else if (WIFSIGNALED(status)) {
        result.code = WTERMSIG(status);
        result.failure = result.code == SIGALRM ? Failure::Stuck : Failure::Signal;
    } else if (WEXITSTATUS(status) != 0) {
        result.code = WEXITSTATUS(status);
        result.failure = Failure::ExitCode;
    }
    result.diverged = shared->diverged;
    result.steps = shared->steps;
    result.choices = shared->choices;
    result.hash = shared->hash;
    result.exe_base = shared->exe_base;
    result.threads = shared->thread_count;
    result.decisions.assign(shared->decisions, shared->decisions + shared->decision_count);
    result.blocked.assign(shared->blocked, shared->blocked + shared->blocked_count);
    uint64_t first = shared->event_count > kMaxEvents ? shared->event_count - kMaxEvents : 0;
    for (uint64_t i = first; i < shared->event_count; i++) result.events.push_back(shared->events[i % kMaxEvents]);
    munmap(shared, sizeof(Shared));
    return {pid, result};
}

Result Runner::run(const Schedule& schedule, bool show_output, bool log_events) {
    start(schedule, show_output, log_events);
    return wait().second;
}

}  // namespace heisentrap
