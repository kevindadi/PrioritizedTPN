#include "passes/priority_projection.h"

#include <algorithm>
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

    const tdg::TaskSpec *focus = graph.find_task(target);
    if (focus == nullptr)
    {
        throw UnsupportedClassError("--priority-wcrt target is not a task: " + std::string(target),
                                    "task:" + std::string(target));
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
        const auto eff_time = task != nullptr ? graph.effective_time_for_core(*task, task->core)
                                              : std::vector<tdg::TimeSegment>{};
        if (task == nullptr || task->core < 0 || task->core >= graph.platform.num_cpus ||
            task->uses_explicit_segments() || eff_time.size() != 1 ||
            !graph.effective_used_locks(*task, task->core).empty() ||
            graph.effective_place_capacity(*task) != 1 || eff_time.front().min <= 0 ||
            eff_time.front().min > eff_time.front().max || eff_time.front().max >= kInfTime)
        {
            throw unsupported("requires real-core tasks with one finite, positive execution segment");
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
        if (binding.tokens > 1 || (binding.tokens == 1 && !started.insert(binding.task).second))
        {
            throw unsupported("requires at most one startup job per task");
        }
        if (binding.tokens == 1 && !hidden.contains(binding.task))
        {
            const tdg::TaskSpec *task = graph.find_task(binding.task);
            if (task != nullptr)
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
