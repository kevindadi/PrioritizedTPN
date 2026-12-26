// ============================================================================
// Module: io/tdg_json_reader.h
// Role:   JSON front-end parser and schema validator translating TDG JSON
//         documents into the single-source-of-truth `tdg::Graph` IR.
// Invariants:
//   - All malformed JSON syntax emits `E-SYN-001` (with source line/column);
//     unreadable files emit `E-SYN-002`; schema/type/alias/misplaced-field
//     violations fail closed with `E-VAL-033`.
//   - Raw scheduling policy fields (`policy`, `core_policies`, `cores[].policy`)
//     are validated BEFORE `TdgReadOptions::policy_override` clears/replaces
//     them, ensuring typos or out-of-range core IDs are never masked.
//   - Conflicting alias keys (e.g. `kind`/`type`, `time`/`min`+`max`,
//     `lock`/`resource`, `join_policy`/`join`, `min_inter_arrival`/
//     `min_interarrival`/`period`, ISR `priority`/`irq_priority`) are rejected
//     consistently rather than silently shadowed.
// Boundaries:
//   - Pure front-end I/O and validation; performs no lowering or analysis.
// ============================================================================

#ifndef PTPN_IO_TDG_JSON_READER_H
#define PTPN_IO_TDG_JSON_READER_H

#include <optional>
#include <string>
#include <string_view>

#include "common/diagnostics.h"
#include "common/result.h"
#include "model/tdg/graph.h"
#include "model/tdg/policy.h"

namespace ptpn::io
{

/// Options controlling TDG JSON parsing, validation, and CLI policy overrides.
struct TdgReadOptions
{
    bool allow_pending_time = false;
    bool validate = true;
    std::optional<tdg::SchedulePolicy> policy_override;
};

/// Parses and optionally validates a TDG JSON string into `tdg::Graph`.
/// Emits structured syntax (`E-SYN-*`) and validation (`E-VAL-*`) diagnostics
/// when `diagnostics != nullptr`.
Result<tdg::Graph> read_tdg_json_string(std::string_view json_text, std::string_view source_label = "<memory>",
                                        const TdgReadOptions &options = {}, Diagnostics *diagnostics = nullptr);

/// Reads, parses, and optionally validates a TDG JSON file from `path`.
/// Emits `E-SYN-002` when the file cannot be opened.
Result<tdg::Graph> read_tdg_json_file(const std::string &path, const TdgReadOptions &options = {},
                                      Diagnostics *diagnostics = nullptr);

} // namespace ptpn::io

#endif // PTPN_IO_TDG_JSON_READER_H
