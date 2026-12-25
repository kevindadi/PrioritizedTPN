#include "lower/policy_priorities.h"

#include <algorithm>
#include <map>
#include <vector>

namespace ptpn::lower
{

namespace
{

bool computes_priorities(tdg::SchedulePolicy policy) noexcept
{
    return policy == tdg::SchedulePolicy::Rm || policy == tdg::SchedulePolicy::Dm;
}

int priority_key(tdg::SchedulePolicy policy, const tdg::TaskSpec &task, int period) noexcept
{
    if (policy == tdg::SchedulePolicy::Rm)
    {
        return period;
    }
    return task.deadline > 0 ? task.deadline : period;
}

} // namespace

// Derives positive RM/DM rank priorities so larger integer values always represent
// higher priority, matching the P-TPN engine's priority convention.
std::unordered_map<std::string, int> compute_effective_priorities(const tdg::Graph &graph)
{
    const auto task_list = graph.tasks();
    std::unordered_map<std::string, int> priorities;
    priorities.reserve(task_list.size());

    bool any_dynamic_static = computes_priorities(graph.policy);
    for (const auto &[core, pol] : graph.core_policies)
    {
        (void)core;
        if (computes_priorities(pol))
        {
            any_dynamic_static = true;
        }
    }
    for (const tdg::CoreSpec &cs : graph.platform.cores)
    {
        if (cs.policy.has_value() && computes_priorities(*cs.policy))
        {
            any_dynamic_static = true;
        }
    }
    if (!any_dynamic_static)
    {
        for (const tdg::TaskSpec *task : task_list)
        {
            priorities.emplace(task->id, task->is_isr ? graph.effective_irq_priority(*task) : task->priority);
        }
        return priorities;
    }

    // Group non-ISR tasks that use RM/DM by their effective core policy so heterogeneous
    // per-core policies compute RM/DM ranks cleanly alongside fixed/EDF cores and ISRs.
    std::map<std::string, int> rm_dm_keys;
    std::vector<int> distinct_keys;
    for (const tdg::TaskSpec *task : task_list)
    {
        if (task->is_isr)
        {
            priorities.emplace(task->id, graph.effective_irq_priority(*task));
            continue;
        }
        const tdg::SchedulePolicy eff = graph.policy_for_core(task->core);
        if (!computes_priorities(eff))
        {
            priorities.emplace(task->id, task->priority);
            continue;
        }
        const int key = priority_key(eff, *task, graph.period_of(task->id));
        rm_dm_keys.emplace(task->id, key);
        if (key > 0)
        {
            distinct_keys.push_back(key);
        }
    }

    std::sort(distinct_keys.begin(), distinct_keys.end());
    distinct_keys.erase(std::unique(distinct_keys.begin(), distinct_keys.end()), distinct_keys.end());

    std::map<int, int> rank_of_key;
    for (std::size_t i = 0; i < distinct_keys.size(); ++i)
    {
        rank_of_key.emplace(distinct_keys[i], static_cast<int>(distinct_keys.size() - i));
    }

    for (const auto &[name, key] : rm_dm_keys)
    {
        priorities.emplace(name, key > 0 ? rank_of_key.at(key) : 0);
    }
    return priorities;
}

tdg::Graph resolve_policy_priorities(const tdg::Graph &graph)
{
    bool any_rm_dm = computes_priorities(graph.policy);
    for (const auto &[core, pol] : graph.core_policies)
    {
        (void)core;
        if (computes_priorities(pol))
        {
            any_rm_dm = true;
        }
    }
    for (const tdg::CoreSpec &cs : graph.platform.cores)
    {
        if (cs.policy.has_value() && computes_priorities(*cs.policy))
        {
            any_rm_dm = true;
        }
    }
    if (!any_rm_dm)
    {
        return graph;
    }
    tdg::Graph resolved = graph;
    const auto priorities = compute_effective_priorities(resolved);
    for (tdg::Node &node : resolved.nodes_mut())
    {
        if (auto *task = tdg::as_task(node))
        {
            if (task->is_isr)
            {
                continue;
            }
            if (const auto it = priorities.find(task->id); it != priorities.end())
            {
                task->priority = it->second;
            }
        }
    }
    return resolved;
}

} // namespace ptpn::lower
