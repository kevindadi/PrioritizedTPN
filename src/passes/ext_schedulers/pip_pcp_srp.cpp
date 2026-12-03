#include "passes/ext_schedulers/pip_pcp_srp.h"

#include <utility>

#include "passes/ext_schedulers/policy_common.h"

namespace ptpn::passes::ext
{

PipRule::PipRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    index_.build(net, trace);
}

const std::vector<int> &PipRule::effective_priorities(const petri::Net &net, std::span<const int> marking) const
{
    if (cache_valid_ && cached_net_ == &net &&
        std::equal(cached_marking_.begin(), cached_marking_.end(), marking.begin(), marking.end()))
    {
        return cached_effective_;
    }

    const std::size_t task_count = index_.tasks().size();
    std::vector<int> effective(task_count, 0);
    for (std::size_t i = 0; i < task_count; ++i)
    {
        effective[i] = index_.tasks()[i].base_priority;
    }

    const LockTopology::MarkingState layout = index_.analyze_marking(marking);
    std::vector<std::pair<int, int>> wait_edges;
    for (const auto &[waiter, lock] : layout.blocked_requests)
    {
        const auto holder_it = layout.unique_holder.find(lock);
        if (holder_it != layout.unique_holder.end() && holder_it->second != waiter)
        {
            wait_edges.emplace_back(waiter, holder_it->second);
        }
    }
    inherit_priorities(effective, wait_edges, task_count);

    cached_effective_ = std::move(effective);
    cached_marking_.assign(marking.begin(), marking.end());
    cached_net_ = &net;
    cache_valid_ = true;
    return cached_effective_;
}

int PipRule::effective_priority(const engine::PolicyContext &context, std::size_t transition) const
{
    if (transition < index_.task_of_transition().size())
    {
        const int task = index_.task_of_transition()[transition];
        if (task >= 0 && context.state != nullptr)
        {
            const auto &effective = effective_priorities(context.net, context.state->marking);
            if (static_cast<std::size_t>(task) < effective.size())
            {
                return effective[static_cast<std::size_t>(task)];
            }
        }
    }
    return context.net.transition(TransitionId{transition}).priority;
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
    for (const auto &[waiter, lock] : state.layout.blocked_requests)
    {
        const auto holder_it = state.layout.unique_holder.find(lock);
        if (holder_it != state.layout.unique_holder.end() && holder_it->second != waiter)
        {
            wait_edges.emplace_back(waiter, holder_it->second);
        }
    }

    for (const auto &[waiter, lock] : state.layout.free_requests)
    {
        (void)lock;
        const std::optional<int> ceiling = index_.system_ceiling_excluding(state.layout, waiter);
        if (!ceiling || static_cast<std::size_t>(waiter) >= tasks.size())
        {
            continue;
        }
        if (tasks[static_cast<std::size_t>(waiter)].base_priority > *ceiling)
        {
            continue;
        }
        int holder = -1;
        for (const auto &[held_lock, held_by] : state.layout.unique_holder)
        {
            if (held_by == waiter)
            {
                continue;
            }
            const std::optional<int> held_ceiling = index_.lock_ceiling(held_lock);
            if (held_ceiling && *held_ceiling == *ceiling)
            {
                holder = held_by;
                break;
            }
        }
        if (holder >= 0 && holder != waiter)
        {
            wait_edges.emplace_back(waiter, holder);
        }
    }

    inherit_priorities(state.effective, wait_edges, task_count);

    cached_dynamic_ = std::move(state);
    cached_marking_.assign(marking.begin(), marking.end());
    cached_net_ = &net;
    cache_valid_ = true;
    return cached_dynamic_;
}

int PcpRule::effective_priority(const engine::PolicyContext &context, std::size_t transition) const
{
    if (transition < index_.task_of_transition().size())
    {
        const int task = index_.task_of_transition()[transition];
        if (task >= 0 && context.state != nullptr)
        {
            const DynamicState &state = dynamic_state(context.net, context.state->marking);
            if (static_cast<std::size_t>(task) < state.effective.size())
            {
                return state.effective[static_cast<std::size_t>(task)];
            }
        }
    }
    return context.net.transition(TransitionId{transition}).priority;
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
    const DynamicState &state = dynamic_state(context.net, marking);

    const auto holder_it = state.layout.unique_holder.find(binding.lock);
    if (holder_it != state.layout.unique_holder.end() && holder_it->second != task)
    {
        return true;
    }
    if (marking[binding.lock_place.index()] == 0)
    {
        return true;
    }
    const std::optional<int> ceiling = index_.system_ceiling_excluding(state.layout, task);
    if (!ceiling)
    {
        return true;
    }
    return task_record.base_priority > *ceiling;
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
    // Only a transition consuming the task's entry_place opens a new job.
    if (!record.entry_place.is_valid() || context.net.pre_weight(record.entry_place, TransitionId{transition}) <= 0)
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
    if (layout.token_place[ordinal] != record.entry_place)
    {
        return true;
    }

    const std::optional<int> ceiling = index_.system_ceiling(layout);
    if (!ceiling)
    {
        return true;
    }
    return record.base_priority > *ceiling;
}

} // namespace ptpn::passes::ext
