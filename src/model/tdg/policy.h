#ifndef PTPN_MODEL_TDG_POLICY_H
#define PTPN_MODEL_TDG_POLICY_H

#include <string>
#include <string_view>

namespace ptpn::tdg
{

/// Concurrency control mechanism for a shared lock resource.
enum class LockKind
{
    Mutex,
    Spin,
    Unknown
};

/// Infers lock kind from legacy naming conventions (`mutex*` vs `spin*`).
inline LockKind lock_kind_from_name(std::string_view lock_name) noexcept
{
    if (lock_name.starts_with("mutex"))
    {
        return LockKind::Mutex;
    }
    if (lock_name.starts_with("spin"))
    {
        return LockKind::Spin;
    }
    return LockKind::Unknown;
}

/// Supported per-system or per-core real-time scheduling and locking policies.
enum class SchedulePolicy
{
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

/// Parses a policy string from TDG JSON or CLI flags into `SchedulePolicy`.
SchedulePolicy parse_schedule_policy(std::string_view policy);

/// Formats a `SchedulePolicy` enum into its canonical CLI/JSON identifier.
std::string to_string(SchedulePolicy policy);

/// Returns true if preempted suspendable tasks retain progress (resume) rather
/// than restarting from zero.
inline bool is_resume_policy(SchedulePolicy policy) noexcept
{
    return policy == SchedulePolicy::Fixed || policy == SchedulePolicy::FixedResume || policy == SchedulePolicy::Rm ||
           policy == SchedulePolicy::Dm || policy == SchedulePolicy::Pip || policy == SchedulePolicy::Pcp ||
           policy == SchedulePolicy::Srp || policy == SchedulePolicy::Edf || policy == SchedulePolicy::Llf;
}

} // namespace ptpn::tdg

#endif // PTPN_MODEL_TDG_POLICY_H
