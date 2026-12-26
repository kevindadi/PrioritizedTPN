// ============================================================================
// Module: lower/lower.h
// Role:   Public API for Minimal Isomorphic Lowering (TDG -> petri::Net +
//         LoweringTrace) and non-throwing diagnostic wrapper.
// ============================================================================

#ifndef PTPN_LOWER_LOWER_H
#define PTPN_LOWER_LOWER_H

#include <optional>
#include <string>

#include "common/diagnostics.h"
#include "common/result.h"
#include "lower/trace.h"
#include "model/tdg/graph.h"

namespace ptpn::lower
{

/// Options controlling TDG-to-P-TPN lowering behavior.
struct LowerOptions
{
    /// Optional scheduling policy override applied globally across all cores.
    std::optional<tdg::SchedulePolicy> policy_override;
    /// Equal-priority tie-breaking mode stored on the resulting petri::Net.
    petri::TieMode tie_mode = petri::TieMode::Fifo;
    /// When true, `tie_mode` overrides any `configuration.tie_mode` in the TDG.
    bool tie_mode_explicit = false;
    /// Optional global preemption/recovery cost override (> 0 overrides TDG preemption_cost).
    std::optional<int> recovery_cost_override;
    /// When true, runs Net::verify_structure() after lowering completes.
    bool verify_structure = true;
};

// Lowers a TDG into a pure mathematical petri::Net paired with its semantic
// LoweringTrace. Throws ptpn::UnsupportedClassError on supported-class
// violations and std::runtime_error on malformed graphs.
LoweredSystem lower_tdg(const tdg::Graph &graph, const LowerOptions &options = {});

// Non-throwing wrapper that translates UnsupportedClassError to E-UNS-001 and
// other errors to E-INT-003 when `diagnostics` is provided.
Result<LoweredSystem> try_lower_tdg(const tdg::Graph &graph, const LowerOptions &options = {},
                                    Diagnostics *diagnostics = nullptr);

} // namespace ptpn::lower

#endif // PTPN_LOWER_LOWER_H
