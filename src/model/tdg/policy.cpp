// ============================================================================
// Module: model/tdg/policy.cpp
// Role:   String parsing and formatting for TDG scheduling policies, overrun
//         policies, tie-breaking modes, and end-to-end chain semantics.
// ============================================================================

#include "model/tdg/policy.h"

namespace ptpn::tdg
{

SchedulePolicy parse_schedule_policy(std::string_view policy)
{
    if (policy == "fixed")
    {
        return SchedulePolicy::Fixed;
    }
    if (policy == "fixed_prior_with_restart")
    {
        return SchedulePolicy::FixedRestart;
    }
    if (policy == "fixed_prior_with_resume")
    {
        return SchedulePolicy::FixedResume;
    }
    if (policy == "rm")
    {
        return SchedulePolicy::Rm;
    }
    if (policy == "dm")
    {
        return SchedulePolicy::Dm;
    }
    if (policy == "edf")
    {
        return SchedulePolicy::Edf;
    }
    if (policy == "llf")
    {
        return SchedulePolicy::Llf;
    }
    if (policy == "fifo")
    {
        return SchedulePolicy::Fifo;
    }
    if (policy == "pip")
    {
        return SchedulePolicy::Pip;
    }
    if (policy == "pcp")
    {
        return SchedulePolicy::Pcp;
    }
    if (policy == "srp")
    {
        return SchedulePolicy::Srp;
    }
    return SchedulePolicy::Unknown;
}

std::string to_string(SchedulePolicy policy)
{
    switch (policy)
    {
    case SchedulePolicy::Fixed:
        return "fixed";
    case SchedulePolicy::FixedRestart:
        return "fixed_prior_with_restart";
    case SchedulePolicy::FixedResume:
        return "fixed_prior_with_resume";
    case SchedulePolicy::Rm:
        return "rm";
    case SchedulePolicy::Dm:
        return "dm";
    case SchedulePolicy::Edf:
        return "edf";
    case SchedulePolicy::Llf:
        return "llf";
    case SchedulePolicy::Fifo:
        return "fifo";
    case SchedulePolicy::Pip:
        return "pip";
    case SchedulePolicy::Pcp:
        return "pcp";
    case SchedulePolicy::Srp:
        return "srp";
    case SchedulePolicy::Unknown:
    default:
        return "unknown";
    }
}

OverrunPolicy parse_overrun_policy(std::string_view policy)
{
    if (policy == "drop" || policy == "skip")
    {
        return OverrunPolicy::Drop;
    }
    if (policy == "queue")
    {
        return OverrunPolicy::Queue;
    }
    if (policy == "abort" || policy == "kill")
    {
        return OverrunPolicy::Abort;
    }
    return OverrunPolicy::Unknown;
}

std::string to_string(OverrunPolicy policy)
{
    switch (policy)
    {
    case OverrunPolicy::Drop:
        return "drop";
    case OverrunPolicy::Queue:
        return "queue";
    case OverrunPolicy::Abort:
        return "abort";
    case OverrunPolicy::Unknown:
    default:
        return "unknown";
    }
}

TdgTieMode parse_tdg_tie_mode(std::string_view mode)
{
    if (mode == "fifo")
    {
        return TdgTieMode::Fifo;
    }
    if (mode == "arbitrary")
    {
        return TdgTieMode::Arbitrary;
    }
    return TdgTieMode::Unknown;
}

std::string to_string(TdgTieMode mode)
{
    switch (mode)
    {
    case TdgTieMode::Fifo:
        return "fifo";
    case TdgTieMode::Arbitrary:
        return "arbitrary";
    case TdgTieMode::Unknown:
    default:
        return "unknown";
    }
}

ChainSemantics parse_chain_semantics(std::string_view semantics)
{
    if (semantics == "precedence" || semantics == "event")
    {
        return ChainSemantics::Precedence;
    }
    if (semantics == "data_age" || semantics == "age" || semantics == "mda")
    {
        return ChainSemantics::DataAge;
    }
    if (semantics == "reaction_time" || semantics == "reaction" || semantics == "mrt")
    {
        return ChainSemantics::ReactionTime;
    }
    return ChainSemantics::Unknown;
}

std::string to_string(ChainSemantics semantics)
{
    switch (semantics)
    {
    case ChainSemantics::Precedence:
        return "precedence";
    case ChainSemantics::DataAge:
        return "data_age";
    case ChainSemantics::ReactionTime:
        return "reaction_time";
    case ChainSemantics::Unknown:
    default:
        return "unknown";
    }
}

} // namespace ptpn::tdg
