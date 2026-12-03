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

} // namespace ptpn::tdg
