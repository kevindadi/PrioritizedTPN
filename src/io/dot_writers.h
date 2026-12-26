// ============================================================================
// Module: io/dot_writers.h
// Role:   Graphviz DOT and textual debug formatters for lowered Priority Time
//         Petri Nets (`petri::Net`) and symbolic State-Class Graphs
//         (`engine::ZoneGraph` / `engine::StateClass`).
// Invariants:
//   - `format_ptpn_dot` assigns disjoint index-based DOT node IDs (`p_<idx>`
//     for places, `t_<idx>` for transitions) while keeping human-readable names
//     in `label="..."`, preventing Graphviz node collisions when names match.
//   - `format_ptpn_dot` preserves `shape="circle"`, `shape="box"`, and `->`
//     syntax relied upon by benchmark structural counters.
//   - `format_scg_dot` renders signed `ClockKind::Laxity` lower bounds without
//     clamping unbounded entries to `0` (`-∞` when `D[0, i] == INF_TIME`),
//     guards all DBM loops against `clock_vars.size()`, and evaluates implied
//     difference bounds in 64-bit signed arithmetic to prevent overflow.
// Boundaries:
//   - Pure read-only visualization/debugging serialization; never mutates the
//     net or state-class graph.
// ============================================================================

#ifndef PTPN_IO_DOT_WRITERS_H
#define PTPN_IO_DOT_WRITERS_H

#include <span>
#include <string>

#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::io
{

/// Formats the lowered P-TPN net as Graphviz DOT, optionally classifying CPU
/// and lock resource places using `LoweringTrace`.
[[nodiscard]] std::string format_ptpn_dot(const petri::Net &net, const lower::LoweringTrace *trace = nullptr);
/// Writes `format_ptpn_dot` output to `path`.
bool write_ptpn_dot(const petri::Net &net, const std::string &path, const lower::LoweringTrace *trace = nullptr);

/// Formats a discrete marking vector as a human-readable `[place, ...]` string.
[[nodiscard]] std::string format_scg_marking(const petri::Net &net, std::span<const int> marking);
/// Formats a full symbolic state class (marking, enabled/suspended sets, and
/// named DBM matrix) for tooltips and debugging.
[[nodiscard]] std::string format_scg_state_dump(const engine::StateClass &state, const petri::Net &net);
/// Formats the symbolic State-Class Graph (`ZoneGraph`) as Graphviz DOT.
[[nodiscard]] std::string format_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net);
/// Writes `format_scg_dot` output to `path`.
bool write_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net, const std::string &path);

} // namespace ptpn::io

#endif // PTPN_IO_DOT_WRITERS_H
