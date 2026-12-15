#pragma once
#include <string>

#include "runner.h"

namespace heisentrap {

// Prints what each thread did, with source lines, from a run that logged its events.
void print_story(const Result& result, const std::string& program);

}  // namespace heisentrap
