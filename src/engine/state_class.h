// ============================================================================
// Module: engine/state_class.h
// Role:   Core symbolic state-class types (`ClockKind`, `ClockVar`,
//         `SpinLockProbeSpan`, `JobClockProbe`, `FiringEdge`, `StateClass`)
//         and deterministic clock-layout construction for the pure P-TPN
//         reachability engine.
// Invariants:
//   - `StateClass::clock_vars[0]` is always `ClockKind::Zero` (reference x_0 = 0).
//   - Lookup tables (`exec_clock_of_transition`, `susp_clock_of_transition`,
//     `release_clock_of_task`, `laxity_clock_of_task`) map indices into
//     `[1, clock_vars.size())` or `-1` when absent.
//   - `engine/` depends only on `JobClockProbe` (never on TDG or LoweringTrace).
// ============================================================================

#ifndef PTPN_ENGINE_STATE_CLASS_H
#define PTPN_ENGINE_STATE_CLASS_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "common/ids.h"
#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "model/ptpn/net.h"

namespace ptpn::engine
{

inline constexpr std::size_t NO_TRANSITION = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t NO_TASK = std::numeric_limits<std::size_t>::max();

using TransitionSet = std::vector<std::size_t>;

[[nodiscard]] inline bool contains(const TransitionSet &set, std::size_t value) noexcept
{
    return std::binary_search(set.begin(), set.end(), value);
}

/// Symbolic clock dimension roles tracked inside a StateClass DBM.
enum class ClockKind
{
    Zero,       // Reference clock x_0 == 0
    Release,    // Elapsed time since job arrival/release
    Laxity,     // Remaining laxity clock for LLF scheduling
    Execution,  // Accumulated execution time h_t (frozen when suspended)
    Suspension, // Accumulated suspension/preemption time
};

/// Symbolic clock identifier mapping a DBM index back to a transition or task.
struct ClockVar
{
    ClockKind kind = ClockKind::Zero;
    std::size_t transition = NO_TRANSITION;
    std::size_t task = NO_TASK;

    bool operator==(const ClockVar &other) const noexcept = default;

    bool operator<(const ClockVar &other) const noexcept
    {
        if (kind != other.kind)
        {
            return kind < other.kind;
        }
        if (transition != other.transition)
        {
            return transition < other.transition;
        }
        return task < other.task;
    }
};

/// Per-spinlock structural probe descriptor pairing one spinlock span's wait
/// places, hold places, and acquire transitions. Keeping spans structured lets
/// multi-spinlock tasks correlate each lock's busy-wait place with its own
/// acquire transition without cross-lock interference.
struct SpinLockProbeSpan
{
    std::vector<PlaceId> wait_places;
    std::vector<PlaceId> hold_places;
    std::vector<TransitionId> acquire_transitions;
};

/// Pure engine-level probe descriptor for optional per-job clocks (release /
/// laxity / completion observation), FIFO admission tie preference, and
/// multicore spinlock slot accounting. Constructed from `LoweringTrace` in
/// `passes/probes.cpp` so `engine/` remains independent of TDG & lowering.
struct JobClockProbe
{
    std::string name;
    int core = kControlCore;
    int deadline = 0;
    int period = 0;
    int wcet = 0;
    bool is_isr = false;
    PlaceId entry_place = kInvalidPlace;
    std::vector<PlaceId> entry_places;
    PlaceId exit_place = kInvalidPlace;
    std::vector<PlaceId> in_flight_places;
    std::vector<PlaceId> admitted_places;
    std::vector<TransitionId> probe_transitions;
    std::vector<TransitionId> exec_transitions;
    std::vector<TransitionId> completion_transitions;
    /// Structured per-spinlock spans (preferred by `priority_branches`).
    std::vector<SpinLockProbeSpan> spin_spans;
    /// Legacy flat spinlock vectors retained for backwards compatibility.
    std::vector<PlaceId> spin_wait_places;
    std::vector<PlaceId> spin_hold_places;
    std::vector<TransitionId> spin_acquire_transitions;
};

[[nodiscard]] bool probe_in_flight(const JobClockProbe &probe, std::span<const int> marking);
[[nodiscard]] bool probe_admitted(const JobClockProbe &probe, std::span<const int> marking);

/// Annotated edge in the symbolic State-Class Graph (SCG).
struct FiringEdge
{
    int transition_id = -1;
    int firing_min = 0;
    int firing_max = 0;
    int dwell_min = 0;
    int dwell_max = 0;
    int observed_response = -1;

    FiringEdge() = default;

    FiringEdge(int id, int window_min, int window_max)
        : transition_id(id), firing_min(window_min), firing_max(window_max)
    {
    }

    FiringEdge(int id, int window_min, int window_max, int stay_min, int stay_max)
        : transition_id(id), firing_min(window_min), firing_max(window_max), dwell_min(stay_min), dwell_max(stay_max)
    {
    }

    bool operator==(const FiringEdge &other) const noexcept = default;

    [[nodiscard]] std::string to_string() const;
};

/// Symbolic state class `(M, Z)` pairing a discrete Petri net marking with a
/// DBM clock zone, bipolar transition sets (`priority_enabled` vs `suspended`),
/// and clock-index lookup tables.
struct StateClass
{
    std::vector<int> marking;
    DBM zone;

    std::vector<ClockVar> clock_vars;
    std::vector<int> exec_clock_of_transition;
    std::vector<int> susp_clock_of_transition;
    std::vector<int> release_clock_of_task;
    std::vector<int> laxity_clock_of_task;

    TransitionSet struct_enabled;
    TransitionSet priority_enabled;
    TransitionSet suspended;
    TransitionSet recovery_pending;
    TransitionSet interrupted_running;
    std::uint8_t observer_phase = 0;

    double elapsed_time = 0.0;
    std::size_t id = 0;

    [[nodiscard]] int exec_index(std::size_t transition) const noexcept
    {
        return transition < exec_clock_of_transition.size() ? exec_clock_of_transition[transition] : -1;
    }

    [[nodiscard]] int susp_index(std::size_t transition) const noexcept
    {
        return transition < susp_clock_of_transition.size() ? susp_clock_of_transition[transition] : -1;
    }

    [[nodiscard]] bool has_exec_clock(std::size_t transition) const noexcept
    {
        return exec_index(transition) > 0;
    }

    [[nodiscard]] bool has_susp_clock(std::size_t transition) const noexcept
    {
        return susp_index(transition) > 0;
    }

    [[nodiscard]] int release_index(std::size_t task) const noexcept
    {
        return task < release_clock_of_task.size() ? release_clock_of_task[task] : -1;
    }

    [[nodiscard]] bool has_release_clock(std::size_t task) const noexcept
    {
        return release_index(task) > 0;
    }

    [[nodiscard]] int laxity_index(std::size_t task) const noexcept
    {
        return task < laxity_clock_of_task.size() ? laxity_clock_of_task[task] : -1;
    }

    [[nodiscard]] bool has_laxity_clock(std::size_t task) const noexcept
    {
        return laxity_index(task) > 0;
    }
};

[[nodiscard]] inline bool uses_job_clock_kind(ClockKind kind) noexcept
{
    return kind == ClockKind::Release || kind == ClockKind::Laxity;
}

[[nodiscard]] inline int job_clock_index(const StateClass &state, ClockKind kind, std::size_t task) noexcept
{
    switch (kind)
    {
    case ClockKind::Release:
        return state.release_index(task);
    case ClockKind::Laxity:
        return state.laxity_index(task);
    default:
        return -1;
    }
}

[[nodiscard]] inline int task_observation_cap(int deadline, int period) noexcept
{
    const int bound = deadline > 0 ? deadline : period;
    if (bound <= 0 || bound >= std::numeric_limits<int>::max() - 1)
    {
        return INF_TIME;
    }
    return bound + 1;
}

[[nodiscard]] int fallback_observation_cap(const petri::Net &net, std::span<const JobClockProbe> probes = {});

[[nodiscard]] const char *clock_kind_label(ClockKind kind) noexcept;

/// Populates `state.clock_vars` and all clock-index lookup tables in canonical
/// order (`Zero`, optional per-task `Release`/`Laxity`, then per-transition
/// `Execution` and optional `Suspension` clocks in `struct_enabled` order).
///
/// When `release_probe_mask` (or `laxity_probe_mask`) is non-empty, only probes
/// with a non-zero mask byte receive a `Release` (or `Laxity`) clock, preventing
/// fixed-priority cores and ISRs from acquiring unbounded job clocks in
/// heterogeneous or interrupt-enabled systems while keeping the lookup tables
/// sized to `probes.size()`.
void build_clock_layout(StateClass &state, std::size_t num_transitions, std::span<const JobClockProbe> probes = {},
                        bool keep_suspension_clocks = false, bool include_release_clocks = false,
                        bool include_laxity_clocks = false, std::size_t release_focus = NO_TASK,
                        std::span<const std::size_t> observer_transitions = {}, std::uint8_t observer_phase = 0,
                        std::span<const char> release_probe_mask = {}, std::span<const char> laxity_probe_mask = {});

struct MarkingHash
{
    std::size_t operator()(std::span<const int> marking) const noexcept;
};

[[nodiscard]] std::size_t hash_state_class(const StateClass &state) noexcept;

} // namespace ptpn::engine

#endif // PTPN_ENGINE_STATE_CLASS_H
