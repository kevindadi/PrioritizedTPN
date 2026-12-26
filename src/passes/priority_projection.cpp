// Priority-prefix projection pass (`--priority-wcrt`) implementation.
//
// Soundness theorem:
//   On a fixed-priority resume (`Fixed` / `FixedResume`) single-slot core with FIFO
//   equal-priority tie-breaking, unit task capacity, no ISRs, no shared locks, no
//   inter-task control/channel edges, and no `Abort` overrun semantics, tasks on
//   other cores and strictly lower-priority tasks on the target core can neither
//   block nor delay the startup job of `target`. Dropping those hidden tasks yields
//   an exact priority-prefix TDG whose startup WCRT of `target` equals that of the
//   full system.
//
//   Because hidden tasks and hidden `core_policies` are erased from the projected
//   TDG before lowering, every platform, core-policy, task-segment, overrun-policy,
//   start-binding, and periodic-binding invariant MUST be validated across ALL tasks
//   and cores (both visible and hidden) before projection.

#include "passes/priority_projection.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>

#include "common/ids.h"
#include "common/result.h"

namespace ptpn::passes
{

tdg::Graph project_priority_wcrt(const tdg::Graph &graph, std::string_view target)
{
    const auto unsupported = [](const std::string &reason) {
        return UnsupportedClassError("--priority-wcrt " + reason, "option:priority-wcrt");
    };

    if (graph.platform.num_cpus < 1 || graph.platform.cores_per_cpu < 1)
    {
        throw unsupported("requires positive num_cpus and cores_per_cpu");
    }
    if (graph.platform.preemption_cost < 0)
    {
        throw unsupported("requires non-negative platform preemption_cost");
    }
    if (graph.platform.tie_mode.has_value() && *graph.platform.tie_mode != tdg::TdgTieMode::Fifo)
    {
        throw unsupported("requires FIFO equal-priority tie-breaking (arbitrary ties violate equal-priority / CRPD "
                          "preemption soundness)");
    }

    // Validate ALL platform core specs and core_policies (including hidden cores)
    // before stripping hidden cores/policies from the projected TDG.
    for (const auto &[core_id, pol] : graph.core_policies)
    {
        if (core_id < 0 || core_id >= graph.platform.num_cpus)
        {
            throw unsupported("contains out-of-range core_policies entry for core " + std::to_string(core_id));
        }
        if (pol == tdg::SchedulePolicy::Unknown)
        {
            throw unsupported("contains unknown scheduling policy in core_policies for core " +
                              std::to_string(core_id));
        }
    }
    for (const auto &[core_id, raw] : graph.raw_core_policies)
    {
        if (core_id < 0 || core_id >= graph.platform.num_cpus)
        {
            throw unsupported("contains out-of-range raw core_policies entry for core " + std::to_string(core_id));
        }
        if (!raw.empty())
        {
            const auto it = graph.core_policies.find(core_id);
            if (it == graph.core_policies.end() || it->second == tdg::SchedulePolicy::Unknown)
            {
                throw unsupported("contains unrecognized scheduling policy '" + raw + "' for core " +
                                  std::to_string(core_id));
            }
        }
    }
    for (const tdg::CoreSpec &cs : graph.platform.cores)
    {
        if (cs.id < 0 || cs.id >= graph.platform.num_cpus)
        {
            throw unsupported("contains out-of-range CoreSpec id " + std::to_string(cs.id));
        }
        if ((cs.policy.has_value() && *cs.policy == tdg::SchedulePolicy::Unknown) ||
            (!cs.raw_policy.empty() && !cs.policy.has_value()))
        {
            throw unsupported("contains unknown scheduling policy on CoreSpec " + std::to_string(cs.id));
        }
        if (cs.capacity.has_value() && *cs.capacity < 1)
        {
            throw unsupported("contains invalid non-positive capacity on CoreSpec " + std::to_string(cs.id));
        }
        if (!std::isfinite(cs.speed) || cs.speed <= 0.0)
        {
            throw unsupported("contains invalid non-positive speed on CoreSpec " + std::to_string(cs.id));
        }
        if (cs.preemption_cost.has_value() && *cs.preemption_cost < 0)
        {
            throw unsupported("contains negative preemption_cost on CoreSpec " + std::to_string(cs.id));
        }
    }
    for (int core = 0; core < graph.platform.num_cpus; ++core)
    {
        if (graph.policy_for_core(core) == tdg::SchedulePolicy::Unknown)
        {
            throw unsupported("has unknown effective scheduling policy on core " + std::to_string(core));
        }
    }

    const tdg::TaskSpec *focus = graph.find_task(target);
    if (focus == nullptr)
    {
        throw UnsupportedClassError("--priority-wcrt target is not a task: " + std::string(target),
                                    "task:" + std::string(target));
    }
    if (focus->core < 0 || focus->core >= graph.platform.num_cpus)
    {
        throw unsupported("target task '" + focus->id + "' is bound to out-of-range core " +
                          std::to_string(focus->core));
    }

    const tdg::SchedulePolicy focus_policy = graph.policy_for_core(focus->core);
    if ((focus_policy != tdg::SchedulePolicy::Fixed && focus_policy != tdg::SchedulePolicy::FixedResume) ||
        graph.core_capacity_of(focus->core) != 1 || graph.platform.task_place_capacity != 1)
    {
        throw unsupported("requires fixed-priority resume on the target core, one slot per core, and unit task capacity");
    }
    if (graph.has_interrupts())
    {
        throw unsupported("does not support hardware interrupts (ISRs)");
    }
    if (!graph.collect_all_locks().empty() ||
        std::any_of(graph.edges.begin(), graph.edges.end(), [](const tdg::EdgeSpec &edge) {
            return !edge.is_self_loop() && !edge.is_non_blocking_dataflow();
        }))
    {
        throw unsupported("requires independent tasks without locks or dependency/channel edges");
    }
    const auto focus_time = graph.effective_time_for_core(*focus, focus->core);
    if (focus->uses_explicit_segments() || focus_time.size() != 1 || graph.effective_place_capacity(*focus) != 1)
    {
        throw unsupported("requires real-core tasks with one finite, positive execution segment and unit capacity");
    }
    const int focus_priority = focus_time.front().priority.value_or(focus->priority);

    std::set<std::string> hidden;
    for (const tdg::Node &node : graph.nodes())
    {
        const tdg::TaskSpec *task = tdg::as_task(node);
        const auto eff_time = task != nullptr && task->core >= 0 && task->core < graph.platform.num_cpus
                                  ? graph.effective_time_for_core(*task, task->core)
                                  : std::vector<tdg::TimeSegment>{};
        if (task == nullptr || task->core < 0 || task->core >= graph.platform.num_cpus ||
            task->uses_explicit_segments() || eff_time.size() != 1 ||
            !graph.effective_used_locks(*task, task->core).empty() ||
            graph.effective_place_capacity(*task) != 1 || eff_time.front().min <= 0 ||
            eff_time.front().min > eff_time.front().max || eff_time.front().max >= kInfTime)
        {
            throw unsupported("requires real-core tasks with one finite, positive execution segment");
        }
        const tdg::OverrunPolicy overrun = graph.effective_overrun_policy(*task);
        if (overrun == tdg::OverrunPolicy::Abort || overrun == tdg::OverrunPolicy::Unknown)
        {
            throw unsupported("does not support abort or unknown overrun_policy on task '" + task->id + "'");
        }
        if (task->preemption_cost.has_value() && *task->preemption_cost < 0)
        {
            throw unsupported("requires non-negative preemption_cost on task '" + task->id + "'");
        }
        const int task_priority = eff_time.front().priority.value_or(task->priority);
        if (task->core != focus->core || task_priority < focus_priority)
        {
            hidden.insert(task->id);
        }
    }

    std::set<std::string> started;
    long long visible_budget = 0;
    for (const tdg::StartBinding &binding : graph.start_bindings)
    {
        const tdg::TaskSpec *task = graph.find_task(binding.task);
        if (task == nullptr)
        {
            throw unsupported("references unknown task '" + binding.task + "' in start_bindings");
        }
        if (binding.tokens < 0 || binding.tokens > 1 || (binding.tokens == 1 && !started.insert(binding.task).second))
        {
            throw unsupported("requires 0 or 1 startup jobs per task");
        }
        if (binding.tokens == 1 && !hidden.contains(binding.task))
        {
            const auto eff_time = graph.effective_time_for_core(*task, task->core);
            if (!eff_time.empty())
            {
                visible_budget += eff_time.front().max;
            }
            if (visible_budget >= kInfTime)
            {
                throw unsupported("startup execution budget exceeds the clock bound representation");
            }
        }
    }
    if (!started.contains(std::string(target)))
    {
        throw unsupported("requires one startup job for the target task");
    }

    std::set<std::string> periodic;
    for (const tdg::PeriodicBinding &binding : graph.periodic_bindings)
    {
        if (!hidden.contains(binding.task) || binding.period <= 0 || binding.period >= kInfTime ||
            !periodic.insert(binding.task).second)
        {
            throw unsupported("allows periodic releases only for hidden tasks with private positive timers");
        }
    }

    // All hidden cores and hidden tasks have been validated above and are completely
    // independent of the target core; clear per-core policy overrides so the projected
    // graph lowers uniformly under `focus_policy`.
    tdg::Graph projected = graph;
    projected.policy = focus_policy;
    projected.core_policies.clear();
    projected.raw_core_policies.clear();
    for (tdg::CoreSpec &cs : projected.platform.cores)
    {
        cs.policy.reset();
        cs.raw_policy.clear();
    }
    projected.chains.clear();
    std::erase_if(projected.nodes_mut(), [&](const tdg::Node &n) { return hidden.contains(tdg::node_id(n)); });
    projected.rebuild_index();
    std::erase_if(projected.start_bindings, [&](const tdg::StartBinding &b) { return hidden.contains(b.task); });
    std::erase_if(projected.end_tasks, [&](const std::string &id) { return hidden.contains(id); });
    std::erase_if(projected.edges,
                  [&](const tdg::EdgeSpec &e) { return hidden.contains(e.source) || hidden.contains(e.target); });
    projected.periodic_bindings.clear();
    return projected;
}

} // namespace ptpn::passes
