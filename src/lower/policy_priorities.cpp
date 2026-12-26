// ============================================================================
// Module: lower/policy_priorities.cpp
// Role:   RM/DM effective priority derivation, ancestor period inheritance for
//         dependency-triggered subtasks, and per-segment priority clearing on
//         RM/DM cores.
// Invariants:
//   - Larger integer priority strictly means higher scheduling urgency,
//     matching the P-TPN engine convention (`P1 < P2 => rank(P1) > rank(P2)`).
//   - Non-periodic dependency tasks on RM/DM cores inherit the minimum positive
//     period of any reachable upstream ancestor task across non-dashed,
//     non-self-loop control/branch/channel edges (cycle-safe BFS through sync
//     nodes); tasks with no key fall back to background priority `0` with a
//     warning log.
//   - On heterogeneous graphs combining RM/DM cores with Fixed/PIP/PCP/SRP
//     cores, RM/DM ranks occupy dense `1..K` ordinal integers; cross-core lock
//     ceilings compare raw integer priorities directly, so callers sharing
//     mutexes across RM/DM and manually prioritized cores should align priority
//     scales accordingly.
//   - `resolve_policy_priorities()` clears per-segment `priority` overrides on
//     RM/DM cores (across default, per-core-type, and per-core profiles) so
//     runtime `--policy rm/dm` overrides cannot leak fixed-priority inversions.
// ============================================================================

#include "lower/policy_priorities.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <spdlog/spdlog.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ptpn::lower
{

namespace
{

bool computes_priorities(tdg::SchedulePolicy policy) noexcept
{
    return policy == tdg::SchedulePolicy::Rm || policy == tdg::SchedulePolicy::Dm;
}

int priority_key(tdg::SchedulePolicy policy, const tdg::TaskSpec &task, int effective_period) noexcept
{
    if (policy == tdg::SchedulePolicy::Rm)
    {
        return effective_period;
    }
    return task.deadline > 0 ? task.deadline : effective_period;
}

// Finds the minimum positive period among all upstream ancestor tasks reachable
// via non-self-loop, non-dashed, non-dataflow edges (traversing sync nodes and
// guarding against cycles). Returns 0 when no periodic ancestor exists.
int min_ancestor_period(const tdg::Graph &graph,
                        const std::unordered_map<std::string, std::vector<std::string>> &rev_adj,
                        const std::string &start_task)
{
    std::unordered_set<std::string> visited;
    std::deque<std::string> queue;
    visited.insert(start_task);
    queue.push_back(start_task);

    int best = std::numeric_limits<int>::max();
    while (!queue.empty())
    {
        const std::string cur = std::move(queue.front());
        queue.pop_front();
        const auto it = rev_adj.find(cur);
        if (it == rev_adj.end())
        {
            continue;
        }
        for (const std::string &pred : it->second)
        {
            if (!visited.insert(pred).second)
            {
                continue;
            }
            const int p = graph.period_of(pred);
            if (p > 0)
            {
                best = std::min(best, p);
            }
            queue.push_back(pred);
        }
    }
    return best == std::numeric_limits<int>::max() ? 0 : best;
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

    // Reverse dependency map for ancestor period inheritance on non-periodic subtasks.
    std::unordered_map<std::string, std::vector<std::string>> rev_adj;
    for (const tdg::EdgeSpec &edge : graph.edges)
    {
        if (edge.is_self_loop() || edge.is_dashed() || edge.is_non_blocking_dataflow())
        {
            continue;
        }
        rev_adj[edge.target].push_back(edge.source);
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
        int eff_period = graph.period_of(task->id);
        int key = priority_key(eff, *task, eff_period);
        if (key <= 0)
        {
            eff_period = min_ancestor_period(graph, rev_adj, task->id);
            key = priority_key(eff, *task, eff_period);
        }
        if (key <= 0)
        {
            spdlog::warn("[LOWER] Task '{}' on {} core {} has no period/deadline or periodic ancestor; assigning "
                         "background priority 0",
                         task->id, tdg::to_string(eff), task->core);
        }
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
    const auto clear_time_prios = [](std::vector<tdg::TimeSegment> &segs) {
        for (tdg::TimeSegment &seg : segs)
        {
            seg.priority.reset();
        }
    };
    const auto clear_seg_prios = [](std::vector<tdg::TaskSegment> &segs) {
        for (tdg::TaskSegment &seg : segs)
        {
            seg.priority.reset();
        }
    };
    for (tdg::Node &node : resolved.nodes_mut())
    {
        if (auto *task = tdg::as_task(node))
        {
            if (task->is_isr || !computes_priorities(resolved.policy_for_core(task->core)))
            {
                continue;
            }
            if (const auto it = priorities.find(task->id); it != priorities.end())
            {
                task->priority = it->second;
            }
            clear_time_prios(task->time);
            for (auto &[ctype, segs] : task->time_by_core_type)
            {
                (void)ctype;
                clear_time_prios(segs);
            }
            for (auto &[cid, segs] : task->time_by_core)
            {
                (void)cid;
                clear_time_prios(segs);
            }
            clear_seg_prios(task->segments);
            for (auto &[ctype, segs] : task->segments_by_core_type)
            {
                (void)ctype;
                clear_seg_prios(segs);
            }
            for (auto &[cid, segs] : task->segments_by_core)
            {
                (void)cid;
                clear_seg_prios(segs);
            }
        }
    }
    return resolved;
}

} // namespace ptpn::lower
