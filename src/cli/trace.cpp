#include "trace.h"

#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace heisentrap {

void save(const Trace& trace, const std::string& path) {
    std::ofstream out(path);
    out << "heisentrap-trace 1\n";
    for (auto& argument : trace.command) out << "argument " << std::quoted(argument) << '\n';
    out << "options " << trace.options.max_steps << ' ' << trace.options.max_delay_ms << ' '
        << trace.options.timeout_seconds << '\n'
        << "program " << trace.program_hash << '\n'
        << "seed " << trace.seed << '\n'
        << "failure " << static_cast<int>(trace.failure) << ' ' << trace.code << '\n'
        << "expect " << trace.steps << ' ' << trace.hash << '\n'
        << "# run|wake <thread> <its step> <thread to pick>\n";
    for (auto& decision : trace.plan)
        out << (decision.kind == DecisionKind::Run ? "run " : "wake ") << decision.from << ' '
            << decision.step << ' ' << decision.to << '\n';
    out.close();
    if (!out) throw std::runtime_error("cannot write " + path);
}

Trace load(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::string line;
    if (!std::getline(in, line) || line != "heisentrap-trace 1")
        throw std::runtime_error(path + " is not a heisentrap trace");

    Trace trace;
    for (int number = 2; std::getline(in, line); number++) {
        std::istringstream fields(line);
        std::string key;
        if (!(fields >> key) || key[0] == '#') continue;
        if (key == "argument") {
            std::string argument;
            fields >> std::quoted(argument);
            trace.command.push_back(argument);
        } else if (key == "options") {
            fields >> trace.options.max_steps >> trace.options.max_delay_ms >> trace.options.timeout_seconds;
        } else if (key == "program") {
            fields >> trace.program_hash;
        } else if (key == "seed") {
            fields >> trace.seed;
        } else if (key == "failure") {
            int failure = 0;
            fields >> failure >> trace.code;
            trace.failure = static_cast<Failure>(failure);
        } else if (key == "expect") {
            fields >> trace.steps >> trace.hash;
        } else if (key == "run" || key == "wake") {
            Decision decision{};
            fields >> decision.from >> decision.step >> decision.to;
            decision.kind = key == "run" ? DecisionKind::Run : DecisionKind::Wake;
            // Thread numbers index a table in the runtime, so reject absurd ones.
            if (decision.from > 100'000) fields.setstate(std::ios::failbit);
            trace.plan.push_back(decision);
        } else {
            fields.setstate(std::ios::failbit);
        }
        if (!fields) throw std::runtime_error(path + ":" + std::to_string(number) + ": cannot read this line");
    }
    if (trace.command.empty()) throw std::runtime_error(path + " does not name a program");
    if (trace.plan.size() > kMaxDecisions) throw std::runtime_error(path + " is too long");
    return trace;
}

uint64_t hash_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    uint64_t hash = 14695981039346656037ull;
    char buffer[65536];
    while (in.read(buffer, sizeof buffer), in.gcount() > 0)
        for (std::streamsize i = 0; i < in.gcount(); i++)
            hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 1099511628211ull;
    return hash;
}

}  // namespace heisentrap
