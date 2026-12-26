// ============================================================================
// Module: lower/trace.h
// Role:   Semantic provenance structures mapping a lowered `petri::Net` back
//         to source TDG tasks, ISRs, lock spans, chains, dataflow edges, and
//         bounded FIFO channels.
// Invariants:
//   - `LoweringTrace::tasks` is sorted deterministically by `TaskTrace::name`
//     and indexed by `task_by_name`.
//   - Task serialization semaphores (`<id>_idle` on multi-segment tasks) are
//     NOT included in `all_places`, `in_flight_places`, or `admitted_places`.
//   - `irq_mask_hold_places` and `irq_masked_transitions` are deduplicated and
//     cover both wait/request and hold phases of `disable_irq` spinlocks.
// ============================================================================

#ifndef PTPN_LOWER_TRACE_H
#define PTPN_LOWER_TRACE_H

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/ids.h"
#include "model/ptpn/net.h"
#include "model/tdg/policy.h"

namespace ptpn::lower
{

// Semantic lock span for one lock acquired by a task.
// All downstream consumers (PIP/PCP/SRP, lock metrics, cone projection) inspect
// these semantic sets instead of assuming fixed chain positional offsets.
struct LockSpanTrace
{
    std::string lock_name;
    bool is_spin = false;
    bool is_semaphore = false;
    PlaceId lock_place = kInvalidPlace;
    std::vector<PlaceId> request_places;
    std::vector<TransitionId> acquire_transitions;
    std::vector<PlaceId> hold_places;
    std::vector<TransitionId> release_transitions;
};

/// Semantic provenance of one lowered TDG task inside a petri::Net.
struct TaskTrace
{
    std::string name;
    int core = kControlCore;
    int priority = 0;
    int wcet = 0;
    int bcet = 0;
    int suspend_min = 0;
    int period = 0;
    int deadline = 0;
    int preemption_cost = 0;
    std::optional<int> max_response_jitter;
    std::optional<double> max_suspension;
    bool is_isr = false;
    int irq_priority = 0;
    bool maskable = true;
    bool nested = false;
    std::vector<std::string> locks;

    /// Primary entry place (first element of `entry_places`).
    PlaceId entry_place = kInvalidPlace;
    /// Conjunctive entry places (1 for OR-join/single input; N for AND-join).
    std::vector<PlaceId> entry_places;
    /// Explicit sink place if present (`kInvalidPlace` under minimal lowering).
    PlaceId exit_place = kInvalidPlace;
    /// Periodic/sporadic release generator transition (`<task>_fire`), if any.
    std::optional<TransitionId> periodic_transition;
    /// Self-looping release state place (`<task>_period`), if any.
    std::optional<PlaceId> period_place;
    /// All release-path places (`_period`, `_jitter_p`, `_offset_p`).
    std::vector<PlaceId> release_places;
    /// All release-path transitions (`_fire`, `_jitter`, `_offset_fire`).
    std::vector<TransitionId> release_transitions;

    // All task-owned job places (excluding shared CPU/lock resources, period_place,
    // and the task-level `<id>_idle` serialization semaphore).
    std::vector<PlaceId> all_places;
    // Places where a token indicates an in-flight job (all_places \ {exit_place}).
    std::vector<PlaceId> in_flight_places;
    // Places past entry_place (job already dispatched/admitted into internal service).
    std::vector<PlaceId> admitted_places;

    // All task-owned transitions (excluding periodic release, edge bridge, and sink).
    std::vector<TransitionId> all_transitions;
    // Timed execution segments (for utilization, busy-time, LLF rate, interference).
    std::vector<TransitionId> exec_transitions;
    // Off-CPU self-suspension / I/O wait transitions (core == kControlCore).
    std::vector<TransitionId> suspend_transitions;
    // Transitions whose firing moves a job into exit_place or completes the job.
    std::vector<TransitionId> completion_transitions;
    // Deduplicated transitions during which maskable interrupts are disabled on this core
    // (including `disable_irq` compute segments and `disable_irq` spinlock acquire/release/CS transitions).
    std::vector<TransitionId> irq_masked_transitions;
    // Deduplicated places where holding a token implies maskable interrupts are disabled
    // (including both spin-wait request places and hold places of `spin_lock_irqsave` locks).
    std::vector<PlaceId> irq_mask_hold_places;

    std::vector<LockSpanTrace> lock_spans;
};

/// Lowered representation of an end-to-end task chain from the source TDG.
struct ChainTrace
{
    std::string id;
    std::vector<std::string> tasks;
    int deadline = 0;
    bool has_deadline = false;
    tdg::ChainSemantics semantics = tdg::ChainSemantics::Precedence;
};

/// Non-blocking shared-register / blackboard dataflow edge metadata.
struct DataEdgeTrace
{
    std::string source;
    std::string target;
    int delay_min = 0;
    int delay_max = 0;
    std::optional<int> payload_bytes;
    PlaceId tx_place = kInvalidPlace;
    std::optional<TransitionId> commit_transition;
};

/// Bounded FIFO dataflow channel edge metadata.
/// When `delay_max > 0`, messages traverse `tx_place -> <tag>_delay -> buffer_place`;
/// combined channel occupancy is `M(tx_place) + M(buffer_place)` against `buffer_size`.
struct ChannelTrace
{
    std::string source;
    std::string target;
    PlaceId buffer_place = kInvalidPlace;
    PlaceId tx_place = kInvalidPlace;
    int buffer_size = 1;
    int initial_tokens = 0;
    int delay_min = 0;
    int delay_max = 0;
    bool drop_on_full = false;
    std::optional<int> payload_bytes;
};

/// Per-core heterogeneous platform descriptor preserved in the trace.
struct CoreTraceInfo
{
    int core = 0;
    std::string type;
    double speed = 1.0;
    int capacity = 1;
    int preemption_cost = 0;
    tdg::SchedulePolicy policy = tdg::SchedulePolicy::Fixed;
};

// Complete semantic source-mapping produced by TDG -> PTPN lowering.
// `tasks` is sorted deterministically by `TaskTrace::name`.
struct LoweringTrace
{
    tdg::SchedulePolicy policy = tdg::SchedulePolicy::Fixed;
    std::unordered_map<int, tdg::SchedulePolicy> core_policies;
    std::string time_unit;
    int default_preemption_cost = 0;
    std::vector<CoreTraceInfo> cores;
    std::vector<TaskTrace> tasks;
    std::unordered_map<std::string, TaskId> task_by_name;
    std::vector<PlaceId> cpu_places;
    std::unordered_map<std::string, PlaceId> lock_places;
    std::unordered_map<std::string, std::pair<NetNodeRef, NetNodeRef>> node_spans;
    std::vector<ChainTrace> chains;
    std::vector<DataEdgeTrace> data_edges;
    std::vector<ChannelTrace> channels;

    [[nodiscard]] bool has_interrupts() const noexcept
    {
        for (const TaskTrace &t : tasks)
        {
            if (t.is_isr)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const CoreTraceInfo *core_info(int core) const noexcept
    {
        for (const CoreTraceInfo &ci : cores)
        {
            if (ci.core == core)
            {
                return &ci;
            }
        }
        return nullptr;
    }

    [[nodiscard]] tdg::SchedulePolicy policy_for_core(int core) const noexcept
    {
        const auto it = core_policies.find(core);
        return it == core_policies.end() ? policy : it->second;
    }

    [[nodiscard]] const TaskTrace *find_task(std::string_view name) const noexcept
    {
        const auto it = task_by_name.find(std::string(name));
        if (it == task_by_name.end() || it->second.index() >= tasks.size())
        {
            return nullptr;
        }
        return &tasks[it->second.index()];
    }

    void rebuild_index()
    {
        task_by_name.clear();
        task_by_name.reserve(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i)
        {
            task_by_name.emplace(tasks[i].name, TaskId{i});
        }
    }
};

struct LoweredSystem
{
    petri::Net net;
    LoweringTrace trace;
};

} // namespace ptpn::lower

#endif // PTPN_LOWER_TRACE_H
