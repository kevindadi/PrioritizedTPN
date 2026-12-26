#include "passes/ext_schedulers/pip_pcp_srp.h"

#include <algorithm>
#include <limits>
#include <utility>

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
    std::vector<int> effective(task_count, 0);
    for (std::size_t i = 0; i < task_count; ++i)
    {
        effective[i] = index_.tasks()[i].base_priority;
    }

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
            const int req_prio = index_.request_priority(waiter, lock_id, layout.token_place[static_cast<std::size_t>(waiter)]);
            effective[static_cast<std::size_t>(waiter)] = std::max(effective[static_cast<std::size_t>(waiter)], req_prio);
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
    state.effective.resize(task_count, 0);
    for (std::size_t i = 0; i < task_count; ++i)
    {
        state.effective[i] = tasks[i].base_priority;
    }
    state.layout = index_.analyze_marking(marking);

    std::vector<std::pair<int, int>> wait_edges;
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
            state.effective[static_cast<std::size_t>(waiter)] =
                std::max(state.effective[static_cast<std::size_t>(waiter)], req_prio);
        }
        const int holder = state.layout.unique_holder[static_cast<std::size_t>(lock_id)];
        if (holder >= 0 && holder != waiter)
        {
            wait_edges.emplace_back(waiter, holder);
        }
    }

    for (const auto &[waiter, lock_id] : state.layout.free_requests)
    {
        if (!index_.is_mutex_lock(lock_id))
        {
            continue;
        }
        const std::optional<int> ceiling = index_.system_ceiling_excluding_for_task(state.layout, waiter);
        if (!ceiling || static_cast<std::size_t>(waiter) >= tasks.size())
        {
            continue;
        }
        const int waiter_prio =
            index_.request_priority(waiter, lock_id, state.layout.token_place[static_cast<std::size_t>(waiter)]);
        if (waiter_prio > *ceiling)
        {
            continue;
        }
        state.effective[static_cast<std::size_t>(waiter)] =
            std::max(state.effective[static_cast<std::size_t>(waiter)], waiter_prio);
        for (std::size_t held_lid = 0; held_lid < state.layout.unique_holder.size(); ++held_lid)
        {
            const int held_by = state.layout.unique_holder[held_lid];
            if (held_by < 0 || held_by == waiter)
            {
                continue;
            }
            if (!index_.lock_in_task_domain(static_cast<int>(held_lid), held_by, waiter, /*include_component=*/true))
            {
                continue;
            }
            const std::optional<int> held_ceiling = index_.lock_ceiling(static_cast<int>(held_lid));
            if (held_ceiling && *held_ceiling == *ceiling)
            {
                wait_edges.emplace_back(waiter, held_by);
            }
        }
    }

    inherit_priorities(state.effective, wait_edges, task_count);

    state.inherited.assign(task_count, std::numeric_limits<int>::min());
    for (const auto &[waiter, holder] : wait_edges)
    {
        if (waiter >= 0 && holder >= 0 && static_cast<std::size_t>(waiter) < task_count &&
            static_cast<std::size_t>(holder) < task_count)
        {
            state.inherited[static_cast<std::size_t>(holder)] =
                std::max(state.inherited[static_cast<std::size_t>(holder)],
                         state.effective[static_cast<std::size_t>(waiter)]);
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
    const int acq_prio = std::max(task_record.base_priority, context.net.transition(TransitionId{transition}).priority);
    return acq_prio > *ceiling;
}

SrpRule::SrpRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    index_.build(net, trace);
}

std::optional<int> SrpRule::lock_ceiling(const std::string &lock) const
{
    return index_.lock_ceiling(lock);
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
    const int task = index_.task_of_transition()[transition];
    if (task < 0)
    {
        return true;
    }
    const LockTopology::TaskRecord &record = index_.tasks()[static_cast<std::size_t>(task)];
    // Only a transition consuming one of the task's entry places opens a new job.
    bool consumes_entry = false;
    for (const PlaceId ep : record.entry_places)
    {
        if (ep.is_valid() && context.net.pre_weight(ep, TransitionId{transition}) > 0)
        {
            consumes_entry = true;
            break;
        }
    }
    if (!consumes_entry)
    {
        return true;
    }

    // Never retroactively block an already-started job (e.g. a 0-lock job mid-execution on a
    // core when a ceiling rises later).
    if (context.running != nullptr && engine::contains(*context.running, transition))
    {
        return true;
    }
    if (context.source_state != nullptr && transition != context.fired_transition &&
        transition < context.net.num_transitions())
    {
        const int idx = context.source_state->exec_index(transition);
        if (idx > 0 && context.source_state->zone.get_constraint(0, static_cast<std::size_t>(idx)) < 0)
        {
            return true;
        }
    }
    if (const std::optional<bool> admitted = job_admitted(context, transition); admitted.has_value() && *admitted)
    {
        return true;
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
    if (!layout.at_entry[ordinal])
    {
        return true;
    }

    const std::optional<int> ceiling = index_.system_ceiling_for_task(layout, task);
    if (!ceiling)
    {
        return true;
    }
    const int effective_start_prio =
        std::max(record.base_priority, context.net.transition(TransitionId{transition}).priority);
    return effective_start_prio > *ceiling;
}

} // namespace ptpn::passes::ext
