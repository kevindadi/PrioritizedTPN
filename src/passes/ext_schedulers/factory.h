// ============================================================================
// Module: passes/ext_schedulers/factory.h
// Role:   Factory constructing the concrete `engine::ISchedulerRule` for any
//         pure or lowered P-TPN system (`DefaultPtpnRule`, `PipRule`, `PcpRule`,
//         `SrpRule`, `EdfRule`, `FifoRule`, `LlfRule`), optionally composed
//         across heterogeneous per-core policies (`CompositeCoreSchedulerRule`)
//         and wrapped by hardware interrupt semantics (`InterruptOverlayRule`).
// ============================================================================

#ifndef PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H
#define PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H

#include <memory>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "model/tdg/policy.h"

namespace ptpn::passes::ext
{

/// Selects and composes the scheduler rule for a lowered system or pure net.
/// - Pure P-TPN policies (`Fixed`, `FixedResume`, `FixedRestart`, `Rm`, `Dm`)
///   instantiate `engine::DefaultPtpnRule`.
/// - External job-clock (`Edf`, `Fifo`, `Llf`) and resource-protocol (`Pip`,
///   `Pcp`, `Srp`) policies instantiate their isolated rules using `LoweringTrace`.
/// - Heterogeneous `core_policies` are composed via `CompositeCoreSchedulerRule`
///   (rejecting incompatible cross-core PCP + non-PCP mutex sharing and mixed
///   release-clock + laxity-clock cores with `UnsupportedClassError`).
/// - Systems with hardware interrupts (`trace->has_interrupts()`) are wrapped in
///   `InterruptOverlayRule` enforcing 3-tier NMI / IRQ-locked / task preemption.
[[nodiscard]] std::unique_ptr<engine::ISchedulerRule> make_scheduler_rule(tdg::SchedulePolicy policy,
                                                                          const petri::Net &net,
                                                                          const lower::LoweringTrace *trace = nullptr);

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_FACTORY_H
