#ifndef PTPN_LOWER_POLICY_PRIORITIES_H
#define PTPN_LOWER_POLICY_PRIORITIES_H

#include <string>
#include <unordered_map>

#include "model/tdg/graph.h"

namespace ptpn::lower {

// Computes effective integer scheduling priorities for every task in `graph`.
// For RM/DM, derives positive rank priorities (smallest period/deadline gets
// largest rank; 0 means no key). For other policies, returns each task's
// declared priority.
std::unordered_map<std::string, int> compute_effective_priorities(const tdg::Graph& graph);

// Returns a copy of `graph` with RM/DM computed priorities applied to tasks.
tdg::Graph resolve_policy_priorities(const tdg::Graph& graph);

}  // namespace ptpn::lower

#endif  // PTPN_LOWER_POLICY_PRIORITIES_H
