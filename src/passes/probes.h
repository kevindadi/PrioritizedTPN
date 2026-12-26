// ============================================================================
// Module: passes/probes.h
// Role:   Adapter deriving engine-level `JobClockProbe` descriptors from
//         `lower::LoweringTrace`, keeping `engine/` decoupled from TDG and
//         lowering provenance.
// Contract:
//   - Returned vector is 1-to-1 aligned with `trace.tasks` ordinals.
//   - `probe.is_isr` mirrors `TaskTrace::is_isr` so engine clock-layout masks
//     exclude ISRs from job-clock allocation and `priority_branches` delegates
//     ISR spinlock accounting exclusively to `InterruptOverlayRule`.
//   - `probe.spin_spans` preserves per-spinlock structure (while legacy flat
//     spinlock vectors stay populated for backwards compatibility).
//   - Defensive fallbacks populate `entry_places`, `entry_place`, and
//     `in_flight_places` consistently with `MetricsAnalyzer` and `LockTopology`.
// ============================================================================

#ifndef PTPN_PASSES_PROBES_H
#define PTPN_PASSES_PROBES_H

#include <vector>

#include "engine/state_class.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes
{

/// Derives engine-level `JobClockProbe` descriptors from `LoweringTrace`
/// without exposing TDG or lowering chain structure to the symbolic engine.
[[nodiscard]] std::vector<engine::JobClockProbe> build_job_probes(const petri::Net &net,
                                                                  const lower::LoweringTrace &trace);

} // namespace ptpn::passes

#endif // PTPN_PASSES_PROBES_H
