// ============================================================================
// Module: io/static_analysis_json.h
// Role:   Unified structured JSON builders and nlohmann ADL hooks for all
//         analysis outputs (`ptpn.static-analysis` v1, metrics, telemetry,
//         WCET, allocation, and `ptpn-diagnostics` v1 envelopes).
// Invariants:
//   - All four analysis JSON builders (`build_static_analysis_report_json`,
//     `build_metrics_json`, `build_telemetry_json`, and
//     `build_analysis_diagnostics_result_json`) agree on `truncated`,
//     `schedulable` (`null` when `Unknown`), `wcrt_lb_valid` gating,
//     deadlock reporting (`!deadlock_states.empty()`), and `counterexample`
//     classification.
//   - Unobserved tasks/chains emit `null` for response-time metrics rather
//     than synthetic `0`, while `wcrt_infinite` distinguishes unbounded WCRT
//     from unobserved `null`.
// Boundaries:
//   - Pure read-only serialization of domain structs; never mutates reports
//     or performs analysis.
// ============================================================================

#ifndef PTPN_IO_STATIC_ANALYSIS_JSON_H
#define PTPN_IO_STATIC_ANALYSIS_JSON_H

#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <string_view>

#include "common/diagnostic_codes.h"
#include "common/diagnostics.h"
#include "model/tdg/graph.h"
#include "verify/allocation.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace ptpn::io
{

inline constexpr std::string_view kStaticAnalysisSchema = "ptpn.static-analysis";
inline constexpr int kStaticAnalysisSchemaVersion = 1;

using OrderedJson = nlohmann::ordered_json;

/// Options controlling the dedicated static-analysis JSON report output.
struct StaticAnalysisJsonOptions
{
    int indent = 2;
    bool include_witness_traces = true;
    bool include_certificates = true;
    bool include_diagnostics = true;
};

// ---------------------------------------------------------------------------
// Dedicated Static Analysis JSON builders (schema: ptpn.static-analysis v1)
// ---------------------------------------------------------------------------

[[nodiscard]] OrderedJson to_ordered_json(const verify::TimeValue &value);
[[nodiscard]] OrderedJson to_ordered_json(const verify::WitnessStep &step);
[[nodiscard]] OrderedJson to_ordered_json(const verify::NonCompletionStep &step);
[[nodiscard]] OrderedJson to_ordered_json(const verify::NonCompletionCertificate &cert);
[[nodiscard]] OrderedJson to_ordered_json(const verify::TaskMetrics::PeriodicStep &step);
[[nodiscard]] OrderedJson to_ordered_json(const verify::TaskMetrics::PeriodicCertificate &cert);
[[nodiscard]] OrderedJson to_ordered_json(const verify::SuspensionEpisodeWitness &witness);
[[nodiscard]] OrderedJson to_ordered_json(const verify::SuspensionMetrics &susp, bool include_witness = true);
[[nodiscard]] OrderedJson to_ordered_json(const verify::WitnessDecompositionEvent &event);
[[nodiscard]] OrderedJson to_ordered_json(const verify::WitnessDecomposition &decomp, bool include_events = true);
[[nodiscard]] OrderedJson to_ordered_json(const verify::LockMetrics &lock);
[[nodiscard]] OrderedJson to_ordered_json(const verify::CoreMetrics &core, bool always_include_core_meta = true);
[[nodiscard]] OrderedJson to_ordered_json(const verify::ChannelMetrics &channel);
[[nodiscard]] OrderedJson to_ordered_json(const verify::HorizonInfo &horizon, bool deadlock_analysis_certified);
[[nodiscard]] OrderedJson to_ordered_json(const Diagnostic &diagnostic);
[[nodiscard]] OrderedJson to_ordered_json(const Diagnostics &diagnostics);

[[nodiscard]] OrderedJson build_static_analysis_task_json(const verify::TaskMetrics &task,
                                                          const verify::MetricsReport &report,
                                                          const StaticAnalysisJsonOptions &options = {});

[[nodiscard]] OrderedJson build_static_analysis_chain_json(const verify::ChainMetrics &chain,
                                                           const verify::MetricsReport &report,
                                                           const StaticAnalysisJsonOptions &options = {});

[[nodiscard]] OrderedJson build_static_analysis_report_json(const verify::MetricsReport &report,
                                                            const Diagnostics *diagnostics = nullptr,
                                                            const StaticAnalysisJsonOptions &options = {});

[[nodiscard]] OrderedJson build_static_analysis_report_json(const verify::AnalysisWorkflowResult &result,
                                                            const Diagnostics *diagnostics = nullptr,
                                                            const StaticAnalysisJsonOptions &options = {});

[[nodiscard]] std::string format_static_analysis_json(const verify::MetricsReport &report,
                                                      const Diagnostics *diagnostics = nullptr,
                                                      const StaticAnalysisJsonOptions &options = {});

[[nodiscard]] std::string format_static_analysis_json(const verify::AnalysisWorkflowResult &result,
                                                      const Diagnostics *diagnostics = nullptr,
                                                      const StaticAnalysisJsonOptions &options = {});

bool write_static_analysis_json(const verify::MetricsReport &report, const std::string &path,
                                const Diagnostics *diagnostics = nullptr,
                                const StaticAnalysisJsonOptions &options = {});

bool write_static_analysis_json(const verify::AnalysisWorkflowResult &result, const std::string &path,
                                const Diagnostics *diagnostics = nullptr,
                                const StaticAnalysisJsonOptions &options = {});

// ---------------------------------------------------------------------------
// Compatible structured JSON builders for existing CLI/export schemas
// ---------------------------------------------------------------------------

[[nodiscard]] OrderedJson build_periodic_noncompletion_json(const verify::MetricsReport &report);
[[nodiscard]] OrderedJson build_metrics_json(const verify::MetricsReport &report);
[[nodiscard]] OrderedJson build_telemetry_json(const verify::MetricsReport &report);
[[nodiscard]] OrderedJson build_wcet_json(const tdg::Graph &graph);
[[nodiscard]] OrderedJson build_allocation_json(const verify::AllocationReport &report);
[[nodiscard]] OrderedJson build_check_diagnostics_result_json(const tdg::Graph &graph);
[[nodiscard]] OrderedJson build_inspect_diagnostics_result_json(std::string_view description);
[[nodiscard]] OrderedJson build_explain_diagnostics_result_json(std::span<const DiagnosticCodeInfo> codes);
[[nodiscard]] OrderedJson build_allocation_diagnostics_result_json(const verify::AllocationReport &report);
[[nodiscard]] OrderedJson build_skipped_analysis_diagnostics_result_json(const tdg::Graph &graph);
[[nodiscard]] OrderedJson build_analysis_diagnostics_result_json(const verify::AnalysisWorkflowResult &result);
[[nodiscard]] OrderedJson build_diagnostics_envelope_json(const Diagnostics &diagnostics);

} // namespace ptpn::io

// ---------------------------------------------------------------------------
// Standard nlohmann::json / nlohmann::ordered_json ADL serialization hooks
// ---------------------------------------------------------------------------

namespace ptpn
{
void to_json(nlohmann::ordered_json &j, const Diagnostic &diagnostic);
void to_json(nlohmann::json &j, const Diagnostic &diagnostic);
void to_json(nlohmann::ordered_json &j, const Diagnostics &diagnostics);
void to_json(nlohmann::json &j, const Diagnostics &diagnostics);
} // namespace ptpn

namespace ptpn::verify
{
void to_json(nlohmann::ordered_json &j, const TimeValue &value);
void to_json(nlohmann::json &j, const TimeValue &value);
void to_json(nlohmann::ordered_json &j, const WitnessStep &step);
void to_json(nlohmann::json &j, const WitnessStep &step);
void to_json(nlohmann::ordered_json &j, const NonCompletionStep &step);
void to_json(nlohmann::json &j, const NonCompletionStep &step);
void to_json(nlohmann::ordered_json &j, const NonCompletionCertificate &cert);
void to_json(nlohmann::json &j, const NonCompletionCertificate &cert);
void to_json(nlohmann::ordered_json &j, const TaskMetrics::PeriodicStep &step);
void to_json(nlohmann::json &j, const TaskMetrics::PeriodicStep &step);
void to_json(nlohmann::ordered_json &j, const TaskMetrics::PeriodicCertificate &cert);
void to_json(nlohmann::json &j, const TaskMetrics::PeriodicCertificate &cert);
void to_json(nlohmann::ordered_json &j, const SuspensionEpisodeWitness &witness);
void to_json(nlohmann::json &j, const SuspensionEpisodeWitness &witness);
void to_json(nlohmann::ordered_json &j, const SuspensionMetrics &susp);
void to_json(nlohmann::json &j, const SuspensionMetrics &susp);
void to_json(nlohmann::ordered_json &j, const WitnessDecompositionEvent &event);
void to_json(nlohmann::json &j, const WitnessDecompositionEvent &event);
void to_json(nlohmann::ordered_json &j, const WitnessDecomposition &decomp);
void to_json(nlohmann::json &j, const WitnessDecomposition &decomp);
void to_json(nlohmann::ordered_json &j, const LockMetrics &lock);
void to_json(nlohmann::json &j, const LockMetrics &lock);
void to_json(nlohmann::ordered_json &j, const CoreMetrics &core);
void to_json(nlohmann::json &j, const CoreMetrics &core);
void to_json(nlohmann::ordered_json &j, const ChannelMetrics &channel);
void to_json(nlohmann::json &j, const ChannelMetrics &channel);
void to_json(nlohmann::ordered_json &j, const MetricsReport &report);
void to_json(nlohmann::json &j, const MetricsReport &report);
void to_json(nlohmann::ordered_json &j, const AllocationReport &report);
void to_json(nlohmann::json &j, const AllocationReport &report);
void to_json(nlohmann::ordered_json &j, const AnalysisWorkflowResult &result);
void to_json(nlohmann::json &j, const AnalysisWorkflowResult &result);
} // namespace ptpn::verify

#endif // PTPN_IO_STATIC_ANALYSIS_JSON_H
