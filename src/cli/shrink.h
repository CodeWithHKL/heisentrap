#pragma once
#include "runner.h"

namespace heisentrap {

// Removes scheduling decisions that the failure does not need. Returns the run with the
// fewest decisions that still fails in the same way.
Result shrink(Runner& runner, const Result& failing, int max_runs, int& runs_used);

}  // namespace heisentrap
