// ============================================================================
// Module: model/tdg/policy.h
// Role:   Scheduling, resource-kind, overrun, tie-breaking, and end-to-end
//         chain semantic enums and canonical string parsers/formatters for TDG.
// ============================================================================

#ifndef PTPN_MODEL_TDG_POLICY_H
#define PTPN_MODEL_TDG_POLICY_H

#include <string>
#include <string_view>

namespace ptpn::tdg
{

/// Concurrency control mechanism for a shared resource.
enum class LockKind
{
    Mutex,
    Spin,
    Semaphore,
    Unknown
};

/// Infers resource kind from legacy naming conventions (`mutex*`, `spin*`, `sem*`).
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
    if (lock_name.starts_with("sem"))
    {
        return LockKind::Semaphore;
    }
    return LockKind::Unknown;
}

/// Job-arrival overrun policy when a new release arrives while a prior job is pending.
enum class OverrunPolicy
{
    Drop,
    Queue,
    Abort,
    Unknown
};

/// Equal-priority tie-breaking mode specified at the TDG configuration level.
enum class TdgTieMode
{
    Fifo,
    Arbitrary,
    Unknown
};

/// End-to-end cause-effect chain timing semantics.
enum class ChainSemantics
{
    Precedence,   // Event-triggered precedence latency (first release -> last completion)
    DataAge,      // Maximum Data Age (Feiertag MDA: first release -> last read/completion before overwrite)
    ReactionTime, // Maximum Reaction Time (Feiertag MRT: missed sample -> next read -> first completion)
    Unknown
};

/// Parses an overrun policy identifier (`"drop"`, `"queue"`, `"abort"`).
OverrunPolicy parse_overrun_policy(std::string_view policy);

/// Formats an `OverrunPolicy` into its canonical JSON/CLI identifier.
std::string to_string(OverrunPolicy policy);

/// Parses a TDG tie-mode identifier (`"fifo"`, `"arbitrary"`).
TdgTieMode parse_tdg_tie_mode(std::string_view mode);

/// Formats a `TdgTieMode` into its canonical JSON/CLI identifier.
std::string to_string(TdgTieMode mode);

/// Parses an end-to-end chain semantics identifier (`"precedence"`, `"data_age"`, `"reaction_time"`).
ChainSemantics parse_chain_semantics(std::string_view semantics);

/// Formats a `ChainSemantics` into its canonical JSON/CLI identifier.
std::string to_string(ChainSemantics semantics);

/// Returns true if `unit` is a supported time-unit metadata string.
inline bool is_valid_time_unit(std::string_view unit) noexcept
{
    return unit == "ns" || unit == "us" || unit == "ms" || unit == "s" || unit == "cycles" || unit == "ticks";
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
