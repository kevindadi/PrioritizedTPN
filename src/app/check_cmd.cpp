#include "app/check_cmd.h"

#include <algorithm>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#include "common/diagnostics.h"
#include "parse/json.h"

namespace app {

int run_tdg_check(const CheckCommandOptions& opts, ptpn::Diagnostics* diagnostics) {
  ptpn::Diagnostics local;
  ptpn::Diagnostics& collector = diagnostics != nullptr ? *diagnostics : local;

  parse::Parser parser;
  const auto parse_result = parser.parse_file(opts.input_file);
  if (!parse_result.success) {
    collector.append(parser.diagnostics());
    if (diagnostics == nullptr) {
      std::cerr << "ERROR: Failed to parse JSON file: " << parse_result.error_message << '\n';
      return 1;
    }
    return collector.exit_code();
  }

  parser.validate(/*allow_pending_time=*/true);
  collector.append(parser.diagnostics());

  const std::size_t task_count = static_cast<std::size_t>(std::count_if(
      parser.get_nodes().begin(), parser.get_nodes().end(),
      [](const parse::JsonNode& node) { return node.type == "task"; }));
  const std::size_t edge_count = parser.get_edges().size();

  const bool ok = collector.ok();
  if (ok) {
    collector.set_result(
        nlohmann::json{{"pending_measurements", parser.collect_pending_measurements()}});
  }

  if (diagnostics == nullptr) {
    print_legacy_diagnostics(collector);
  }

  std::cerr << "TDG check: " << task_count << " tasks, " << edge_count << " edges, "
            << (ok ? std::string("ok") : std::string("failed")) << '\n';

  if (diagnostics == nullptr) {
    return ok ? 0 : 1;
  }
  return collector.exit_code();
}

}  // namespace app
