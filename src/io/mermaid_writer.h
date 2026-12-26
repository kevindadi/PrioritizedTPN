// ============================================================================
// Module: io/mermaid_writer.h
// Role:   Mermaid flowchart renderer (`flowchart LR`) for `tdg::Graph`
//         visualizing per-core subgraphs, tasks/ISRs, sync vertices, locks,
//         release bindings (periodic/sporadic/offset/jitter), and edge kinds.
// Invariants:
//   - Every TDG node ID is mapped through a deterministic, collision-free
//     Mermaid identifier table with an `n_` prefix and `_2`/`_3` suffixes,
//     preventing collisions across sanitized names, Mermaid reserved words,
//     and `subgraph core_<k>` blocks.
//   - Legacy multi-lock (`k >= 2`) segment labels mirror `lower/lower.cpp`
//     strict LIFO nested lock spans (`depth = min(i, 2k - i)`).
//   - Dashed annotation edges (`edge.is_dashed()`) are checked before semantic
//     edge kinds (`Dataflow`, `Channel`, `Branch`, `Precedence`) so dashed
//     annotations never render as functional arrows.
// Boundaries:
//   - Pure read-only visualization serialization; never mutates the TDG.
// ============================================================================

#ifndef PTPN_IO_MERMAID_WRITER_H
#define PTPN_IO_MERMAID_WRITER_H

#include <string>

#include "model/tdg/graph.h"

namespace ptpn::io
{

/// Renders a `tdg::Graph` as a Mermaid flowchart (`flowchart LR`) with
/// per-core subgraphs, lock/segment annotations, fork/join vertices, and
/// visually distinct precedence, XOR branch, dataflow, FIFO channel, and
/// dashed annotation edges.
[[nodiscard]] std::string format_tdg_mermaid(const tdg::Graph &graph);
/// Writes `format_tdg_mermaid` output to `path`.
bool write_tdg_mermaid(const tdg::Graph &graph, const std::string &path);

} // namespace ptpn::io

#endif // PTPN_IO_MERMAID_WRITER_H
