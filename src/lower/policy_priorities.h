// ============================================================================
// Module: lower/policy_priorities.h
// Role:   Effective static priority computation for Rate-Monotonic (RM) and
//         Deadline-Monotonic (DM) scheduling policies (including mixed
//         per-core policy graphs and ancestor period inheritance).
// ============================================================================

#ifndef PTPN_LOWER_POLICY_PRIORITIES_H
#define PTPN_LOWER_POLICY_PRIORITIES_H

#include <string>
#include <unordered_map>

#include "model/tdg/graph.h"

namespace ptpn::lower
{

// Computes effective integer scheduling priorities for every task in `graph`.
// For RM/DM cores, derives dense positive rank priorities `1..K` (smallest
// period/deadline gets largest rank; non-periodic dependency tasks inherit the
// minimum positive period of their upstream ancestors; tasks with no period,
// deadline, or periodic ancestor receive background priority `0`).
// Note on heterogeneous cross-core scale alignment: RM/DM ranks live on a dense
// `1..K` ordinal scale, so if an RM/DM core shares a mutex with a manually
// numbered `PIP`/`PCP`/`SRP` core, raw integer priorities are compared directly
// when computing cross-core resource ceilings.
// For non-RM/DM cores and ISRs, returns each task's declared priority / irq_priority.
std::unordered_map<std::string, int> compute_effective_priorities(const tdg::Graph &graph);

// Returns a copy of `graph` with RM/DM computed priorities applied to non-ISR
// tasks on RM/DM cores, clearing any per-segment priority overrides on those
// tasks as defense-in-depth against runtime `--policy rm/dm` overrides.
tdg::Graph resolve_policy_priorities(const tdg::Graph &graph);

} // namespace ptpn::lower

#endif // PTPN_LOWER_POLICY_PRIORITIES_H
