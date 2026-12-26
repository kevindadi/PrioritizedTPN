// Priority-prefix projection pass (`--priority-wcrt`) over `tdg::Graph`.
//
// Soundness preconditions enforced before dropping lower-priority and other-core
// tasks:
//   - Target core runs fixed-priority resume (`Fixed` / `FixedResume`) with unit
//     core capacity (`1`), unit task place capacity (`1`), and FIFO equal-priority
//     tie-breaking (`Arbitrary` ties break equal-priority / CRPD soundness).
//   - No hardware interrupts (ISRs), no shared locks, no non-dataflow inter-task
//     edges, and no task (visible or hidden) using `OverrunPolicy::Abort`/`Unknown`.
//   - All platform core specifications and `core_policies` (including hidden cores)
//     have valid core IDs, policies, capacities, speeds, and non-negative CRPD costs.
//   - All `start_bindings` reference existing tasks with 0 or 1 tokens, target has
//     a startup job, and `periodic_bindings` apply only to hidden tasks.

#ifndef PTPN_PASSES_PRIORITY_PROJECTION_H
#define PTPN_PASSES_PRIORITY_PROJECTION_H

#include <string_view>

#include "model/tdg/graph.h"

namespace ptpn::passes
{

/// Projects a `tdg::Graph` onto the priority prefix containing `target` on its
/// assigned core (independent fixed-priority resume startup-job response class).
/// Throws `ptpn::UnsupportedClassError` whenever any soundness precondition fails.
[[nodiscard]] tdg::Graph project_priority_wcrt(const tdg::Graph &graph, std::string_view target);

} // namespace ptpn::passes

#endif // PTPN_PASSES_PRIORITY_PROJECTION_H
