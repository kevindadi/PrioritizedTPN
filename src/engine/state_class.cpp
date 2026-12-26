// ============================================================================
// Module: engine/state_class.cpp
// Role:   Job-probe occupancy predicates, fallback observation-cap calculation,
//         canonical clock-layout construction (including per-probe release /
//         laxity masks for heterogeneous cores and ISRs), and StateClass hashing.
// ============================================================================

#include "engine/state_class.h"

#include <algorithm>
#include <functional>
#include <sstream>
#include <stdexcept>

namespace ptpn::engine
{

namespace
{

void hash_combine(std::size_t &seed, std::size_t value) noexcept
{
    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

} // namespace

bool probe_in_flight(const JobClockProbe &probe, std::span<const int> marking)
{
    if (probe.entry_places.size() > 1)
    {
        bool all_entries = true;
        for (const PlaceId p : probe.entry_places)
        {
            if (!p.is_valid() || p.index() >= marking.size() || marking[p.index()] <= 0)
            {
                all_entries = false;
                break;
            }
        }
        if (all_entries)
        {
            return true;
        }
        for (const PlaceId p : probe.admitted_places)
        {
            if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
            {
                return true;
            }
        }
        return false;
    }
    if (probe.in_flight_places.empty())
    {
        if (probe.entry_place.is_valid() && probe.entry_place.index() < marking.size() &&
            marking[probe.entry_place.index()] > 0)
        {
            return true;
        }
        for (const PlaceId p : probe.entry_places)
        {
            if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
            {
                return true;
            }
        }
        return probe_admitted(probe, marking);
    }
    for (const PlaceId p : probe.in_flight_places)
    {
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            return true;
        }
    }
    return false;
}

bool probe_admitted(const JobClockProbe &probe, std::span<const int> marking)
{
    for (const PlaceId p : probe.admitted_places)
    {
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            return true;
        }
    }
    return false;
}

std::string FiringEdge::to_string() const
{
    std::ostringstream oss;
    oss << "T" << transition_id << "@[" << firing_min << ", "
        << (firing_max == INF_TIME ? "inf" : std::to_string(firing_max)) << "]";
    return oss.str();
}

int fallback_observation_cap(const petri::Net &net, std::span<const JobClockProbe> probes)
{
    long long total_wcet = 0;
    for (const JobClockProbe &probe : probes)
    {
        total_wcet += std::max(0, probe.wcet);
    }
    int max_bound = 0;
    for (const petri::Transition &tr : net.transitions())
    {
        const int latest = tr.time_interval.effective_latest();
        if (latest != kInfTime)
        {
            max_bound = std::max(max_bound, latest);
        }
        max_bound = std::max(max_bound, tr.time_interval.effective_earliest());
    }
    if (max_bound <= 0 && total_wcet <= 0)
    {
        return INF_TIME;
    }
    const long long cap = 2 * total_wcet + std::max(1, max_bound);
    if (cap >= static_cast<long long>(std::numeric_limits<int>::max()) - 1)
    {
        return INF_TIME;
    }
    return static_cast<int>(cap);
}

const char *clock_kind_label(ClockKind kind) noexcept
{
    switch (kind)
    {
    case ClockKind::Zero:
        return "0";
    case ClockKind::Release:
        return "r";
    case ClockKind::Laxity:
        return "l";
    case ClockKind::Execution:
        return "h";
    case ClockKind::Suspension:
        return "w";
    }
    return "?";
}

void build_clock_layout(StateClass &state, std::size_t num_transitions, std::span<const JobClockProbe> probes,
                        bool keep_suspension_clocks, bool include_release_clocks, bool include_laxity_clocks,
                        std::size_t release_focus, std::span<const std::size_t> observer_transitions,
                        std::uint8_t observer_phase, std::span<const char> release_probe_mask,
                        std::span<const char> laxity_probe_mask)
{
    const auto release_enabled_for = [&](std::size_t ordinal) -> bool {
        if (!include_release_clocks)
        {
            return false;
        }
        if (release_focus != NO_TASK && ordinal != release_focus)
        {
            return false;
        }
        if (!release_probe_mask.empty())
        {
            return ordinal < release_probe_mask.size() && release_probe_mask[ordinal] != 0;
        }
        return true;
    };
    const auto laxity_enabled_for = [&](std::size_t ordinal) -> bool {
        if (!include_laxity_clocks)
        {
            return false;
        }
        if (!laxity_probe_mask.empty())
        {
            return ordinal < laxity_probe_mask.size() && laxity_probe_mask[ordinal] != 0;
        }
        return true;
    };

    if (include_release_clocks && include_laxity_clocks)
    {
        // Legacy unmasked call or overlapping per-probe masks cannot assign both
        // a Release and a Laxity clock to the same task.
        bool conflict = release_probe_mask.empty() || laxity_probe_mask.empty();
        for (std::size_t ordinal = 0; !conflict && ordinal < probes.size(); ++ordinal)
        {
            if (release_enabled_for(ordinal) && laxity_enabled_for(ordinal))
            {
                conflict = true;
            }
        }
        if (conflict)
        {
            throw std::invalid_argument("a state class cannot track release and laxity clocks simultaneously");
        }
    }

    state.clock_vars.clear();
    state.clock_vars.push_back({ClockKind::Zero, NO_TRANSITION, NO_TASK});
    state.exec_clock_of_transition.assign(num_transitions, -1);
    state.susp_clock_of_transition.assign(num_transitions, -1);
    state.release_clock_of_task.clear();
    state.laxity_clock_of_task.clear();

    if (include_release_clocks)
    {
        state.release_clock_of_task.assign(probes.size(), -1);
        for (std::size_t ordinal = 0; ordinal < probes.size(); ++ordinal)
        {
            if (!release_enabled_for(ordinal) || !probe_in_flight(probes[ordinal], state.marking))
            {
                continue;
            }
            const int clock_idx = static_cast<int>(state.clock_vars.size());
            state.clock_vars.push_back({ClockKind::Release, NO_TRANSITION, ordinal});
            state.release_clock_of_task[ordinal] = clock_idx;
        }
    }

    if (include_laxity_clocks)
    {
        state.laxity_clock_of_task.assign(probes.size(), -1);
        for (std::size_t ordinal = 0; ordinal < probes.size(); ++ordinal)
        {
            if (!laxity_enabled_for(ordinal) || !probe_in_flight(probes[ordinal], state.marking))
            {
                continue;
            }
            const int clock_idx = static_cast<int>(state.clock_vars.size());
            state.clock_vars.push_back({ClockKind::Laxity, NO_TRANSITION, ordinal});
            state.laxity_clock_of_task[ordinal] = clock_idx;
        }
    }

    for (const std::size_t t : state.struct_enabled)
    {
        const int exec_idx = static_cast<int>(state.clock_vars.size());
        state.clock_vars.push_back({ClockKind::Execution, t, NO_TASK});
        state.exec_clock_of_transition[t] = exec_idx;

        const bool keep_obs_susp =
            observer_phase == 2 &&
            std::find(observer_transitions.begin(), observer_transitions.end(), t) != observer_transitions.end();
        if ((keep_suspension_clocks || keep_obs_susp) && contains(state.suspended, t))
        {
            const int susp_idx = static_cast<int>(state.clock_vars.size());
            state.clock_vars.push_back({ClockKind::Suspension, t, NO_TASK});
            state.susp_clock_of_transition[t] = susp_idx;
        }
    }
}

std::size_t MarkingHash::operator()(std::span<const int> marking) const noexcept
{
    std::size_t seed = 0;
    std::hash<int> int_hash;
    for (int value : marking)
    {
        hash_combine(seed, int_hash(value));
    }
    return seed;
}

std::size_t hash_state_class(const StateClass &state) noexcept
{
    std::size_t seed = 0;
    std::hash<int> int_hash;
    std::hash<std::size_t> size_hash;

    for (int value : state.marking)
    {
        hash_combine(seed, int_hash(value));
    }
    hash_combine(seed, state.priority_enabled.size());
    for (std::size_t t : state.priority_enabled)
    {
        hash_combine(seed, size_hash(t));
    }
    hash_combine(seed, state.suspended.size());
    for (std::size_t t : state.suspended)
    {
        hash_combine(seed, size_hash(t));
    }
    hash_combine(seed, state.recovery_pending.size());
    for (std::size_t t : state.recovery_pending)
    {
        hash_combine(seed, size_hash(t));
    }
    hash_combine(seed, state.interrupted_running.size());
    for (std::size_t t : state.interrupted_running)
    {
        hash_combine(seed, size_hash(t));
    }
    for (const ClockVar &var : state.clock_vars)
    {
        hash_combine(seed, size_hash(static_cast<std::size_t>(var.kind)));
        hash_combine(seed, size_hash(var.transition));
        hash_combine(seed, size_hash(var.task));
    }
    hash_combine(seed, state.release_clock_of_task.size());
    for (int index : state.release_clock_of_task)
    {
        hash_combine(seed, static_cast<std::size_t>(static_cast<long long>(index) + 1));
    }
    hash_combine(seed, state.laxity_clock_of_task.size());
    for (int index : state.laxity_clock_of_task)
    {
        hash_combine(seed, static_cast<std::size_t>(static_cast<long long>(index) + 1));
    }
    hash_combine(seed, static_cast<std::size_t>(state.observer_phase));
    for (std::size_t frozen : state.zone.frozen_clocks())
    {
        hash_combine(seed, size_hash(frozen));
    }
    for (int value : state.zone.raw_matrix())
    {
        hash_combine(seed, int_hash(value));
    }
    return seed;
}

} // namespace ptpn::engine
