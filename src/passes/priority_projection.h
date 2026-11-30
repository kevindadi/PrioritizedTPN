#ifndef PTPN_PASSES_PRIORITY_PROJECTION_H
#define PTPN_PASSES_PRIORITY_PROJECTION_H

#include <string_view>

#include "model/tdg/graph.h"

namespace ptpn::passes {

// Projects a TDG onto the priority prefix containing `target` on its assigned
// core (independent fixed-priority resume startup-job response model class).
// Throws ptpn::UnsupportedClassError outside that model class.
[[nodiscard]] tdg::Graph project_priority_wcrt(const tdg::Graph& graph, std::string_view target);

}  // namespace ptpn::passes

#endif  // PTPN_PASSES_PRIORITY_PROJECTION_H
