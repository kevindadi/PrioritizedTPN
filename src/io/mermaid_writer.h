#ifndef PTPN_IO_MERMAID_WRITER_H
#define PTPN_IO_MERMAID_WRITER_H

#include <string>

#include "model/tdg/graph.h"

namespace ptpn::io
{

/// Renders a `tdg::Graph` as a Mermaid flowchart (`flowchart TD` / `LR`) with
/// subgraphs, locks, fork/join nodes, and edge timing labels.
[[nodiscard]] std::string format_tdg_mermaid(const tdg::Graph &graph);
bool write_tdg_mermaid(const tdg::Graph &graph, const std::string &path);

} // namespace ptpn::io

#endif // PTPN_IO_MERMAID_WRITER_H
