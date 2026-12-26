// ============================================================================
// Module: passes/probes.cpp
// Role:   Constructs `engine::JobClockProbe` descriptors from `LoweringTrace`.
// Invariants:
//   - Every returned probe preserves `trace.tasks` ordering so probe ordinals
//     match `TaskTrace` indices.
//   - Entry and in-flight place sets apply the same defensive fallbacks as
//     `MetricsAnalyzer::build_topology` and `LockTopology::build` so hand-built
//     or partially populated `TaskTrace` objects remain sound.
//   - Each spinlock `LockSpanTrace` yields its own `SpinLockProbeSpan` entry
//     and is also appended to the legacy flat spin vectors for compatibility.
// ============================================================================

#include "passes/probes.h"

#include <algorithm>

namespace ptpn::passes
{

namespace
{

void append_unique_place(std::vector<PlaceId> &dst, PlaceId p)
{
    if (!p.is_valid())
    {
        return;
    }
    if (std::find(dst.begin(), dst.end(), p) == dst.end())
    {
        dst.push_back(p);
    }
}

} // namespace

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
        probe.is_isr = task.is_isr;
        probe.exit_place = task.exit_place;

        // Defensive entry_places / entry_place normalization matching LockTopology
        // and MetricsAnalyzer: prefer explicit `entry_places`, fall back to
        // `entry_place`, and finally to the first valid non-exit place in `all_places`.
        for (const PlaceId ep : task.entry_places)
        {
            append_unique_place(probe.entry_places, ep);
        }
        if (probe.entry_places.empty() && task.entry_place.is_valid())
        {
            probe.entry_places.push_back(task.entry_place);
        }
        if (task.entry_place.is_valid())
        {
            probe.entry_place = task.entry_place;
        }
        else if (!probe.entry_places.empty())
        {
            probe.entry_place = probe.entry_places.front();
        }
        else
        {
            for (const PlaceId p : task.all_places)
            {
                if (p.is_valid() && (!task.exit_place.is_valid() || p != task.exit_place))
                {
                    probe.entry_place = p;
                    probe.entry_places.push_back(p);
                    break;
                }
            }
            if (!probe.entry_place.is_valid())
            {
                for (const PlaceId p : task.all_places)
                {
                    if (p.is_valid())
                    {
                        probe.entry_place = p;
                        probe.entry_places.push_back(p);
                        break;
                    }
                }
            }
        }

        for (const PlaceId ap : task.admitted_places)
        {
            append_unique_place(probe.admitted_places, ap);
        }

        // Defensive in_flight_places normalization matching MetricsAnalyzer:
        // prefer explicit `in_flight_places`, fall back to `all_places \ {exit_place}`,
        // and finally to `entry_places U admitted_places`.
        for (const PlaceId p : task.in_flight_places)
        {
            append_unique_place(probe.in_flight_places, p);
        }
        if (probe.in_flight_places.empty())
        {
            for (const PlaceId p : task.all_places)
            {
                if (p.is_valid() && (!task.exit_place.is_valid() || p != task.exit_place))
                {
                    append_unique_place(probe.in_flight_places, p);
                }
            }
        }
        if (probe.in_flight_places.empty())
        {
            for (const PlaceId p : probe.entry_places)
            {
                append_unique_place(probe.in_flight_places, p);
            }
            for (const PlaceId p : probe.admitted_places)
            {
                append_unique_place(probe.in_flight_places, p);
            }
        }

        probe.probe_transitions = !task.all_transitions.empty() ? task.all_transitions : task.exec_transitions;
        probe.exec_transitions = task.exec_transitions;
        probe.completion_transitions = task.completion_transitions;

        for (const lower::LockSpanTrace &span : task.lock_spans)
        {
            if (!span.is_spin)
            {
                continue;
            }
            engine::SpinLockProbeSpan structured;
            for (const PlaceId rp : span.request_places)
            {
                if (rp.is_valid())
                {
                    structured.wait_places.push_back(rp);
                    probe.spin_wait_places.push_back(rp);
                }
            }
            for (const PlaceId hp : span.hold_places)
            {
                if (hp.is_valid())
                {
                    structured.hold_places.push_back(hp);
                    probe.spin_hold_places.push_back(hp);
                }
            }
            for (const TransitionId acq : span.acquire_transitions)
            {
                if (acq.is_valid())
                {
                    structured.acquire_transitions.push_back(acq);
                    probe.spin_acquire_transitions.push_back(acq);
                }
            }
            if (!structured.wait_places.empty() || !structured.hold_places.empty() ||
                !structured.acquire_transitions.empty())
            {
                probe.spin_spans.push_back(std::move(structured));
            }
        }
        probes.push_back(std::move(probe));
    }
    return probes;
}

} // namespace ptpn::passes
