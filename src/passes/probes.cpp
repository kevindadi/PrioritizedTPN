#include "passes/probes.h"

namespace ptpn::passes
{

std::vector<engine::JobClockProbe> build_job_probes(const petri::Net & /*net*/, const lower::LoweringTrace &trace)
{
    std::vector<engine::JobClockProbe> probes;
    probes.reserve(trace.tasks.size());
    for (const lower::TaskTrace &task : trace.tasks)
    {
        engine::JobClockProbe probe;
        probe.name = task.name;
        probe.core = task.core;
        probe.deadline = task.deadline;
        probe.period = task.period;
        probe.wcet = task.wcet;
        probe.entry_place = task.entry_place;
        probe.entry_places = task.entry_places;
        probe.exit_place = task.exit_place;
        probe.in_flight_places = task.in_flight_places;
        probe.admitted_places = task.admitted_places;
        probe.probe_transitions = task.all_transitions;
        probe.exec_transitions = task.exec_transitions;
        probe.completion_transitions = task.completion_transitions;
        for (const lower::LockSpanTrace &span : task.lock_spans)
        {
            if (!span.is_spin)
            {
                continue;
            }
            probe.spin_wait_places.insert(probe.spin_wait_places.end(), span.request_places.begin(),
                                          span.request_places.end());
            probe.spin_hold_places.insert(probe.spin_hold_places.end(), span.hold_places.begin(),
                                          span.hold_places.end());
            probe.spin_acquire_transitions.insert(probe.spin_acquire_transitions.end(),
                                                  span.acquire_transitions.begin(), span.acquire_transitions.end());
        }
        probes.push_back(std::move(probe));
    }
    return probes;
}

} // namespace ptpn::passes
