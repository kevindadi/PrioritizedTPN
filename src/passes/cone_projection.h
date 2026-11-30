#ifndef PTPN_PASSES_CONE_PROJECTION_H
#define PTPN_PASSES_CONE_PROJECTION_H

#include <string_view>

#include "lower/trace.h"

namespace ptpn::passes {

// Builds the smallest prefix-closed sub-system of `system` that can influence
// the response time of `task`, remapping both petri::Net and LoweringTrace.
// Throws std::invalid_argument when `task` is absent from `system.trace`.
[[nodiscard]] lower::LoweredSystem project_task_cone(const lower::LoweredSystem& system,
                                                     std::string_view task);

}  // namespace ptpn::passes

#endif  // PTPN_PASSES_CONE_PROJECTION_H
