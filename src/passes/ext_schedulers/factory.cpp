#include "passes/ext_schedulers/factory.h"

#include "common/result.h"
#include "passes/ext_schedulers/edf_fifo_llf.h"
#include "passes/ext_schedulers/pip_pcp_srp.h"

namespace ptpn::passes::ext {

std::unique_ptr<engine::ISchedulerRule> make_scheduler_rule(tdg::SchedulePolicy policy,
                                                            const petri::Net& net,
                                                            const lower::LoweringTrace* trace) {
  std::unique_ptr<engine::ISchedulerRule> rule;
  const auto require_trace = [&](const char* name) -> const lower::LoweringTrace& {
    if (trace == nullptr) {
      throw UnsupportedClassError(
          std::string(name) + " scheduling policy requires LoweringTrace metadata",
          "policy:" + tdg::to_string(policy));
    }
    return *trace;
  };

  switch (policy) {
    case tdg::SchedulePolicy::Fixed:
    case tdg::SchedulePolicy::FixedResume:
    case tdg::SchedulePolicy::Rm:
    case tdg::SchedulePolicy::Dm:
      rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume);
      break;
    case tdg::SchedulePolicy::FixedRestart:
      rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Restart);
      break;
    case tdg::SchedulePolicy::Pip:
      rule = std::make_unique<PipRule>(net, require_trace("PIP"));
      break;
    case tdg::SchedulePolicy::Pcp:
      rule = std::make_unique<PcpRule>(net, require_trace("PCP"));
      break;
    case tdg::SchedulePolicy::Srp:
      rule = std::make_unique<SrpRule>(net, require_trace("SRP"));
      break;
    case tdg::SchedulePolicy::Edf:
      rule = std::make_unique<EdfRule>(net, require_trace("EDF"));
      break;
    case tdg::SchedulePolicy::Fifo:
      rule = std::make_unique<FifoRule>(net, require_trace("FIFO"));
      break;
    case tdg::SchedulePolicy::Llf:
      rule = std::make_unique<LlfRule>(net, require_trace("LLF"));
      break;
    case tdg::SchedulePolicy::Unknown:
    default:
      rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::NonPreemptive);
      break;
  }

  rule->set_tie_mode(net.tie_mode());
  return rule;
}

}  // namespace ptpn::passes::ext
