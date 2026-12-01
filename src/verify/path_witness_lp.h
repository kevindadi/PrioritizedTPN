#ifndef PTPN_VERIFY_PATH_WITNESS_LP_H
#define PTPN_VERIFY_PATH_WITNESS_LP_H

#include <cstddef>
#include <optional>
#include <vector>

#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::verify {

struct PathTimingResult {
  bool feasible = false;
  bool unbounded = false;
  double min_response = 0.0;
  double max_response = 0.0;
  // Solved step durations d_0, ..., d_{m-1} matching the max-response LP
  // (or min-response if max is unbounded).
  std::vector<double> step_durations;
};

struct ScgPathStep {
  std::size_t source_compact_id = 0;
  std::size_t target_compact_id = 0;
  std::size_t transition_id = 0;
};

// Solves the exact continuous path timing linear program for a transition
// firing sequence under fixed-priority resume/non-preemptive execution clock
// accumulation (stopwatch semantics). Computes [min_response, max_response]
// across step interval (release_step, completion_step], or over the full path
// [0..m-1] when no window bounds are provided.
PathTimingResult verify_path_timing_lp(
    const petri::Net& net, const std::vector<std::size_t>& firing_sequence,
    std::optional<std::size_t> release_step = std::nullopt,
    std::optional<std::size_t> completion_step = std::nullopt);

// Solves the exact continuous path timing LP over a symbolic ZoneGraph path
// starting at `start_compact_id` (carrying entry DBM zone constraints) and
// honoring exact per-step `priority_enabled` active sets, T_S / T_NS preemption
// persistence, Resume vs Restart resets, and dynamic EDF/FIFO/LLF guards.
// When `step_weights` is non-empty, its length must match `steps.size()` and
// gives the objective weight on each step duration; otherwise sums steps in
// `[window_start, steps.size())`.
PathTimingResult solve_scg_window_lp(
    const petri::Net& net, const engine::ZoneGraph& graph, const lower::LoweringTrace* trace,
    std::size_t start_compact_id, const std::vector<ScgPathStep>& steps,
    std::size_t window_start = 0, const std::vector<double>& step_weights = {},
    bool solve_min = true, bool solve_max = true);

}  // namespace ptpn::verify

#endif  // PTPN_VERIFY_PATH_WITNESS_LP_H
