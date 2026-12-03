#ifndef PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H
#define PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H

#include <memory>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "model/tdg/policy.h"

namespace ptpn::passes::ext
{

// Selects the scheduler rule for a lowered system or pure net.
// Pure P-TPN policies (Fixed, FixedResume, FixedRestart, Rm, Dm) return
// engine::DefaultPtpnRule; external clock/protocol policies (Edf, Fifo, Llf,
// Pip, Pcp, Srp) instantiate their isolated rule using LoweringTrace.
[[nodiscard]] std::unique_ptr<engine::ISchedulerRule> make_scheduler_rule(tdg::SchedulePolicy policy,
                                                                          const petri::Net &net,
                                                                          const lower::LoweringTrace *trace = nullptr);

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H
