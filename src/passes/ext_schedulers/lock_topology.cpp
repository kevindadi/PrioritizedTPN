#include "passes/ext_schedulers/lock_topology.h"

#include <algorithm>

namespace ptpn::passes::ext
{

namespace
{

bool contains_place(std::span<const PlaceId> places, PlaceId target) noexcept
{
    return std::find(places.begin(), places.end(), target) != places.end();
}

} // namespace

void LockTopology::build(const petri::Net &net, const lower::LoweringTrace &trace)
{
    net_ = &net;
    tasks_.clear();
    task_of_transition_.assign(net.num_transitions(), -1);
    acquire_transitions_.clear();
    lock_ceilings_.clear();

    for (const lower::TaskTrace &t : trace.tasks)
    {
        for (const std::string &lock : t.locks)
        {
            const auto it = lock_ceilings_.find(lock);
            if (it == lock_ceilings_.end())
            {
                lock_ceilings_.emplace(lock, t.priority);
            }
            else
            {
                it->second = std::max(it->second, t.priority);
            }
        }
    }

    std::vector<const lower::TaskTrace *> sorted;
    sorted.reserve(trace.tasks.size());
    for (const lower::TaskTrace &t : trace.tasks)
    {
        sorted.push_back(&t);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const lower::TaskTrace *a, const lower::TaskTrace *b) { return a->name < b->name; });

    for (const lower::TaskTrace *src : sorted)
    {
        if (src->all_places.empty())
        {
            continue;
        }

        TaskRecord task;
        task.name = src->name;
        task.base_priority = src->priority;
        task.entry_place = src->entry_place;
        task.all_places = src->all_places;
        task.all_transitions = src->all_transitions;

        const int ordinal = static_cast<int>(tasks_.size());
        for (std::size_t span_idx = 0; span_idx < src->lock_spans.size(); ++span_idx)
        {
            const lower::LockSpanTrace &span = src->lock_spans[span_idx];
            if (!span.lock_place.is_valid() || span.lock_place.index() >= net.num_places())
            {
                continue;
            }
            LockBinding binding;
            binding.lock = span.lock_name;
            binding.lock_place = span.lock_place;
            binding.request_places = span.request_places;
            binding.acquire_transitions = span.acquire_transitions;
            binding.hold_places = span.hold_places;

            const std::size_t binding_idx = task.locks.size();
            for (const TransitionId acq : binding.acquire_transitions)
            {
                if (acq.is_valid() && acq.index() < net.num_transitions())
                {
                    acquire_transitions_[acq.index()] = {ordinal, binding_idx};
                }
            }
            task.locks.push_back(std::move(binding));
        }

        for (const TransitionId tid : task.all_transitions)
        {
            if (tid.is_valid() && tid.index() < task_of_transition_.size())
            {
                task_of_transition_[tid.index()] = ordinal;
            }
        }
        tasks_.push_back(std::move(task));
    }
}

LockTopology::MarkingState LockTopology::analyze_marking(std::span<const int> marking) const
{
    MarkingState state;
    const std::size_t task_count = tasks_.size();
    state.supported.assign(task_count, false);
    state.token_place.assign(task_count, kInvalidPlace);

    if (net_ == nullptr || marking.size() != net_->num_places())
    {
        return state;
    }

    for (std::size_t i = 0; i < task_count; ++i)
    {
        const TaskRecord &task = tasks_[i];
        int tokens = 0;
        PlaceId unique = kInvalidPlace;
        for (const PlaceId p : task.all_places)
        {
            if (!p.is_valid() || p.index() >= marking.size())
            {
                continue;
            }
            const int count = marking[p.index()];
            if (count <= 0)
            {
                continue;
            }
            tokens += count;
            if (tokens == 1)
            {
                unique = p;
            }
            if (tokens > 1)
            {
                break;
            }
        }
        if (tokens == 1 && unique.is_valid())
        {
            state.supported[i] = true;
            state.token_place[i] = unique;
        }
    }

    std::map<std::string, std::vector<int>> claimants;
    for (std::size_t i = 0; i < task_count; ++i)
    {
        if (!state.supported[i])
        {
            continue;
        }
        const PlaceId pos = state.token_place[i];
        for (const LockBinding &binding : tasks_[i].locks)
        {
            if (!contains_place(binding.hold_places, pos))
            {
                continue;
            }
            if (marking[binding.lock_place.index()] != 0)
            {
                continue;
            }
            claimants[binding.lock].push_back(static_cast<int>(i));
        }
    }
    for (auto &[lock, claimants_list] : claimants)
    {
        std::sort(claimants_list.begin(), claimants_list.end());
        claimants_list.erase(std::unique(claimants_list.begin(), claimants_list.end()), claimants_list.end());
        if (claimants_list.size() == 1)
        {
            state.unique_holder[lock] = claimants_list.front();
        }
    }

    for (std::size_t i = 0; i < task_count; ++i)
    {
        if (!state.supported[i])
        {
            continue;
        }
        const PlaceId pos = state.token_place[i];
        for (const LockBinding &binding : tasks_[i].locks)
        {
            if (!contains_place(binding.request_places, pos))
            {
                continue;
            }
            bool enabled = false;
            for (const TransitionId acq : binding.acquire_transitions)
            {
                if (net_->is_enabled(marking, acq))
                {
                    enabled = true;
                    break;
                }
            }
            if (enabled)
            {
                state.free_requests.emplace_back(static_cast<int>(i), binding.lock);
            }
            else
            {
                state.blocked_requests.emplace_back(static_cast<int>(i), binding.lock);
            }
            break;
        }
    }

    return state;
}

std::optional<int> LockTopology::lock_ceiling(const std::string &lock) const
{
    const auto it = lock_ceilings_.find(lock);
    if (it == lock_ceilings_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<int> LockTopology::system_ceiling_excluding(const MarkingState &state, int task) const
{
    std::optional<int> ceiling;
    for (const auto &[lock, holder] : state.unique_holder)
    {
        if (holder == task)
        {
            continue;
        }
        const auto it = lock_ceilings_.find(lock);
        if (it == lock_ceilings_.end())
        {
            continue;
        }
        if (!ceiling || it->second > *ceiling)
        {
            ceiling = it->second;
        }
    }
    return ceiling;
}

std::optional<int> LockTopology::system_ceiling(const MarkingState &state) const
{
    std::optional<int> ceiling;
    for (const auto &[lock, holder] : state.unique_holder)
    {
        (void)holder;
        const auto it = lock_ceilings_.find(lock);
        if (it == lock_ceilings_.end())
        {
            continue;
        }
        if (!ceiling || it->second > *ceiling)
        {
            ceiling = it->second;
        }
    }
    return ceiling;
}

} // namespace ptpn::passes::ext
