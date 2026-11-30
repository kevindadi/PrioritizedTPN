#ifndef PTPN_VERIFY_PATH_WITNESS_LP_H
#define PTPN_VERIFY_PATH_WITNESS_LP_H

#include <cstddef>
#include <optional>
#include <vector>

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

// Solves the exact continuous path timing linear program for a transition
// firing sequence under fixed-priority resume/non-preemptive execution clock
// accumulation (stopwatch semantics). Computes [min_response, max_response]
// across step interval (release_step, completion_step], or over the full path
// [0..m-1] when no window bounds are provided.
PathTimingResult verify_path_timing_lp(
    const petri::Net& net, const std::vector<std::size_t>& firing_sequence,
    std::optional<std::size_t> release_step = std::nullopt,
    std::optional<std::size_t> completion_step = std::nullopt);

}  // namespace ptpn::verify

#endif  // PTPN_VERIFY_PATH_WITNESS_LP_H
