#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>

#include "report.h"
#include "runner.h"
#include "shrink.h"
#include "trace.h"

using namespace heisentrap;

namespace {

constexpr char kUsage[] = R"(heisentrap: find flaky concurrency bugs, then replay them every time

  heisentrap find [options] -- program [arguments]
  heisentrap replay [--times N] file.trace

find options:
  --runs N          schedules to try (default 10000)
  --seed N          first seed (default 1)
  --strategy NAME   mix, pct or random (default mix)
  --jobs N          runs in parallel (default: number of CPUs)
  --output FILE     where to save the failing schedule (default bug.trace)
  --no-shrink       keep every context switch
  --count           do not stop at a bug, just count how many runs fail
  --max-delay MS    longest time a runnable thread may be stalled (default 100)
  --max-steps N     give up on a run after this many steps (default 2000000)
  --timeout S       give up on a run after this many seconds (default 10)

Exit codes: 0 no bug found (or replay matched), 1 bug found (or replay did not match), 2 error.
)";

struct Arguments {
    uint64_t runs = 10'000, first_seed = 1, times = 1;
    std::string strategy = "mix", output = "bug.trace", trace;
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    bool shrink = true, count = false;
    Options options;
    std::vector<std::string> command;
};

struct UsageError : std::runtime_error {
    using runtime_error::runtime_error;
};

uint64_t number(const std::string& option, const std::string& text, uint64_t min, uint64_t max) {
    size_t used = 0;
    uint64_t value = 0;
    try {
        if (!text.empty() && isdigit(static_cast<unsigned char>(text[0]))) value = std::stoull(text, &used);
    } catch (const std::out_of_range&) {
        used = 0;
    }
    if (used == 0 || used != text.size() || value < min || value > max)
        throw UsageError(option + " needs a number from " + std::to_string(min) + " to " + std::to_string(max));
    return value;
}

Arguments parse(int argc, char** argv, bool replay) {
    Arguments result;
    for (int i = 2; i < argc; i++) {
        std::string option = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc) throw UsageError(option + " needs a value");
            return argv[i];
        };
        auto integer = [&](uint64_t min, uint64_t max) { return number(option, value(), min, max); };
        if (replay) {
            if (option == "--times") result.times = integer(1, 1'000'000);
            else if (option.starts_with("-") || !result.trace.empty()) throw UsageError("unexpected " + option);
            else result.trace = option;
            continue;
        }
        if (option == "--") {
            result.command.assign(argv + i + 1, argv + argc);
            break;
        }
        if (option == "--runs") result.runs = integer(1, 1'000'000'000);
        else if (option == "--seed") result.first_seed = integer(1, UINT64_MAX / 2);
        else if (option == "--jobs") result.jobs = static_cast<unsigned>(integer(1, 256));
        else if (option == "--strategy") result.strategy = value();
        else if (option == "--output") result.output = value();
        else if (option == "--no-shrink") result.shrink = false;
        else if (option == "--count") result.count = true;
        else if (option == "--max-delay") result.options.max_delay_ms = static_cast<int64_t>(integer(0, 1'000'000'000));
        else if (option == "--max-steps") result.options.max_steps = integer(1, 1'000'000'000);
        else if (option == "--timeout") result.options.timeout_seconds = static_cast<int>(integer(1, 86400));
        else throw UsageError("unexpected " + option);
    }
    if (replay && result.trace.empty()) throw UsageError("replay needs a trace file");
    if (!replay && result.command.empty()) throw UsageError("find needs a program after --");
    if (result.strategy != "mix" && result.strategy != "pct" && result.strategy != "random")
        throw UsageError("unknown strategy " + result.strategy);
    return result;
}

Schedule schedule_for(uint64_t seed, const std::string& strategy, uint64_t expected_choices) {
    Schedule schedule;
    schedule.seed = seed;
    schedule.expected_choices = expected_choices;
    bool pct = strategy == "pct" || (strategy == "mix" && seed % 2);
    schedule.strategy = pct ? Strategy::Pct : Strategy::Random;
    schedule.change_points = 1 + (seed / 2) % 3;
    return schedule;
}

using ull = unsigned long long;  // for printf

int find(const Arguments& arguments) {
    Runner runner(arguments.command, arguments.options);
    auto started = std::chrono::steady_clock::now();
    auto elapsed = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    };

    // One run under the default schedule, to learn how long the program is.
    Result baseline = runner.run({});
    if (baseline.failure == Failure::NotAttached)
        throw std::runtime_error("the program did not load libheisentrap.so (is it statically linked or setuid?)");
    if (baseline.failure == Failure::Stuck)
        throw std::runtime_error("the program timed out on its first run; it may block on something heisentrap does not control");
    printf("%u threads, %llu scheduling points, %llu of them with a choice\n", baseline.threads,
           ull(baseline.steps), ull(baseline.choices));
    fflush(stdout);

    // Seeds run in parallel, but the lowest failing seed is always the one reported,
    // so the answer does not depend on the number of jobs.
    std::optional<std::pair<uint64_t, Result>> found;
    uint64_t failures = 0, inconclusive = 0, finished = 0;
    if (baseline.is_bug() && !arguments.count) {
        found = {0, baseline};
    } else {
        std::map<pid_t, uint64_t> seeds;
        uint64_t next = arguments.first_seed, end = arguments.first_seed + arguments.runs;
        while (true) {
            while (next < end && seeds.size() < arguments.jobs && !found) {
                pid_t pid = runner.start(schedule_for(next, arguments.strategy, baseline.choices));
                seeds[pid] = next++;
            }
            if (seeds.empty()) break;
            auto [pid, result] = runner.wait();
            uint64_t seed = seeds.at(pid);
            seeds.erase(pid);
            finished++;
            if (result.failure == Failure::StepLimit || result.failure == Failure::Stuck) inconclusive++;
            if (!result.is_bug()) continue;
            failures++;
            if (!arguments.count && (!found || seed < found->first)) found = {seed, std::move(result)};
        }
    }

    if (inconclusive) printf("%llu runs hit the step or time limit and were not counted as bugs\n", ull(inconclusive));
    if (arguments.count) {
        printf("%llu of %llu schedules failed (%.2f%%) in %.1f s\n", ull(failures), ull(finished),
               100.0 * static_cast<double>(failures) / static_cast<double>(finished), elapsed());
        return failures ? 1 : 0;
    }
    if (!found) {
        printf("no bug found in %llu schedules (%.1f s)\n", ull(finished), elapsed());
        return 0;
    }

    auto& [seed, failing] = *found;
    if (seed) printf("seed %llu %s after %.2f s\n", ull(seed), describe(failing).c_str(), elapsed());
    else printf("the default schedule already %s\n", describe(failing).c_str());

    Result smallest = failing;
    if (arguments.shrink && !failing.decisions.empty()) {
        int runs_used = 0;
        smallest = shrink(runner, failing, 3000, runs_used);
        printf("shrunk from %zu scheduling decisions to %zu in %d runs\n", failing.decisions.size(),
               smallest.decisions.size(), runs_used);
    }

    Schedule schedule;
    schedule.plan = smallest.decisions;
    Result logged = runner.run(schedule, false, true);
    if (!logged.same_failure(smallest) || logged.hash != smallest.hash)
        printf("warning: the failure did not repeat exactly, so the program has randomness that heisentrap cannot control\n");
    save({runner.command(), arguments.options, seed, smallest.failure, smallest.code, smallest.steps, smallest.hash,
          hash_file(arguments.command[0]), smallest.decisions},
         arguments.output);
    printf("\nWhat happened:\n");
    print_story(logged, arguments.command[0]);
    printf("\nSaved. Repeat it with: heisentrap replay %s\n", arguments.output.c_str());
    return 1;
}

int replay(const Arguments& arguments) {
    Trace trace = load(arguments.trace);
    Runner runner(trace.command, trace.options);
    if (hash_file(trace.command[0]) != trace.program_hash)
        printf("note: %s has changed since this trace was saved\n", trace.command[0].c_str());
    fflush(stdout);

    Schedule schedule;
    schedule.plan = trace.plan;
    bool once = arguments.times == 1;
    uint64_t same = 0;
    Result result;
    for (uint64_t i = 0; i < arguments.times; i++) {
        result = runner.run(schedule, once, once);
        if (result.failure == trace.failure && result.code == trace.code && result.hash == trace.hash &&
            result.steps == trace.steps && !result.diverged)
            same++;
    }
    if (once) {
        printf("\nWhat happened:\n");
        print_story(result, trace.command[0]);
        printf("\nThe program %s, %s\n", describe(result).c_str(),
               same ? "exactly as recorded" : "which differs from the recording");
    } else {
        printf("%llu of %llu replays matched the recording exactly\n", ull(same), ull(arguments.times));
    }
    return same == arguments.times ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::string command = argc > 1 ? argv[1] : "";
    if (command == "--help" || command == "-h" || command == "help") {
        fputs(kUsage, stdout);
        return 0;
    }
    try {
        if (command == "find") return find(parse(argc, argv, false));
        if (command == "replay") return replay(parse(argc, argv, true));
        throw UsageError(command.empty() ? "no command given" : "unknown command " + command);
    } catch (const UsageError& error) {
        fprintf(stderr, "heisentrap: %s\n\n%s", error.what(), kUsage);
    } catch (const std::exception& error) {
        fprintf(stderr, "heisentrap: %s\n", error.what());
    }
    return 2;
}
