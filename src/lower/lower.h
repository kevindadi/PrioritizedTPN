#ifndef PTPN_LOWER_LOWER_H
#define PTPN_LOWER_LOWER_H

#include <optional>
#include <string>

#include "common/diagnostics.h"
#include "common/result.h"
#include "lower/trace.h"
#include "model/tdg/graph.h"

namespace ptpn::lower {

struct LowerOptions {
  std::optional<tdg::SchedulePolicy> policy_override;
  petri::TieMode tie_mode = petri::TieMode::Fifo;
  bool verify_structure = true;
};

// Lowers a TDG into a pure mathematical petri::Net paired with its semantic
// LoweringTrace. Throws ptpn::UnsupportedClassError on supported-class
// violations and std::runtime_error on malformed graphs.
LoweredSystem lower_tdg(const tdg::Graph& graph, const LowerOptions& options = {});

// Non-throwing wrapper that translates UnsupportedClassError to E-UNS-001 and
// other errors to E-INT-003 when `diagnostics` is provided.
Result<LoweredSystem> try_lower_tdg(const tdg::Graph& graph, const LowerOptions& options = {},
                                    Diagnostics* diagnostics = nullptr);

}  // namespace ptpn::lower

#endif  // PTPN_LOWER_LOWER_H
