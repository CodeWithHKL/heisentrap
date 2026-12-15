#include "report.h"

#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <utility>

namespace heisentrap {

namespace {

struct Place {
    std::string file;
    int line = 0;
    std::string text;
    bool operator==(const Place& other) const { return file == other.file && line == other.line; }
};

std::string quote(const std::string& text) {
    std::string quoted = "'";
    for (char c : text) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return quoted + "'";
}

std::string source_line(const std::string& file, int line) {
    std::ifstream in(file);
    std::string text;
    for (int i = 0; i < line; i++)
        if (!std::getline(in, text)) return "";
    size_t start = text.find_first_not_of(" \t");
    return start == std::string::npos ? "" : text.substr(start);
}

// addr2line sometimes names the wrong file for inlined library code, so check the
// (mangled) function name as well as the path.
bool is_library(const std::string& function) {
    for (const char* prefix : {"_ZNSt", "_ZNKSt", "_ZSt", "_ZN9__gnu_cxx", "_ZNK9__gnu_cxx", "__gthread"})
        if (function.starts_with(prefix)) return true;
    return false;
}

// Turns program counters into source lines with addr2line.
std::map<uint64_t, Place> locate(const std::set<uint64_t>& addresses, const std::string& program, uint64_t base) {
    std::map<uint64_t, Place> places;
    auto next = addresses.begin();
    while (next != addresses.end()) {
        std::string command = "addr2line -a -i -f -e " + quote(program);
        for (int i = 0; i < 500 && next != addresses.end(); i++, ++next) {
            char text[32];
            // These are return addresses, so step back into the call itself.
            snprintf(text, sizeof text, " 0x%llx", static_cast<unsigned long long>(*next - base - 1));
            command += text;
        }
        FILE* pipe = popen((command + " 2>/dev/null").c_str(), "r");
        if (!pipe) return places;
        char buffer[4096];
        uint64_t current = 0;
        std::string function;  // printed on the line before its location
        while (fgets(buffer, sizeof buffer, pipe)) {
            std::string line(buffer);
            line.erase(line.find_last_not_of("\r\n") + 1);
            if (line.starts_with("0x")) {
                current = std::stoull(line, nullptr, 16) + base + 1;
                function.clear();
                continue;
            }
            if (function.empty()) {
                function = line;
                continue;
            }
            bool library = is_library(std::exchange(function, ""));
            line = line.substr(0, line.find(" (discriminator"));
            size_t colon = line.rfind(':');
            if (library || colon == std::string::npos) continue;
            Place place{line.substr(0, colon), std::atoi(line.c_str() + colon + 1), ""};
            // Inlined calls are listed innermost first. Stop at the first line that is
            // the user's own code and not a system header.
            Place& known = places[current];
            bool own = place.line > 0 && !place.file.starts_with("/usr/");
            if (known.line == 0 && own) {
                place.text = source_line(place.file, place.line);
                known = place;
            }
        }
        pclose(pipe);
    }
    return places;
}

const char* name(Op op) {
    switch (op) {
        case Op::Read: return "read";
        case Op::Write: return "write";
        case Op::Atomic: return "atomic";
        case Op::Lock: return "lock";
        case Op::LockWait: return "wait for lock";
        case Op::Unlock: return "unlock";
        case Op::CondWait: return "wait";
        case Op::CondWake: return "woken";
        case Op::CondTimeout: return "timed out";
        case Op::Notify: return "notify";
        case Op::Create: return "start thread";
        case Op::Join: return "join";
        case Op::Sleep: return "sleep";
        case Op::Yield: return "yield";
        case Op::FutexWait: return "wait";
        case Op::FutexWake: return "notify";
        case Op::Once: return "call once";
        case Op::Exit: return "thread ends";
    }
    return "";
}

const char* name(WaitKind kind) {
    switch (kind) {
        case WaitKind::Mutex: return "a mutex";
        case WaitKind::RwLock: return "a reader/writer lock";
        case WaitKind::Cond: return "a notification";
        case WaitKind::Join: return "another thread to finish";
        case WaitKind::Sleep: return "a timer";
        case WaitKind::Futex: return "an atomic or future to change";
        case WaitKind::Once: return "another thread's one-time setup";
        case WaitKind::None: break;
    }
    return "nothing";
}

struct Step {
    Place place;
    std::string what;
};
struct Turn {
    uint32_t thread;
    std::vector<Step> steps;
};

const char* colour(const char* code) { return isatty(STDOUT_FILENO) ? code : ""; }

std::string short_name(const Place& place) {
    if (!place.line) return "";
    return std::filesystem::path(place.file).filename().string() + ":" + std::to_string(place.line);
}

void print_step(const Step& step) {
    printf("      %-22s %-46s %s%s%s\n", short_name(step.place).c_str(), step.place.text.c_str(),
           colour("\033[2m"), step.what.c_str(), colour("\033[0m"));
}

}  // namespace

void print_story(const Result& result, const std::string& program) {
    std::set<uint64_t> addresses;
    auto collect = [&](const Stack& stack) {
        for (uint64_t pc : stack.pc)
            if (pc) addresses.insert(pc);
    };
    for (auto& event : result.events) collect(event.stack);
    for (auto& thread : result.blocked) collect(thread.stack);
    auto places = locate(addresses, program, result.exe_base);
    auto place_of = [&](const Stack& stack) {
        for (uint64_t pc : stack.pc)
            if (pc && places[pc].line) return places[pc];
        return Place{};
    };

    // Group events into turns, and merge neighbouring events on the same source line.
    std::vector<Turn> turns;
    for (auto& event : result.events) {
        Place place = event.op == Op::Exit ? Place{} : place_of(event.stack);
        if (!place.line && event.op != Op::Exit) continue;  // library internals
        if (turns.empty() || turns.back().thread != event.thread) turns.push_back({event.thread, {}});
        auto& steps = turns.back().steps;
        if (!steps.empty() && place.line && steps.back().place == place) {
            std::string& what = steps.back().what;
            std::string added = name(event.op);
            size_t comma = what.rfind(", ");
            if (what.substr(comma == std::string::npos ? 0 : comma + 2) != added && what.size() < 40)
                what += ", " + added;
        } else {
            steps.push_back({place, name(event.op)});
        }
    }

    constexpr size_t kTurns = 12, kSteps = 8, kHead = 2;
    size_t first = turns.size() > kTurns ? turns.size() - kTurns : 0;
    if (first) printf("  ... %zu earlier turns\n", first);
    for (size_t i = first; i < turns.size(); i++) {
        auto& steps = turns[i].steps;
        printf("  %sT%u%s%s\n", colour("\033[1;36m"), turns[i].thread, colour("\033[0m"),
               turns[i].thread == 0 ? " (main)" : "");
        size_t hidden = steps.size() > kSteps ? steps.size() - kSteps : 0;
        for (size_t j = 0; j < steps.size(); j++) {
            if (hidden && j == kHead) {
                printf("      ... %zu more\n", hidden);
                j += hidden;
            }
            print_step(steps[j]);
        }
    }

    if (result.failure != Failure::Deadlock) return;
    printf("\n  Every remaining thread is stuck:\n");
    for (auto& thread : result.blocked) {
        printf("  %sT%u%s waits for %s", colour("\033[1;36m"), thread.thread, colour("\033[0m"), name(thread.kind));
        if (thread.owner >= 0) printf(thread.kind == WaitKind::Join ? " (T%d)" : " held by T%d", thread.owner);
        Place place = place_of(thread.stack);
        if (place.line) printf(" at %s", short_name(place).c_str());
        printf("\n");
    }
}

}  // namespace heisentrap
