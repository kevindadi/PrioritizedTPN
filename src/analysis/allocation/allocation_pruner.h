#ifndef ANALYSIS_ALLOCATION_ALLOCATION_PRUNER_H
#define ANALYSIS_ALLOCATION_ALLOCATION_PRUNER_H

#include <optional>
#include <string>
#include <vector>

#include "model/tdg.h"

namespace allocation::pruner {

struct TaskAllocationSpec {
  std::string name;
  std::vector<int> domain;
  long long wcet_upper = 0;
  long long bcet_lower = 0;
  int period = 0;
  int deadline = 0;
  bool fixed = false;
};

struct CapacityCheckResult {
  bool prunable = false;
  double max_utilization = 0.0;
  long long max_core_load = 0;
};

// Sound lower-bound core capacity filter: rejects an assignment before
// lowering when any real core is guaranteed overloaded even at BCET
// (periodic constrained-deadline tasks with sum(BCET_i / T_i) > 1.0).
CapacityCheckResult check_capacity_lower_bound(const tdg::TDG& graph,
                                               const std::vector<TaskAllocationSpec>& specs,
                                               const std::vector<int>& cores,
                                               size_t real_cores);

// Uses HiGHS MILP to compute a load/utilization-balanced feasible core
// assignment seed over allowed task domains. Returns std::nullopt if no
// integer solution exists or solver fails cleanly.
std::optional<std::vector<int>> compute_milp_seed_assignment(
    const std::vector<TaskAllocationSpec>& specs, size_t real_cores, bool minimize_utilization);

}  // namespace allocation::pruner

#endif  // ANALYSIS_ALLOCATION_ALLOCATION_PRUNER_H
