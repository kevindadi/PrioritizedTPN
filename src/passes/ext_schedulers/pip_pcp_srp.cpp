// ============================================================================
// Module: passes/ext_schedulers/pip_pcp_srp.cpp
// Role:   Implements `PipRule`, `PcpRule`, and `SrpRule` over `LockTopology`.
// Key Formal Invariants:
//   - Waiter priorities in PIP/PCP and admission priorities in PCP/SRP read
//     the actual transition priority (`tr.priority` / `request_priority`),
//     never clamping downward per-segment priority overrides back up to
//     `task.base_priority`.
//   - `PcpRule::dynamic_state` iterates ceiling-blocking inheritance to a
//     fixed point so a waiter's active dynamic priority `max(req_prio,
//     inherited[waiter])` governs both `admissible()` and wait-edge generation,
//     and EVERY lock holder with `held_ceiling >= waiter_prio` receives a
//     wait-edge and inherits `waiter`'s priority.
//   - `SrpRule` rejects unsupported multi-core / SMT configurations
//     (`cores_per_cpu > 1` or cross-core shared mutexes/semaphores on any SRP
//     core) with `UnsupportedClassError`, leaves off-CPU `suspend` transitions
//     (`core < 0`) unblocked, gates both job-entry and post-suspension CPU
//     resume transitions against held mutexes + exhausted semaphores, and uses
//     `job_admission_status` (`DefinitelyAdmitted || PossiblyAdmitted`) on
//     entry transitions to stay monotone under zone inclusion (`Z1 <= Z2`).
// ============================================================================

#include "passes/ext_schedulers/pip_pcp_srp.h"

#include <algorithm>
#include <limits>
#include <set>
#include <string>
#include <utility>

#include "common/result.h"
#include "passes/ext_schedulers/policy_common.h"

namespace ptpn::passes::ext
{

PipRule::PipRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    index_.build(net, trace);
}

const std::vector<int> &PipRule::inherited_priorities(const petri::Net &net, std::span<const int> marking) const
{
    if (cache_valid_ && cached_net_ == &net &&
        std::equal(cached_marking_.begin(), cached_marking_.end(), marking.begin(), marking.end()))
    {
        return cached_inherited_;
    }

    const std::size_t task_count = index_.tasks().size();
    // Seed waiter priorities strictly from actual acquire-transition priorities
    // (honoring downward segment priority overrides rather than clamping to base_priority).
    std::vector<int> effective(task_count, std::numeric_limits<int>::min());

    const LockTopology::MarkingState layout = index_.analyze_marking(marking);
    std::vector<std::pair<int, int>> wait_edges;
    for (const auto &[waiter, lock_id] : layout.blocked_requests)
    {
        if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= layout.unique_holder.size())
        {
            continue;
        }
        if (waiter >= 0 && static_cast<std::size_t>(waiter) < task_count)
        {
            const int req_prio =
                index_.request_priority(waiter, lock_id, layout.token_place[static_cast<std::size_t>(waiter)]);
            effective[static_cast<std::size_t>(waiter)] =
                std::max(effective[static_cast<std::size_t>(waiter)], req_prio);
        }
        const int holder = layout.unique_holder[static_cast<std::size_t>(lock_id)];
        if (holder >= 0 && holder != waiter)
        {
            wait_edges.emplace_back(waiter, holder);
        }
    }
    inherit_priorities(effective, wait_edges, task_count);

    std::vector<int> inherited(task_count, std::numeric_limits<int>::min());
    for (const auto &[waiter, holder] : wait_edges)
    {
        if (waiter >= 0 && holder >= 0 && static_cast<std::size_t>(waiter) < task_count &&
            static_cast<std::size_t>(holder) < task_count)
        {
            inherited[static_cast<std::size_t>(holder)] =
                std::max(inherited[static_cast<std::size_t>(holder)], effective[static_cast<std::size_t>(waiter)]);
        }
    }

    cached_inherited_ = std::move(inherited);
    cached_marking_.assign(marking.begin(), marking.end());
    cached_net_ = &net;
    cache_valid_ = true;
    return cached_inherited_;
}

int PipRule::effective_priority(const engine::PolicyContext &context, std::size_t transition) const
{
    const auto &tr = context.net.transition(TransitionId{transition});
    if (tr.core < 0)
    {
        return tr.priority;
    }
    const int tr_prio = tr.priority;
    if (transition < index_.task_of_transition().size())
    {
        const int task = index_.task_of_transition()[transition];
        if (task >= 0 && context.state != nullptr)
        {
            const auto &inherited = inherited_priorities(context.net, context.state->marking);
            const std::size_t ordinal = static_cast<std::size_t>(task);
            if (ordinal < inherited.size())
            {
                return std::max(tr_prio, inherited[ordinal]);
            }
        }
    }
    return tr_prio;
}

bool PipRule::admissible(const engine::PolicyContext & /*context*/, std::size_t /*transition*/) const
{
    return true;
}

PcpRule::PcpRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    index_.build(net, trace);
}

std::optional<int> PcpRule::lock_ceiling(const std::string &lock) const
{
    return index_.lock_ceiling(lock);
}

const PcpRule::DynamicState &PcpRule::dynamic_state(const petri::Net &net, std::span<const int> marking) const
{
    if (cache_valid_ && cached_net_ == &net &&
        std::equal(cached_marking_.begin(), cached_marking_.end(), marking.begin(), marking.end()))
    {
        return cached_dynamic_;
    }

    const auto &tasks = index_.tasks();
    const std::size_t task_count = tasks.size();

    DynamicState state;
    state.layout = index_.analyze_marking(marking);

    // Seed waiter priorities from actual acquire-transition priorities (honoring
    // downward per-segment priority overrides) and collect direct blocked wait edges.
    std::vector<int> base_waiter_prio(task_count, std::numeric_limits<int>::min());
    std::vector<std::pair<int, int>> blocked_edges;
    for (const auto &[waiter, lock_id] : state.layout.blocked_requests)
    {
        if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= state.layout.unique_holder.size())
        {
            continue;
        }
        if (waiter >= 0 && static_cast<std::size_t>(waiter) < task_count)
        {
            const int req_prio =
                index_.request_priority(waiter, lock_id, state.layout.token_place[static_cast<std::size_t>(waiter)]);
            base_waiter_prio[static_cast<std::size_t>(waiter)] =
                std::max(base_waiter_prio[static_cast<std::size_t>(waiter)], req_prio);
        }
        const int holder = state.layout.unique_holder[static_cast<std::size_t>(lock_id)];
        if (holder >= 0 && holder != waiter)
        {
            blocked_edges.emplace_back(waiter, holder);
        }
    }

    // Propagate direct blocked-request inheritance first, then iterate ceiling-blocked
    // free requests to fixed point so each waiter's active dynamic priority
    // `max(req_prio, inherited[waiter])` governs both ceiling blocking (`admissible`)
    // and inheritance across EVERY blocking lock holder (`held_ceiling >= waiter_prio`).
    state.effective = base_waiter_prio;
    inherit_priorities(state.effective, blocked_edges, task_count);

    state.inherited.assign(task_count, std::numeric_limits<int>::min());
    for (const auto &[waiter, holder] : blocked_edges)
    {
        if (waiter >= 0 && holder >= 0 && static_cast<std::size_t>(waiter) < task_count &&
            static_cast<std::size_t>(holder) < task_count)
        {
            state.inherited[static_cast<std::size_t>(holder)] =
                std::max(state.inherited[static_cast<std::size_t>(holder)],
                         state.effective[static_cast<std::size_t>(waiter)]);
        }
    }

    std::vector<std::pair<int, int>> prev_ceiling_edges;
    for (std::size_t iter = 0; iter <= task_count; ++iter)
    {
        std::vector<std::pair<int, int>> ceiling_edges;
        std::vector<int> round_effective = base_waiter_prio;
        for (const auto &[waiter, lock_id] : state.layout.free_requests)
        {
            if (!index_.is_mutex_lock(lock_id) || waiter < 0 || static_cast<std::size_t>(waiter) >= task_count)
            {
                continue;
            }
            const std::optional<int> ceiling = index_.system_ceiling_excluding_for_task(state.layout, waiter);
            if (!ceiling)
            {
                continue;
            }
            const std::size_t w = static_cast<std::size_t>(waiter);
            const int req_prio = index_.request_priority(waiter, lock_id, state.layout.token_place[w]);
            const int waiter_prio = std::max(req_prio, state.inherited[w]);
            if (waiter_prio > *ceiling)
            {
                continue;
            }
            round_effective[w] = std::max(round_effective[w], req_prio);
            for (std::size_t held_lid = 0; held_lid < state.layout.unique_holder.size(); ++held_lid)
            {
                const int held_by = state.layout.unique_holder[held_lid];
                if (held_by < 0 || held_by == waiter)
                {
                    continue;
                }
                if (!index_.lock_in_task_domain(static_cast<int>(held_lid), held_by, waiter,
                                                /*include_component=*/true))
                {
                    continue;
                }
                const std::optional<int> held_ceiling = index_.lock_ceiling(static_cast<int>(held_lid));
                if (held_ceiling && *held_ceiling >= waiter_prio)
                {
                    ceiling_edges.emplace_back(waiter, held_by);
                }
            }
        }

        std::vector<std::pair<int, int>> all_edges = blocked_edges;
        all_edges.insert(all_edges.end(), ceiling_edges.begin(), ceiling_edges.end());
        inherit_priorities(round_effective, all_edges, task_count);

        std::vector<int> round_inherited(task_count, std::numeric_limits<int>::min());
        for (const auto &[waiter, holder] : all_edges)
        {
            if (waiter >= 0 && holder >= 0 && static_cast<std::size_t>(waiter) < task_count &&
                static_cast<std::size_t>(holder) < task_count)
            {
                round_inherited[static_cast<std::size_t>(holder)] =
                    std::max(round_inherited[static_cast<std::size_t>(holder)],
                             round_effective[static_cast<std::size_t>(waiter)]);
            }
        }

        const bool converged = (ceiling_edges == prev_ceiling_edges && round_inherited == state.inherited);
        state.effective = std::move(round_effective);
        state.inherited = std::move(round_inherited);
        prev_ceiling_edges = std::move(ceiling_edges);
        if (converged)
        {
            break;
        }
    }

    cached_dynamic_ = std::move(state);
    cached_marking_.assign(marking.begin(), marking.end());
    cached_net_ = &net;
    cache_valid_ = true;
    return cached_dynamic_;
}

int PcpRule::effective_priority(const engine::PolicyContext &context, std::size_t transition) const
{
    const auto &tr = context.net.transition(TransitionId{transition});
    if (tr.core < 0)
    {
        return tr.priority;
    }
    const int tr_prio = tr.priority;
    if (transition < index_.task_of_transition().size())
    {
        const int task = index_.task_of_transition()[transition];
        if (task >= 0 && context.state != nullptr)
        {
            const DynamicState &state = dynamic_state(context.net, context.state->marking);
            const std::size_t ordinal = static_cast<std::size_t>(task);
            if (ordinal < state.inherited.size())
            {
                return std::max(tr_prio, state.inherited[ordinal]);
            }
        }
    }
    return tr_prio;
}

bool PcpRule::admissible(const engine::PolicyContext &context, std::size_t transition) const
{
    const auto acquire_it = index_.acquire_transitions().find(transition);
    if (acquire_it == index_.acquire_transitions().end() || context.state == nullptr)
    {
        return true;
    }
    const auto &marking = context.state->marking;
    if (marking.size() != context.net.num_places())
    {
        return true;
    }

    const int task = acquire_it->second.first;
    const std::size_t lock_index = acquire_it->second.second;
    const auto &task_record = index_.tasks()[static_cast<std::size_t>(task)];
    const LockTopology::LockBinding &binding = task_record.locks[lock_index];
    if (binding.is_spin || binding.is_semaphore)
    {
        return true;
    }
    const DynamicState &state = dynamic_state(context.net, marking);

    if (binding.lock_id >= 0 && static_cast<std::size_t>(binding.lock_id) < state.layout.unique_holder.size())
    {
        const int holder = state.layout.unique_holder[static_cast<std::size_t>(binding.lock_id)];
        if (holder >= 0 && holder != task)
        {
            return true;
        }
    }
    if (marking[binding.lock_place.index()] == 0)
    {
        return true;
    }
    const std::optional<int> ceiling = index_.system_ceiling_excluding_for_task(state.layout, task);
    if (!ceiling)
    {
        return true;
    }
    // Evaluate PCP admission using the waiter's actual active dynamic priority
    // `max(tr.priority, state.inherited[task])` rather than clamping downward
    // overrides up to `base_priority` or ignoring inherited priority.
    const int tr_prio = context.net.transition(TransitionId{transition}).priority;
    const std::size_t ordinal = static_cast<std::size_t>(task);
    const int active_prio = (ordinal < state.inherited.size()) ? std::max(tr_prio, state.inherited[ordinal]) : tr_prio;
    return active_prio > *ceiling;
}

SrpRule::SrpRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    index_.build(net, trace);

    // Determine which cores are governed by SRP (supporting both homogeneous SRP
    // and heterogeneous `core_policies` where only a subset of cores run SRP).
    std::set<int> srp_cores;
    for (const auto &task : index_.tasks())
    {
        if (task.core >= 0 && trace.policy_for_core(task.core) == tdg::SchedulePolicy::Srp)
        {
            srp_cores.insert(task.core);
        }
    }
    for (const auto &[core, cp] : trace.core_policies)
    {
        if (core >= 0 && cp == tdg::SchedulePolicy::Srp)
        {
            srp_cores.insert(core);
        }
    }
    if (srp_cores.empty() && trace.core_policies.empty())
    {
        for (const auto &task : index_.tasks())
        {
            if (task.core >= 0)
            {
                srp_cores.insert(task.core);
            }
        }
    }

    // Guard (a): Baker's single-core SRP requires single-threaded cores (`cores_per_cpu == 1`).
    for (const int core : srp_cores)
    {
        const int par = net.parallelism_of_core(core);
        if (par > 1)
        {
            throw UnsupportedClassError("SRP requires cores_per_cpu == 1 (single-threaded cores), but core " +
                                            std::to_string(core) + " has parallelism " + std::to_string(par) +
                                            "; SMT/multi-threaded SRP requires MSRP/MPCP",
                                        "config:cores_per_cpu");
        }
    }

    // Guard (b): Partitioned multi-core SRP requires per-core mutexes/semaphores;
    // cross-core shared mutexes/semaphores cannot prevent AB-BA deadlocks under
    // single-core SRP alone and require a multi-core extension (MSRP or MPCP).
    for (std::size_t lid = 0; lid < index_.lock_count(); ++lid)
    {
        const int lock_id = static_cast<int>(lid);
        if (index_.is_spin_lock(lock_id) || !index_.is_global_lock(lock_id))
        {
            continue;
        }
        for (const int core : index_.lock_cores(lock_id))
        {
            if (srp_cores.contains(core))
            {
                throw UnsupportedClassError(
                    "SRP does not support cross-core shared mutex/semaphore '" + index_.lock_name(lock_id) +
                        "' (accessed across multiple cores including SRP core " + std::to_string(core) +
                        "); cross-core global resources require MSRP/MPCP",
                    "lock:" + index_.lock_name(lock_id));
            }
        }
    }
}

std::optional<int> SrpRule::lock_ceiling(const std::string &lock) const
{
    return index_.resource_ceiling(lock);
}

const LockTopology::MarkingState &SrpRule::dynamic_state(const petri::Net &net, std::span<const int> marking) const
{
    if (cache_valid_ && cached_net_ == &net &&
        std::equal(cached_marking_.begin(), cached_marking_.end(), marking.begin(), marking.end()))
    {
        return cached_layout_;
    }
    cached_layout_ = index_.analyze_marking(marking);
    cached_marking_.assign(marking.begin(), marking.end());
    cached_net_ = &net;
    cache_valid_ = true;
    return cached_layout_;
}

int SrpRule::effective_priority(const engine::PolicyContext &context, std::size_t transition) const
{
    return context.net.transition(TransitionId{transition}).priority;
}

bool SrpRule::admissible(const engine::PolicyContext &context, std::size_t transition) const
{
    if (context.state == nullptr || transition >= index_.task_of_transition().size())
    {
        return true;
    }
    // Off-CPU transitions (e.g. control-core self-suspension / I/O wait) do not
    // occupy the CPU and must never be blocked by the CPU's SRP system ceiling.
    const petri::Transition &tr = context.net.transition(TransitionId{transition});
    if (tr.core < 0)
    {
        return true;
    }
    const int task = index_.task_of_transition()[transition];
    if (task < 0)
    {
        return true;
    }
    const LockTopology::TaskRecord &record = index_.tasks()[static_cast<std::size_t>(task)];

    // Gate BOTH job-entry transitions (opening a new job on the CPU) AND
    // post-suspension CPU resume transitions (reclaiming the CPU after an
    // off-CPU `suspend` step).
    bool consumes_entry = false;
    for (const PlaceId ep : record.entry_places)
    {
        if (ep.is_valid() && context.net.pre_weight(ep, TransitionId{transition}) > 0)
        {
            consumes_entry = true;
            break;
        }
    }
    const bool consumes_post_suspend =
        std::find(record.post_suspend_resume_transitions.begin(), record.post_suspend_resume_transitions.end(),
                  TransitionId{transition}) != record.post_suspend_resume_transitions.end();
    if (!consumes_entry && !consumes_post_suspend)
    {
        return true;
    }

    // Never retroactively block an already-started transition once it has claimed
    // the CPU (consistent with `TieMode::Fifo` admission monotonicity under `Z1 <= Z2`).
    if (context.running != nullptr && engine::contains(*context.running, transition))
    {
        return true;
    }
    if (context.source_state != nullptr && context.fired_transition != engine::NO_TRANSITION &&
        context.fired_transition < context.net.num_transitions() && transition != context.fired_transition &&
        transition < context.net.num_transitions() &&
        context.net.is_persistently_enabled(context.source_state->marking, TransitionId{context.fired_transition},
                                            TransitionId{transition}))
    {
        const int idx = context.source_state->exec_index(transition);
        if (idx > 0 && static_cast<std::size_t>(idx) < context.source_state->zone.size() &&
            context.source_state->zone.get_constraint(static_cast<std::size_t>(idx), 0) > 0)
        {
            return true;
        }
    }
    if (consumes_entry && !consumes_post_suspend)
    {
        if (const std::optional<engine::AdmissionStatus> status = job_admission_status(context, transition);
            status.has_value() && (*status == engine::AdmissionStatus::DefinitelyAdmitted ||
                                   *status == engine::AdmissionStatus::PossiblyAdmitted))
        {
            return true;
        }
    }

    const auto &marking = context.state->marking;
    if (marking.size() != context.net.num_places())
    {
        return true;
    }

    const LockTopology::MarkingState &layout = dynamic_state(context.net, marking);
    const std::size_t ordinal = static_cast<std::size_t>(task);
    if (ordinal >= layout.supported.size() || !layout.supported[ordinal])
    {
        return true;
    }
    if (consumes_entry && !consumes_post_suspend && !layout.at_entry[ordinal])
    {
        return true;
    }

    const std::optional<int> ceiling = index_.system_ceiling_for_task(layout, task);
    if (!ceiling)
    {
        return true;
    }
    // Use the actual transition priority directly (honoring downward segment overrides).
    return tr.priority > *ceiling;
}

} // namespace ptpn::passes::ext
