#include "shrink.h"

#include <algorithm>
#include <bit>

namespace heisentrap {

// Delta debugging (Zeller and Hildebrandt, 2002): try dropping large chunks first, then
// smaller ones, down to single decisions. A dropped decision falls back to the default
// policy, "keep running the same thread", so fewer decisions means fewer switches.
// Chunk sizes are powers of two because "switch away" and "switch back" often have to be
// dropped together, so pairs must always be tried.
Result shrink(Runner& runner, const Result& failing, int max_runs, int& runs_used) {
    Result best = failing;
    size_t chunk = std::max<size_t>(1, std::bit_floor(best.decisions.size()) / 2);
    while (!best.decisions.empty()) {
        bool removed = false;
        for (size_t start = 0; start < best.decisions.size();) {
            if (runs_used >= max_runs) return best;
            Schedule schedule;
            schedule.plan = best.decisions;
            auto first = schedule.plan.begin() + static_cast<ptrdiff_t>(start);
            auto last = schedule.plan.begin() +
                        static_cast<ptrdiff_t>(std::min(start + chunk, schedule.plan.size()));
            schedule.plan.erase(first, last);

            Result attempt = runner.run(schedule);
            runs_used++;
            // Keep what actually happened, since some planned decisions may not have applied.
            if (attempt.same_failure(failing) && attempt.decisions.size() < best.decisions.size()) {
                best = attempt;
                removed = true;
            } else {
                start += chunk;
            }
        }
        if (chunk > 1) chunk /= 2;
        else if (removed) chunk = 2;
        else break;  // neither a pair nor a single decision can be removed
    }
    return best;
}

}  // namespace heisentrap
