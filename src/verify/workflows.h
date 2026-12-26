// High-level pure-memory verification workflows for TDG and PTPN inputs.
//
// Coordinates optional priority projection, TDG->PTPN lowering, symbolic
// exploration under `None` / `UpperBound` / `Symmetry` / `Cone` / `Screen`
// reduction strategies, metrics analysis, and structured diagnostic emission
// (`R-ANA-001..007`, `E-PERF-001..004`, `E-UNS-001`) without touching JSON
// serialization or the filesystem.

#ifndef PTPN_VERIFY_WORKFLOWS_H
#define PTPN_VERIFY_WORKFLOWS_H

#include <cstddef>
#include <optional>
#include <string>

#include "common/diagnostics.h"
#include "common/result.h"
#include "engine/explorer.h"
#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "verify/metrics.h"

namespace ptpn::verify
{

/// Reachability-reduction strategy selected for a verification workflow run.
enum class WorkflowReduction
{
    None,
    UpperBound,
    Symmetry,
    Cone,
    Screen,
};

/// Configuration parameters for `run_analysis_workflow` and `run_net_workflow`.
struct AnalysisOptions
{
    bool run_analysis = true;
    bool compute_metrics = true;
    bool build_scg_graph = false;

    engine::CanonicalizationMode canonicalization = engine::CanonicalizationMode::Equality;
    WorkflowReduction reduction = WorkflowReduction::None;
    petri::TieMode tie_mode = petri::TieMode::Fifo;
    bool tie_mode_explicit = false;

    bool extrapolation = false;
    bool project_suspension_clocks = true;
    bool completion_observation = true;
    bool stop_on_miss = false;
    bool certify_periodic = false;

    std::optional<int> time_horizon;
    std::size_t max_states = 500000;
    std::size_t lp_query_budget = 4096;
    engine::ResourceBudget budget;

    std::string priority_wcrt_task;
    std::string response_dominance_task;
    bool check_max_suspension = false;
    std::optional<double> max_suspension_threshold;
    std::string max_suspension_task;
    std::string suspension_observer_task;
    std::string ablate_target_task;
    int recovery_cost = 0;
    /// When true, `recovery_cost` was explicitly supplied by the caller (e.g.
    /// `--recovery-cost 0`) and overrides any TDG/JSON `preemption_cost`.
    bool recovery_cost_explicit = false;
};

/// Result bundle returned by `run_analysis_workflow` and `run_net_workflow`.
struct AnalysisWorkflowResult
{
    lower::LoweredSystem system;
    std::optional<engine::ZoneGraph> graph;
    std::optional<MetricsReport> report;

    bool scg_built = false;
    bool exact = false;
    bool max_states_truncated = false;
    bool horizon_truncated = false;
    std::size_t max_states = 0;
    std::string budget_reason;
    bool symmetry_applied = false;
    std::size_t symmetry_group_order = 1;
    long long lowering_ms = 0;
    long long exploration_ms = 0;
    long long metrics_ms = 0;
    double scg_build_ms = 0.0;
};

/// Pure-memory TDG verification workflow: validates focused-response options,
/// lowers the TDG (with optional priority-WCRT projection and explicit recovery
/// cost override), executes full / upper-bound / symmetry / cone / two-stage
/// screen exploration, computes `MetricsReport`, and emits structured diagnostics.
Result<AnalysisWorkflowResult> run_analysis_workflow(const tdg::Graph &graph, const AnalysisOptions &options = {},
                                                     Diagnostics *diagnostics = nullptr);

/// Pure-memory PTPN verification workflow over an arbitrary `(petri::Net,
/// optional LoweringTrace)` pair. Applies focused-response guards consistently;
/// when `trace == nullptr`, structural analysis and pure state-class exploration
/// succeed cleanly without TDG metadata.
Result<AnalysisWorkflowResult> run_net_workflow(const petri::Net &net, const lower::LoweringTrace *trace,
                                                const AnalysisOptions &options = {},
                                                Diagnostics *diagnostics = nullptr);

/// Records analysis findings (`R-ANA-001..007`) and truncation/budget warnings
/// (`E-PERF-001..004`) into `diagnostics`. JSON attachment lives in `io/`.
void record_analysis_diagnostics(Diagnostics *diagnostics, const MetricsReport &report, bool max_states_truncated,
                                 bool horizon_truncated, std::size_t max_states, const std::string &budget_reason = {});

} // namespace ptpn::verify

#endif // PTPN_VERIFY_WORKFLOWS_H
