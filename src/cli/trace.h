// A failing schedule saved as a small text file.
#pragma once
#include <string>
#include <vector>

#include "runner.h"

namespace heisentrap {

struct Trace {
    std::vector<std::string> command;
    Options options;
    uint64_t seed = 0;
    Failure failure = Failure::None;
    int code = 0;
    uint64_t steps = 0;
    uint64_t hash = 0;
    uint64_t program_hash = 0;
    std::vector<Decision> plan;
};

void save(const Trace& trace, const std::string& path);
Trace load(const std::string& path);
uint64_t hash_file(const std::string& path);

}  // namespace heisentrap
