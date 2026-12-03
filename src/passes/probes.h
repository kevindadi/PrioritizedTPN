#ifndef PTPN_PASSES_PROBES_H
#define PTPN_PASSES_PROBES_H

#include <vector>

#include "engine/state_class.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes
{

// Derives engine-level JobClockProbes from LoweringTrace without exposing TDG
// or lowering chain structure to the symbolic engine.
[[nodiscard]] std::vector<engine::JobClockProbe> build_job_probes(const petri::Net &net,
                                                                  const lower::LoweringTrace &trace);

} // namespace ptpn::passes

#endif // PTPN_PASSES_PROBES_H
