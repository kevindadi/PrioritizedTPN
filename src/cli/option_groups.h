#ifndef CLI_OPTION_GROUPS_H
#define CLI_OPTION_GROUPS_H

#include <CLI/CLI.hpp>
#include <string>

#include "app/common.h"
#include "model/types.h"

namespace cli {

void add_priority_wcrt_option(CLI::App* cmd, app::PipelineOptions& opts);

// `--diagnostics json` and `--diagnostics-file PATH`: selects the versioned
// diagnostics envelope transport.
void add_diagnostics_options(CLI::App* cmd, app::DiagnosticsOptions& diagnostics);

// `--export-tdg`, `--export-wcet`, `--export-ptpn`, `--export-scg` and
// `--export-metrics`. `--export-tdg` writes a Mermaid flowchart (.mmd);
// `--export-ptpn` and `--export-scg` write Graphviz DOT files.
void add_export_target_options(CLI::App* cmd, app::ExportTargets& exports);

// Analysis options shared by `tdg` and `ptpn`: state-space bounds,
// canonicalization/reduction modes, extrapolation, suspension clocks and the
// WCRT time horizon, plus the diagnostics and export groups.
void add_common_pipeline_options(CLI::App* cmd, app::PipelineOptions& opts);

// Parses a `--policy` value, throwing CLI::ValidationError for unknown names.
SchedulePolicy parse_policy_option(const std::string& policy);

}  // namespace cli

#endif  // CLI_OPTION_GROUPS_H
