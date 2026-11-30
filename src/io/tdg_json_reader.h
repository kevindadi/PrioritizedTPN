#ifndef PTPN_IO_TDG_JSON_READER_H
#define PTPN_IO_TDG_JSON_READER_H

#include <optional>
#include <string>
#include <string_view>

#include "common/diagnostics.h"
#include "common/result.h"
#include "model/tdg/graph.h"
#include "model/tdg/policy.h"

namespace ptpn::io {

struct TdgReadOptions {
  bool allow_pending_time = false;
  bool validate = true;
  std::optional<tdg::SchedulePolicy> policy_override;
};

// Parses and validates a TDG JSON string into tdg::Graph.
// Emits structured syntax (E-SYN-*) and validation (E-VAL-*) diagnostics when
// `diagnostics != nullptr`.
Result<tdg::Graph> read_tdg_json_string(std::string_view json_text,
                                        std::string_view source_label = "<memory>",
                                        const TdgReadOptions& options = {},
                                        Diagnostics* diagnostics = nullptr);

// Reads, parses, and validates a TDG JSON file from `path`.
Result<tdg::Graph> read_tdg_json_file(const std::string& path, const TdgReadOptions& options = {},
                                      Diagnostics* diagnostics = nullptr);

}  // namespace ptpn::io

#endif  // PTPN_IO_TDG_JSON_READER_H
