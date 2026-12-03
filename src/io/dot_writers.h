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

/// Formats the lowered P-TPN net as Graphviz DOT, optionally grouping task chains
/// using `LoweringTrace`.
[[nodiscard]] std::string format_ptpn_dot(const petri::Net &net, const lower::LoweringTrace *trace = nullptr);
bool write_ptpn_dot(const petri::Net &net, const std::string &path, const lower::LoweringTrace *trace = nullptr);

/// Formats a discrete marking vector as a human-readable `place=tokens` string.
[[nodiscard]] std::string format_scg_marking(const petri::Net &net, std::span<const int> marking);
/// Formats a full symbolic state class (marking + DBM inequalities) for debugging.
[[nodiscard]] std::string format_scg_state_dump(const engine::StateClass &state, const petri::Net &net);
/// Formats the symbolic State-Class Graph (ZoneGraph) as Graphviz DOT.
[[nodiscard]] std::string format_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net);
bool write_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net, const std::string &path);

} // namespace ptpn::io

#endif // PTPN_IO_DOT_WRITERS_H
