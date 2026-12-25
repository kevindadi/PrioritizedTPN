#include "passes/ext_schedulers/lock_topology.h"

#include <algorithm>
#include <numeric>

namespace ptpn::passes::ext
{

namespace
{

bool contains_place(std::span<const PlaceId> places, PlaceId target) noexcept
{
    return std::find(places.begin(), places.end(), target) != places.end();
}

struct UnionFind
{
    std::vector<int> parent;

    explicit UnionFind(std::size_t n) : parent(n)
    {
        std::iota(parent.begin(), parent.end(), 0);
    }

    int find(int x)
    {
        while (parent[static_cast<std::size_t>(x)] != x)
        {
            parent[static_cast<std::size_t>(x)] = parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(x)])];
            x = parent[static_cast<std::size_t>(x)];
        }
        return x;
    }

    void unite(int a, int b)
    {
        const int ra = find(a);
        const int rb = find(b);
        if (ra != rb)
        {
            parent[static_cast<std::size_t>(rb)] = ra;
        }
    }
};

} // namespace

void LockTopology::build(const petri::Net &net, const lower::LoweringTrace &trace)
{
    net_ = &net;
    tasks_.clear();
    task_of_transition_.assign(net.num_transitions(), -1);
    acquire_transitions_.clear();
    locks_.clear();
    lock_id_by_name_.clear();
    core_component_.clear();

    // Collect all lock names in sorted lexicographic order so lock_id preserves deterministic ordering.
    std::set<std::string> all_lock_names;
    std::set<std::string> spin_lock_names;
    std::set<std::string> semaphore_lock_names;
    for (const lower::TaskTrace &t : trace.tasks)
    {
        for (const std::string &lock : t.locks)
        {
            all_lock_names.insert(lock);
        }
        for (const lower::LockSpanTrace &span : t.lock_spans)
        {
            all_lock_names.insert(span.lock_name);
            if (span.is_spin)
            {
                spin_lock_names.insert(span.lock_name);
            }
            if (span.is_semaphore)
            {
                semaphore_lock_names.insert(span.lock_name);
            }
        }
    }

    locks_.reserve(all_lock_names.size());
    for (const std::string &name : all_lock_names)
    {
        const int lid = static_cast<int>(locks_.size());
        lock_id_by_name_.emplace(name, lid);
        LockInfo info;
        info.name = name;
        info.is_spin = spin_lock_names.contains(name);
        info.is_semaphore = semaphore_lock_names.contains(name);
        if (!info.is_semaphore)
        {
            const auto lp_it = trace.lock_places.find(name);
            if (lp_it != trace.lock_places.end() && lp_it->second.is_valid() &&
                lp_it->second.index() < net.num_places() && net.place(lp_it->second).capacity > 1)
            {
                info.is_semaphore = true;
            }
        }
        locks_.push_back(std::move(info));
    }

    // Compute per-lock static priority ceilings for binary mutex (non-spin, non-semaphore) locks.
    // Includes any per-segment transition priority overrides above task base priority.
    for (const lower::TaskTrace &t : trace.tasks)
    {
        int task_ceiling_prio = t.priority;
        for (const TransitionId tid : t.all_transitions)
        {
            if (tid.is_valid() && tid.index() < net.num_transitions() && net.transition(tid).core >= 0)
            {
                task_ceiling_prio = std::max(task_ceiling_prio, net.transition(tid).priority);
            }
        }
        auto register_ceiling = [&](const std::string &lock) {
            const auto it = lock_id_by_name_.find(lock);
            if (it == lock_id_by_name_.end())
            {
                return;
            }
            LockInfo &info = locks_[static_cast<std::size_t>(it->second)];
            if (info.is_spin || info.is_semaphore)
            {
                return;
            }
            if (!info.ceiling || task_ceiling_prio > *info.ceiling)
            {
                info.ceiling = task_ceiling_prio;
            }
        };
        for (const std::string &lock : t.locks)
        {
            register_ceiling(lock);
        }
        for (const lower::LockSpanTrace &span : t.lock_spans)
        {
            if (!span.is_spin && !span.is_semaphore)
            {
                register_ceiling(span.lock_name);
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

    std::map<int, int> core_to_node;
    auto core_node = [&](int core) -> int {
        const auto [it, inserted] = core_to_node.emplace(core, static_cast<int>(core_to_node.size()));
        (void)inserted;
        return it->second;
    };
    for (const lower::TaskTrace *src : sorted)
    {
        if (src->core >= 0)
        {
            (void)core_node(src->core);
        }
    }
    const int lock_node_base = static_cast<int>(core_to_node.size());
    UnionFind uf(static_cast<std::size_t>(lock_node_base) + locks_.size());

    for (const lower::TaskTrace *src : sorted)
    {
        if (src->all_places.empty())
        {
            continue;
        }

        TaskRecord task;
        task.name = src->name;
        task.core = src->core;
        task.base_priority = src->priority;
        task.entry_place = src->entry_place;
        task.entry_places = src->entry_places;
        if (task.entry_places.empty() && task.entry_place.is_valid())
        {
            task.entry_places.push_back(task.entry_place);
        }
        task.admitted_places = src->admitted_places;
        task.all_places = src->all_places;
        task.all_transitions = src->all_transitions;

        const int ordinal = static_cast<int>(tasks_.size());
        std::vector<int> task_mutex_ids;
        for (const std::string &lock : src->locks)
        {
            const auto it = lock_id_by_name_.find(lock);
            if (it != lock_id_by_name_.end() && !locks_[static_cast<std::size_t>(it->second)].is_spin &&
                !locks_[static_cast<std::size_t>(it->second)].is_semaphore)
            {
                task_mutex_ids.push_back(it->second);
            }
        }
        for (std::size_t span_idx = 0; span_idx < src->lock_spans.size(); ++span_idx)
        {
            const lower::LockSpanTrace &span = src->lock_spans[span_idx];
            if (!span.lock_place.is_valid() || span.lock_place.index() >= net.num_places())
            {
                continue;
            }
            const auto id_it = lock_id_by_name_.find(span.lock_name);
            if (id_it == lock_id_by_name_.end())
            {
                continue;
            }
            LockBinding binding;
            binding.lock = span.lock_name;
            binding.lock_id = id_it->second;
            binding.is_spin = span.is_spin || locks_[static_cast<std::size_t>(binding.lock_id)].is_spin;
            binding.is_semaphore =
                span.is_semaphore || locks_[static_cast<std::size_t>(binding.lock_id)].is_semaphore;
            binding.lock_place = span.lock_place;
            binding.request_places = span.request_places;
            binding.acquire_transitions = span.acquire_transitions;
            binding.hold_places = span.hold_places;

            if (!binding.is_spin && !binding.is_semaphore)
            {
                task_mutex_ids.push_back(binding.lock_id);
            }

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

        if (task.core >= 0 && !task_mutex_ids.empty())
        {
            const int cn = core_node(task.core);
            for (const int lid : task_mutex_ids)
            {
                uf.unite(cn, lock_node_base + lid);
            }
        }
        else if (task_mutex_ids.size() >= 2)
        {
            for (std::size_t k = 1; k < task_mutex_ids.size(); ++k)
            {
                uf.unite(lock_node_base + task_mutex_ids[0], lock_node_base + task_mutex_ids[k]);
            }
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

    for (const auto &[core, node] : core_to_node)
    {
        core_component_[core] = uf.find(node);
    }
    for (std::size_t lid = 0; lid < locks_.size(); ++lid)
    {
        locks_[lid].component = uf.find(lock_node_base + static_cast<int>(lid));
    }
}

LockTopology::MarkingState LockTopology::analyze_marking(std::span<const int> marking) const
{
    MarkingState state;
    const std::size_t task_count = tasks_.size();
    const std::size_t num_locks = locks_.size();
    state.supported.assign(task_count, false);
    state.at_entry.assign(task_count, false);
    state.token_place.assign(task_count, kInvalidPlace);
    state.unique_holder.assign(num_locks, -1);

    if (net_ == nullptr || marking.size() != net_->num_places())
    {
        return state;
    }

    for (std::size_t i = 0; i < task_count; ++i)
    {
        const TaskRecord &task = tasks_[i];
        int entry_max = 0;
        int entry_nonzero = 0;
        PlaceId first_entry_marked = kInvalidPlace;
        int non_entry_tokens = 0;
        PlaceId unique_non_entry = kInvalidPlace;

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
            if (contains_place(task.entry_places, p))
            {
                entry_max = std::max(entry_max, count);
                ++entry_nonzero;
                if (!first_entry_marked.is_valid())
                {
                    first_entry_marked = p;
                }
            }
            else
            {
                non_entry_tokens += count;
                if (non_entry_tokens == 1)
                {
                    unique_non_entry = p;
                }
            }
        }

        const int needed_entries = std::max<int>(1, static_cast<int>(task.entry_places.size()));
        if (non_entry_tokens == 0 && entry_nonzero == needed_entries && entry_max == 1)
        {
            state.supported[i] = true;
            state.at_entry[i] = true;
            state.token_place[i] = task.entry_place.is_valid() ? task.entry_place : first_entry_marked;
        }
        else if (non_entry_tokens == 1 && entry_nonzero < needed_entries && unique_non_entry.is_valid())
        {
            state.supported[i] = true;
            state.at_entry[i] = false;
            state.token_place[i] = unique_non_entry;
        }
    }

    // Track lock holder uniqueness in O(tasks * bindings) without string maps.
    // unique_holder[lid]: -1 = none, >= 0 = unique task index, -2 = ambiguous (>1 claimants).
    for (std::size_t i = 0; i < task_count; ++i)
    {
        if (!state.supported[i] || state.at_entry[i])
        {
            continue;
        }
        const PlaceId pos = state.token_place[i];
        for (const LockBinding &binding : tasks_[i].locks)
        {
            if (binding.lock_id < 0 || binding.is_semaphore || !contains_place(binding.hold_places, pos))
            {
                continue;
            }
            if (marking[binding.lock_place.index()] != 0)
            {
                continue;
            }
            int &holder = state.unique_holder[static_cast<std::size_t>(binding.lock_id)];
            if (holder == -1)
            {
                holder = static_cast<int>(i);
            }
            else if (holder != static_cast<int>(i))
            {
                holder = -2;
            }
        }
    }
    for (int &holder : state.unique_holder)
    {
        if (holder < 0)
        {
            holder = -1;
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
            if (binding.lock_id < 0 || binding.is_semaphore || !contains_place(binding.request_places, pos))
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
                state.free_requests.emplace_back(static_cast<int>(i), binding.lock_id);
            }
            else
            {
                state.blocked_requests.emplace_back(static_cast<int>(i), binding.lock_id);
            }
            break;
        }
    }

    return state;
}

std::optional<int> LockTopology::lock_ceiling(const std::string &lock) const
{
    const auto it = lock_id_by_name_.find(lock);
    if (it == lock_id_by_name_.end())
    {
        return std::nullopt;
    }
    return lock_ceiling(it->second);
}

std::optional<int> LockTopology::lock_ceiling(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return std::nullopt;
    }
    const LockInfo &info = locks_[static_cast<std::size_t>(lock_id)];
    if (info.is_spin || info.is_semaphore)
    {
        return std::nullopt;
    }
    return info.ceiling;
}

bool LockTopology::is_spin_lock(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return false;
    }
    return locks_[static_cast<std::size_t>(lock_id)].is_spin;
}

bool LockTopology::is_semaphore_lock(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return false;
    }
    return locks_[static_cast<std::size_t>(lock_id)].is_semaphore;
}

bool LockTopology::is_mutex_lock(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return false;
    }
    const LockInfo &info = locks_[static_cast<std::size_t>(lock_id)];
    return !info.is_spin && !info.is_semaphore;
}

int LockTopology::request_priority(int task_ordinal, int lock_id, PlaceId token_place) const noexcept
{
    if (net_ == nullptr || task_ordinal < 0 || static_cast<std::size_t>(task_ordinal) >= tasks_.size())
    {
        return 0;
    }
    const TaskRecord &task = tasks_[static_cast<std::size_t>(task_ordinal)];
    int prio = task.base_priority;
    for (const LockBinding &binding : task.locks)
    {
        if (binding.lock_id != lock_id)
        {
            continue;
        }
        for (const TransitionId acq : binding.acquire_transitions)
        {
            if (acq.is_valid() && acq.index() < net_->num_transitions() &&
                (!token_place.is_valid() || net_->pre_weight(token_place, acq) > 0))
            {
                prio = std::max(prio, net_->transition(acq).priority);
            }
        }
    }
    return prio;
}

bool LockTopology::lock_in_task_domain(int lock_id, int holder_task, int target_task,
                                       bool include_component) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size() || target_task < 0 ||
        static_cast<std::size_t>(target_task) >= tasks_.size())
    {
        return false;
    }
    const LockInfo &info = locks_[static_cast<std::size_t>(lock_id)];
    if (info.is_spin || info.is_semaphore || !info.ceiling.has_value())
    {
        return false;
    }
    const TaskRecord &target = tasks_[static_cast<std::size_t>(target_task)];
    if (holder_task >= 0 && static_cast<std::size_t>(holder_task) < tasks_.size() &&
        tasks_[static_cast<std::size_t>(holder_task)].core == target.core)
    {
        return true;
    }
    if (!include_component)
    {
        return false;
    }
    const auto it = core_component_.find(target.core);
    if (it == core_component_.end())
    {
        return false;
    }
    return info.component == it->second;
}

std::optional<int> LockTopology::system_ceiling_excluding(const MarkingState &state, int task) const
{
    std::optional<int> ceiling;
    for (std::size_t lid = 0; lid < state.unique_holder.size(); ++lid)
    {
        const int holder = state.unique_holder[lid];
        if (holder < 0 || holder == task)
        {
            continue;
        }
        const std::optional<int> c = lock_ceiling(static_cast<int>(lid));
        if (!c)
        {
            continue;
        }
        if (!ceiling || *c > *ceiling)
        {
            ceiling = *c;
        }
    }
    return ceiling;
}

std::optional<int> LockTopology::system_ceiling_excluding_for_task(const MarkingState &state, int task) const
{
    std::optional<int> ceiling;
    for (std::size_t lid = 0; lid < state.unique_holder.size(); ++lid)
    {
        const int holder = state.unique_holder[lid];
        if (holder < 0 || holder == task)
        {
            continue;
        }
        if (!lock_in_task_domain(static_cast<int>(lid), holder, task, /*include_component=*/true))
        {
            continue;
        }
        const std::optional<int> c = lock_ceiling(static_cast<int>(lid));
        if (c && (!ceiling || *c > *ceiling))
        {
            ceiling = *c;
        }
    }
    return ceiling;
}

std::optional<int> LockTopology::system_ceiling_for_task(const MarkingState &state, int task) const
{
    if (task < 0 || static_cast<std::size_t>(task) >= tasks_.size())
    {
        return std::nullopt;
    }
    // A 0-lock task can only preempt lock holders on its own core; a lock-using task
    // is also coupled to locks in its shared lock-core component (cross-core deadlock freedom).
    const bool uses_mutex = std::any_of(tasks_[static_cast<std::size_t>(task)].locks.begin(),
                                        tasks_[static_cast<std::size_t>(task)].locks.end(),
                                        [](const LockBinding &b) { return !b.is_spin && !b.is_semaphore; });
    std::optional<int> ceiling;
    for (std::size_t lid = 0; lid < state.unique_holder.size(); ++lid)
    {
        const int holder = state.unique_holder[lid];
        if (holder < 0)
        {
            continue;
        }
        if (!lock_in_task_domain(static_cast<int>(lid), holder, task, /*include_component=*/uses_mutex))
        {
            continue;
        }
        const std::optional<int> c = lock_ceiling(static_cast<int>(lid));
        if (c && (!ceiling || *c > *ceiling))
        {
            ceiling = *c;
        }
    }
    return ceiling;
}

std::optional<int> LockTopology::system_ceiling(const MarkingState &state) const
{
    std::optional<int> ceiling;
    for (std::size_t lid = 0; lid < state.unique_holder.size(); ++lid)
    {
        if (state.unique_holder[lid] < 0)
        {
            continue;
        }
        const std::optional<int> c = lock_ceiling(static_cast<int>(lid));
        if (!c)
        {
            continue;
        }
        if (!ceiling || *c > *ceiling)
        {
            ceiling = *c;
        }
    }
    return ceiling;
}

} // namespace ptpn::passes::ext
