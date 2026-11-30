#ifndef PTPN_MODEL_TDG_POLICY_H
#define PTPN_MODEL_TDG_POLICY_H

#include <string>
#include <string_view>

namespace ptpn::tdg {

enum class LockKind { Mutex, Spin, Unknown };

inline LockKind lock_kind_from_name(std::string_view lock_name) noexcept {
  if (lock_name.starts_with("mutex")) {
    return LockKind::Mutex;
  }
  if (lock_name.starts_with("spin")) {
    return LockKind::Spin;
  }
  return LockKind::Unknown;
}

enum class SchedulePolicy {
  Fixed,
  FixedRestart,
  FixedResume,
  Rm,
  Dm,
  Edf,
  Llf,
  Fifo,
  Pip,
  Pcp,
  Srp,
  Unknown
};

SchedulePolicy parse_schedule_policy(std::string_view policy);
std::string to_string(SchedulePolicy policy);

inline bool is_resume_policy(SchedulePolicy policy) noexcept {
  return policy == SchedulePolicy::Fixed || policy == SchedulePolicy::FixedResume ||
         policy == SchedulePolicy::Rm || policy == SchedulePolicy::Dm ||
         policy == SchedulePolicy::Pip || policy == SchedulePolicy::Pcp ||
         policy == SchedulePolicy::Srp || policy == SchedulePolicy::Edf ||
         policy == SchedulePolicy::Llf;
}

}  // namespace ptpn::tdg

#endif  // PTPN_MODEL_TDG_POLICY_H
