// Cone-of-influence projection pass over a lowered `(petri::Net, LoweringTrace)`
// system.
//
// Soundness closure invariants:
//   - Core coupling: including any task or control transition on real core `c >= 0`
//     pulls in all tasks and core-bound transitions on `c`.
//   - Control-core priority competition: if `kControlCore` transitions have mixed
//     priorities, touching any `kControlCore` transition pulls in all `kControlCore`
//     transitions and their upstream/downstream dependencies.
//   - Shared resources & control places: pulls in lock co-users, predecessor/successor
//     control paths, and competing consumers of initially-marked producer-less control
//     places so token-stealing competitors are never dropped.
//   - Lossless metadata remapping: preserves recovery transitions, core-index alignment
//     of `cpu_places`, kept end-to-end `chains`, channels, data edges, and consistent
//     effective cone scheduling policy.

#ifndef PTPN_PASSES_CONE_PROJECTION_H
#define PTPN_PASSES_CONE_PROJECTION_H

#include <string_view>

#include "lower/trace.h"

namespace ptpn::passes
{

/// Builds the smallest prefix/interference-closed sub-system of `system` that
/// preserves exact timing, blocking, overflow, and deadlock behavior for `task`,
/// remapping both `petri::Net` and `lower::LoweringTrace`.
/// Throws `std::invalid_argument` when `task` is absent from `system.trace`.
[[nodiscard]] lower::LoweredSystem project_task_cone(const lower::LoweredSystem &system, std::string_view task);

} // namespace ptpn::passes

#endif // PTPN_PASSES_CONE_PROJECTION_H
