#ifndef PTPN_IO_JSON_WRITERS_H
#define PTPN_IO_JSON_WRITERS_H

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/diagnostic_codes.h"
#include "common/diagnostics.h"
#include "model/tdg/graph.h"
#include "model/tdg/validate.h"
#include "verify/allocation.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace ptpn::io
{

[[nodiscard]] std::string format_periodic_noncompletion_json(const verify::MetricsReport &report);

[[nodiscard]] std::string format_metrics_json(const verify::MetricsReport &report);
bool write_metrics_json(const verify::MetricsReport &report, const std::string &path);

[[nodiscard]] std::string format_telemetry_json(const verify::MetricsReport &report);
bool write_telemetry_json(const verify::MetricsReport &report, const std::string &path);

[[nodiscard]] std::string format_wcet_json(const tdg::Graph &graph);
bool write_wcet_json(const tdg::Graph &graph, const std::string &path);

[[nodiscard]] std::string format_allocation_json(const verify::AllocationReport &report);
bool write_allocation_json(const verify::AllocationReport &report, const std::string &path);

[[nodiscard]] std::string format_tdg_description(const tdg::Graph &graph, const Diagnostics &validation,
                                                 std::string_view tie_mode = "fifo",
                                                 std::string_view policy_override = {});

[[nodiscard]] std::string format_pending_measurements_text(const tdg::Graph &graph,
                                                           std::span<const tdg::PendingMeasurement> pending,
                                                           std::string_view source_label);

// Attaches command `result` JSON objects onto `diagnostics`. Callers that want
// direct `nlohmann::ordered_json` / `to_json` ADL access should include
// `"io/static_analysis_json.h"`; this header stays lightweight and string-only.
void populate_check_diagnostics_result(Diagnostics &diagnostics, const tdg::Graph &graph);
void populate_inspect_diagnostics_result(Diagnostics &diagnostics, std::string_view description);
void populate_explain_diagnostics_result(Diagnostics &diagnostics, std::span<const DiagnosticCodeInfo> codes);
void populate_allocation_diagnostics_result(Diagnostics &diagnostics, const verify::AllocationReport &report);
void populate_analysis_diagnostics_result(Diagnostics &diagnostics, const verify::AnalysisWorkflowResult &result);

[[nodiscard]] std::string format_diagnostics_json(const Diagnostics &diagnostics, bool pretty = true);
bool write_diagnostics_json(const Diagnostics &diagnostics, const std::string &path);
[[nodiscard]] std::string format_diagnostics_text(const Diagnostics &diagnostics);

} // namespace ptpn::io

#endif // PTPN_IO_JSON_WRITERS_H
