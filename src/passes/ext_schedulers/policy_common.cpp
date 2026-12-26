// ============================================================================
// Module: passes/ext_schedulers/policy_common.cpp
// Role:   Implements transitive priority propagation, AND-join-consistent job
//         counting/in-flight predicates, and dynamic job-clock supported-class
//         validation & task-index construction (`build_release_task_index`).
// Key Formal Invariants:
//   - Multi-entry AND-join tasks (`entry_places.size() > 1`) count complete
//     barrier jobs as `min_{ep} M(ep) + sum_{ap} M(ap)` so partial upstream
//     arrivals never masquerade as overlapping jobs.
//   - `task_of_release_transition` records ONLY control transitions with a
//     direct post-arc into one of `task.entry_places` (or `task.entry_place`),
//     ensuring `jitter > 0` pipelines (`_fire -> _jitter_p -> _jitter -> entry`)
//     defer job-release overlap checks until `_jitter` actually posts to entry.
// ============================================================================

#include "passes/ext_schedulers/policy_common.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>

#include "common/ids.h"
#include "common/result.h"

namespace ptpn::passes::ext
{

void inherit_priorities(std::vector<int> &effective, const std::vector<std::pair<int, int>> &edges,
                        std::size_t task_count)
{
    for (std::size_t round = 0; round < task_count; ++round)
    {
        bool changed = false;
        for (const auto &[waiter, holder] : edges)
        {
            if (waiter < 0 || holder < 0)
            {
                continue;
            }
            const std::size_t w = static_cast<std::size_t>(waiter);
            const std::size_t h = static_cast<std::size_t>(holder);
            if (w >= effective.size() || h >= effective.size())
            {
                continue;
            }
            if (effective[h] < effective[w])
            {
                effective[h] = effective[w];
                changed = true;
            }
        }
        if (!changed)
        {
            break;
        }
    }
}

std::size_t count_task_tokens(const lower::TaskTrace &task, std::span<const int> marking)
{
    if (task.entry_places.size() > 1)
    {
        // Conjunctive AND-join: only complete barrier tuples (all entry places marked)
        // constitute a ready job, consistent with `MetricsAnalyzer::count_task_in_flight`.
        std::size_t min_entry = std::numeric_limits<std::size_t>::max();
        for (const PlaceId p : task.entry_places)
        {
            const std::size_t c = (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
                                      ? static_cast<std::size_t>(marking[p.index()])
                                      : 0;
            min_entry = std::min(min_entry, c);
        }
        if (min_entry == std::numeric_limits<std::size_t>::max())
        {
            min_entry = 0;
        }
        std::size_t admitted_sum = 0;
        for (const PlaceId p : task.admitted_places)
        {
            if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
            {
                admitted_sum += static_cast<std::size_t>(marking[p.index()]);
            }
        }
        return min_entry + admitted_sum;
    }
    std::size_t count = 0;
    const auto &places = !task.in_flight_places.empty() ? task.in_flight_places : task.all_places;
    for (const PlaceId p : places)
    {
        if (task.in_flight_places.empty() && task.exit_place.is_valid() && p == task.exit_place)
        {
            continue;
        }
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            count += static_cast<std::size_t>(marking[p.index()]);
        }
    }
    return count;
}

bool task_is_in_flight(const lower::TaskTrace &task, std::span<const int> marking)
{
    if (task.entry_places.size() > 1)
    {
        bool all_entries = true;
        for (const PlaceId p : task.entry_places)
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
        for (const PlaceId p : task.admitted_places)
        {
            if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
            {
                return true;
            }
        }
        return false;
    }
    if (!task.in_flight_places.empty())
    {
        for (const PlaceId p : task.in_flight_places)
        {
            if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
            {
                return true;
            }
        }
        return false;
    }
    if (task.entry_place.is_valid() && task.entry_place.index() < marking.size() &&
        marking[task.entry_place.index()] > 0)
    {
        return true;
    }
    for (const PlaceId p : task.entry_places)
    {
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            return true;
        }
    }
    for (const PlaceId p : task.admitted_places)
    {
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            return true;
        }
    }
    return false;
}

std::string task_name_or_ordinal(const std::vector<lower::TaskTrace> &tasks, std::size_t ordinal)
{
    return ordinal < tasks.size() ? tasks[ordinal].name : "#" + std::to_string(ordinal);
}

ReleaseTaskIndex build_release_task_index(const petri::Net &net, const lower::LoweringTrace &trace,
                                          const ReleaseClassOptions &options)
{
    const std::string name = options.label;
    ReleaseTaskIndex index;
    std::vector<char> is_isr_transition(net.num_transitions(), 0);
    for (const lower::TaskTrace &task : trace.tasks)
    {
        if (task.is_isr)
        {
            for (const TransitionId tid : task.all_transitions)
            {
                if (tid.is_valid() && tid.index() < is_isr_transition.size())
                {
                    is_isr_transition[tid.index()] = 1;
                }
            }
            for (const TransitionId tid : task.exec_transitions)
            {
                if (tid.is_valid() && tid.index() < is_isr_transition.size())
                {
                    if (const auto rec = net.recovery_transition_of(tid.index());
                        rec.has_value() && *rec < is_isr_transition.size())
                    {
                        is_isr_transition[*rec] = 1;
                    }
                }
            }
            continue;
        }
        index.tasks.push_back(task);
    }
    if (index.tasks.empty())
    {
        throw std::invalid_argument(name + " supported class requires lowering metadata; this net has no "
                                           "task traces");
    }
    index.task_of_transition.assign(net.num_transitions(), -1);
    index.task_of_periodic_transition.assign(net.num_transitions(), -1);
    index.task_of_release_transition.assign(net.num_transitions(), -1);

    if (!trace.lock_places.empty())
    {
        const bool task_uses_lock = std::any_of(index.tasks.begin(), index.tasks.end(),
                                                [](const lower::TaskTrace &t) { return !t.locks.empty(); });
        if (task_uses_lock || !trace.has_interrupts())
        {
            throw std::invalid_argument(
                name + " supported class does not include locks, but the net declares shared lock resources");
        }
    }

    std::size_t num_cores = 0;
    if (options.use_cpu_places && !trace.cpu_places.empty())
    {
        num_cores = trace.cpu_places.size();
        for (const PlaceId cpu : trace.cpu_places)
        {
            const petri::Place &place = net.place(cpu);
            if (place.capacity != 1)
            {
                throw std::invalid_argument(name +
                                            " requires cores_per_cpu == 1 (one running job per real core), but '" +
                                            place.name + "' has capacity " + std::to_string(place.capacity));
            }
        }
    }
    else
    {
        int max_core = -1;
        for (const lower::TaskTrace &t : index.tasks)
        {
            max_core = std::max(max_core, t.core);
        }
        num_cores = max_core >= 0 ? static_cast<std::size_t>(max_core) + 1 : 0;
    }

    if (options.require_single_core && num_cores > 1)
    {
        throw std::invalid_argument(name + " supported class is single-core, but the net has " +
                                    std::to_string(num_cores) + " real cores");
    }
    if (num_cores < 1)
    {
        throw std::invalid_argument(name + " requires num_cpus >= 1");
    }

    const auto &initial = net.initial_marking();
    for (std::size_t ordinal = 0; ordinal < index.tasks.size(); ++ordinal)
    {
        const lower::TaskTrace &task = index.tasks[ordinal];
        if (task.core < 0 || static_cast<std::size_t>(task.core) >= num_cores)
        {
            throw std::invalid_argument(name + " task '" + task.name + "' is bound to core " +
                                        std::to_string(task.core) + " outside [0, " + std::to_string(num_cores) + ")");
        }
        if (net.parallelism_of_core(task.core) != 1)
        {
            throw UnsupportedClassError(name + " requires cores_per_cpu == 1 (one running job per real core), but core " +
                                            std::to_string(task.core) + " has parallelism " +
                                            std::to_string(net.parallelism_of_core(task.core)),
                                        "config:cores_per_cpu");
        }
        if (!task.locks.empty())
        {
            throw std::invalid_argument(name + " supported class does not include locks; task '" + task.name +
                                        "' declares locks");
        }
        if (options.require_deadline && task.deadline <= 0)
        {
            throw std::invalid_argument(name + " requires a positive absolute deadline for task '" + task.name + "'");
        }
        if (!task.entry_place.is_valid() || task.all_transitions.empty())
        {
            throw std::invalid_argument(name + " task '" + task.name + "' has incomplete trace metadata");
        }

        if (options.require_deterministic_segments)
        {
            long long wcet_sum = 0;
            for (const TransitionId tid : task.exec_transitions)
            {
                const petri::Transition &seg = net.transition(tid);
                if (seg.time_interval.left_open || seg.time_interval.right_open ||
                    seg.time_interval.earliest != seg.time_interval.latest || seg.time_interval.earliest < 0)
                {
                    throw std::invalid_argument(
                        name + " supports only deterministic execution segments (earliest == latest); task '" +
                        task.name + "' has a non-deterministic or open interval on T" + std::to_string(tid.index()));
                }
                wcet_sum += seg.time_interval.latest;
            }
            if (wcet_sum > std::numeric_limits<int>::max())
            {
                throw std::invalid_argument(name + " worst-case execution time for task '" + task.name +
                                            "' does not fit in an int");
            }
            if (task.wcet < 0 || static_cast<long long>(task.wcet) != wcet_sum)
            {
                throw std::invalid_argument(
                    name +
                    " requires TaskTrace::wcet to equal the sum of deterministic execution segments "
                    "for task '" +
                    task.name + "'");
            }
            const long long initial_chi = static_cast<long long>(task.wcet) - task.deadline;
            if (initial_chi < std::numeric_limits<int>::min() || initial_chi > std::numeric_limits<int>::max())
            {
                throw std::invalid_argument(name +
                                            " initial laxity chi = wcet - deadline does not fit in "
                                            "an int for task '" +
                                            task.name + "'");
            }
        }

        for (const PlaceId pid : task.all_places)
        {
            if (pid.index() >= net.num_places())
            {
                throw std::invalid_argument(name + " task '" + task.name + "' references an out-of-range place");
            }
            const petri::Place &place = net.place(pid);
            if (place.capacity != 1 || !place.saturate)
            {
                throw std::invalid_argument(
                    name + " requires task_place_capacity == 1 with saturating task places; task '" + task.name +
                    "' uses a place with capacity " + std::to_string(place.capacity) +
                    (place.saturate ? "" : " (non-saturating)"));
            }
        }

        for (const TransitionId tid : task.all_transitions)
        {
            if (tid.index() >= net.num_transitions())
            {
                throw std::invalid_argument(name + " task '" + task.name + "' references an out-of-range transition");
            }
            const petri::Transition &tr = net.transition(tid);
            const bool is_self_suspend =
                tr.core == kControlCore && std::find(task.suspend_transitions.begin(), task.suspend_transitions.end(),
                                                     tid) != task.suspend_transitions.end();
            if (tr.core != task.core && !is_self_suspend)
            {
                throw std::invalid_argument(name + " task '" + task.name + "' has a chain transition T" +
                                            std::to_string(tid.index()) + " on core " + std::to_string(tr.core) +
                                            " (TaskTrace binds the task to core " + std::to_string(task.core) + ")");
            }
            if (index.task_of_transition[tid.index()] >= 0)
            {
                throw std::invalid_argument(name + " task chains share transition T" + std::to_string(tid.index()));
            }
            index.task_of_transition[tid.index()] = static_cast<int>(ordinal);
        }

        if (task.periodic_transition.has_value())
        {
            const TransitionId ptid = *task.periodic_transition;
            if (ptid.index() >= net.num_transitions())
            {
                throw std::invalid_argument(name + " task '" + task.name +
                                            "' has an out-of-range periodic release transition");
            }
            const petri::Transition &release = net.transition(ptid);
            if (release.core >= 0)
            {
                throw std::invalid_argument(name + " periodic release for task '" + task.name +
                                            "' must be a control transition (core < 0), got core " +
                                            std::to_string(release.core));
            }
            if (release.time_interval.left_open || release.time_interval.right_open ||
                release.time_interval.effective_earliest() <= 0)
            {
                throw std::invalid_argument(name + " supported class requires a positive release period for task '" +
                                            task.name + "'");
            }
            if (task.period <= 0)
            {
                throw std::invalid_argument(name + " periodic task '" + task.name + "' has no positive period");
            }
            if (index.task_of_periodic_transition[ptid.index()] >= 0)
            {
                throw std::invalid_argument(name + " periodic release transition T" + std::to_string(ptid.index()) +
                                            " is shared by multiple tasks");
            }
            index.task_of_periodic_transition[ptid.index()] = static_cast<int>(ordinal);
        }
        else if (task.period > 0)
        {
            throw std::invalid_argument(name + " task '" + task.name +
                                        "' declares a period but the net has no periodic release transition");
        }

        for (const TransitionId rtid : task.release_transitions)
        {
            if (!rtid.is_valid() || rtid.index() >= net.num_transitions())
            {
                throw std::invalid_argument(name + " task '" + task.name + "' has an out-of-range release transition");
            }
            if (net.transition(rtid).core >= 0)
            {
                throw std::invalid_argument(name + " release transition for task '" + task.name +
                                            "' must be a control transition (core < 0), got core " +
                                            std::to_string(net.transition(rtid).core));
            }
            // Only map release transitions that deposit tokens directly into one of
            // `task`'s entry places. Under `jitter > 0`, `_fire` / `_offset_fire` post
            // into `_jitter_p` while `_jitter` posts into `entry_places`, so only
            // `_jitter` releases an actual job and triggers overlap checks.
            bool posts_to_entry = false;
            if (!task.entry_places.empty())
            {
                for (const PlaceId ep : task.entry_places)
                {
                    if (ep.is_valid() && net.post_weight(rtid, ep) > 0)
                    {
                        posts_to_entry = true;
                        break;
                    }
                }
            }
            else if (task.entry_place.is_valid())
            {
                posts_to_entry = net.post_weight(rtid, task.entry_place) > 0;
            }
            if (!posts_to_entry)
            {
                continue;
            }
            if (index.task_of_release_transition[rtid.index()] >= 0 &&
                index.task_of_release_transition[rtid.index()] != static_cast<int>(ordinal))
            {
                throw std::invalid_argument(name + " release transition T" + std::to_string(rtid.index()) +
                                            " is shared by multiple tasks");
            }
            index.task_of_release_transition[rtid.index()] = static_cast<int>(ordinal);
        }

        const std::size_t chain_tokens = count_task_tokens(task, initial);
        if (chain_tokens > 1)
        {
            throw std::invalid_argument(name + " supports at most one initial job per task; task '" + task.name +
                                        "' starts " + std::to_string(chain_tokens) + " tokens");
        }
        const bool at_initial_entry = [&]() {
            if (task.entry_places.size() > 1)
            {
                for (const PlaceId ep : task.entry_places)
                {
                    if (!ep.is_valid() || ep.index() >= initial.size() || initial[ep.index()] <= 0)
                    {
                        return false;
                    }
                }
                return true;
            }
            return initial[task.entry_place.index()] > 0;
        }();
        if (chain_tokens == 1 && !at_initial_entry)
        {
            throw std::invalid_argument(name + " initial job for task '" + task.name + "' must be at the task entry");
        }
        if (!task.periodic_transition.has_value() && chain_tokens == 0)
        {
            if (!options.allow_dependencies)
            {
                throw std::invalid_argument(name + " task '" + task.name +
                                            "' is neither periodic nor started at time 0");
            }
            auto has_incoming_arc = [&](PlaceId target_place) {
                for (std::size_t tid = 0; tid < net.num_transitions(); ++tid)
                {
                    for (const petri::PlaceArc &arc : net.post_arcs(TransitionId{tid}))
                    {
                        if (arc.place == target_place)
                        {
                            return true;
                        }
                    }
                }
                return false;
            };
            bool all_entries_driven = true;
            if (!task.entry_places.empty())
            {
                for (const PlaceId ep : task.entry_places)
                {
                    if (!has_incoming_arc(ep))
                    {
                        all_entries_driven = false;
                        break;
                    }
                }
            }
            else
            {
                all_entries_driven = has_incoming_arc(task.entry_place);
            }
            if (!all_entries_driven)
            {
                throw std::invalid_argument(name + " task '" + task.name +
                                            "' is neither periodic, started at time 0, nor released by a dependency");
            }
        }
    }

    std::vector<int> covered_cores;
    for (const lower::TaskTrace &task : index.tasks)
    {
        if (task.core >= 0 && std::find(covered_cores.begin(), covered_cores.end(), task.core) == covered_cores.end())
        {
            covered_cores.push_back(task.core);
        }
    }

    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        const int core = net.transition(TransitionId{t}).core;
        if (core < 0)
        {
            continue;
        }
        if (!trace.core_policies.empty() &&
            std::find(covered_cores.begin(), covered_cores.end(), core) == covered_cores.end())
        {
            continue;
        }
        if (index.task_of_transition[t] < 0)
        {
            if (is_isr_transition[t])
            {
                continue;
            }
            if (net.transition(TransitionId{t}).recovery_for.has_value())
            {
                throw UnsupportedClassError(
                    name + " supported class does not support --recovery-cost recovery transitions",
                    "option:recovery-cost");
            }
            throw std::invalid_argument(name + " supported class does not include real-core transition T" +
                                        std::to_string(t) + " outside a task chain");
        }
    }

    if (!options.allow_dependencies)
    {
        for (std::size_t t = 0; t < net.num_transitions(); ++t)
        {
            const int periodic_task = index.task_of_periodic_transition[t];
            const int release_task = index.task_of_release_transition[t];
            for (const petri::PlaceArc &arc : net.post_arcs(TransitionId{t}))
            {
                for (std::size_t ordinal = 0; ordinal < index.tasks.size(); ++ordinal)
                {
                    const lower::TaskTrace &task = index.tasks[ordinal];
                    const bool matches_entry = !task.entry_places.empty()
                                                   ? std::find(task.entry_places.begin(), task.entry_places.end(),
                                                               arc.place) != task.entry_places.end()
                                                   : (arc.place == task.entry_place);
                    if (!matches_entry)
                    {
                        continue;
                    }
                    if (periodic_task == static_cast<int>(ordinal) || release_task == static_cast<int>(ordinal))
                    {
                        continue;
                    }
                    throw UnsupportedClassError(
                        name + " supported class does not include dependency-driven releases: transition T" +
                            std::to_string(t) + " releases task '" + task.name +
                            "' without being its periodic release transition",
                        "task:" + task.name);
                }
            }
        }
    }

    return index;
}

} // namespace ptpn::passes::ext
