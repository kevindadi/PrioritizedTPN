// ============================================================================
// Module: passes/ext_schedulers/lock_topology.cpp
// Role:   Implements `LockTopology` static analysis (per-segment ceilings,
//         multi-core local vs global lock scoping, post-suspension CPU resume
//         identification) and runtime marking inspection (active job positions,
//         unique mutex holders, exhausted semaphores, free/blocked requests).
// Key Formal Invariants:
//   - Per-segment ceilings inspect ONLY `span.acquire_transitions` and CPU-bound
//     (`core >= 0`) transitions consuming `span.hold_places` (falling back to
//     `task.priority` if absent), avoiding ceiling inflation from unrelated
//     boosted segments outside the critical section.
//   - `analyze_marking` supports job overruns on multi-segment tasks (`<id>_idle`
//     guarantees `non_entry_tokens <= 1` even when a waiting next job sits in
//     `entry_places`) and queued multi-token entries (`entry_max >= 1`).
//   - Core-local locks (`!is_global`) are strictly isolated to `local_core` even
//     if their core shares a separate cross-core global lock with another core.
//   - Baker's single-core SRP ceiling (`system_ceiling_for_task`) incorporates
//     both held mutexes (excluding locks held by `task` itself) and exhausted
//     counting/binary semaphores (`marking[R] == 0 < mu_R == 1`). Multi-core
//     shared-resource SRP requires MSRP/MPCP and is rejected by `SrpRule`.
// ============================================================================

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
        const auto lp_it = trace.lock_places.find(name);
        if (lp_it != trace.lock_places.end() && lp_it->second.is_valid() && lp_it->second.index() < net.num_places())
        {
            info.lock_place = lp_it->second;
            if (!info.is_semaphore && net.place(lp_it->second).capacity > 1)
            {
                info.is_semaphore = true;
            }
        }
        locks_.push_back(std::move(info));
    }

    // Compute per-lock static priority ceilings for all non-spin locks (both binary
    // mutexes for PCP/SRP and counting/binary semaphores for Baker 1991 SRP).
    // Each lock's ceiling reflects ONLY the priorities of transitions that actually
    // acquire or execute while holding that lock (`acquire_transitions` and CPU-bound
    // transitions consuming `hold_places`), falling back to `t.priority` if no such
    // transition is present — never inflated by unrelated boosted segments outside
    // the lock's critical section.
    for (const lower::TaskTrace &t : trace.tasks)
    {
        auto update_ceiling = [&](int lid, int prio) {
            LockInfo &info = locks_[static_cast<std::size_t>(lid)];
            if (info.is_spin)
            {
                return;
            }
            if (!info.ceiling || prio > *info.ceiling)
            {
                info.ceiling = prio;
            }
        };

        std::set<int> covered_by_span;
        for (const lower::LockSpanTrace &span : t.lock_spans)
        {
            const auto it = lock_id_by_name_.find(span.lock_name);
            if (it == lock_id_by_name_.end())
            {
                continue;
            }
            const int lid = it->second;
            LockInfo &info = locks_[static_cast<std::size_t>(lid)];
            if (!info.lock_place.is_valid() && span.lock_place.is_valid() &&
                span.lock_place.index() < net.num_places())
            {
                info.lock_place = span.lock_place;
            }
            if (info.is_spin)
            {
                continue;
            }
            covered_by_span.insert(lid);

            std::optional<int> span_prio;
            for (const TransitionId acq : span.acquire_transitions)
            {
                if (acq.is_valid() && acq.index() < net.num_transitions() && net.transition(acq).core >= 0)
                {
                    const int tp = net.transition(acq).priority;
                    span_prio = span_prio ? std::max(*span_prio, tp) : tp;
                }
            }
            for (const TransitionId tid : t.all_transitions)
            {
                if (!tid.is_valid() || tid.index() >= net.num_transitions() || net.transition(tid).core < 0)
                {
                    continue;
                }
                bool consumes_hold = false;
                for (const PlaceId hp : span.hold_places)
                {
                    if (hp.is_valid() && net.pre_weight(hp, tid) > 0)
                    {
                        consumes_hold = true;
                        break;
                    }
                }
                if (consumes_hold)
                {
                    const int tp = net.transition(tid).priority;
                    span_prio = span_prio ? std::max(*span_prio, tp) : tp;
                }
            }
            update_ceiling(lid, span_prio.value_or(t.priority));
        }

        for (const std::string &lock : t.locks)
        {
            const auto it = lock_id_by_name_.find(lock);
            if (it == lock_id_by_name_.end() || covered_by_span.contains(it->second))
            {
                continue;
            }
            update_ceiling(it->second, t.priority);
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
            if (it != lock_id_by_name_.end())
            {
                if (task.core >= 0)
                {
                    locks_[static_cast<std::size_t>(it->second)].used_cores.insert(task.core);
                }
                if (!locks_[static_cast<std::size_t>(it->second)].is_spin &&
                    !locks_[static_cast<std::size_t>(it->second)].is_semaphore)
                {
                    task_mutex_ids.push_back(it->second);
                }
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

            if (task.core >= 0)
            {
                locks_[static_cast<std::size_t>(binding.lock_id)].used_cores.insert(task.core);
            }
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

        // Identify post-suspension CPU resume transitions: any CPU-bound transition
        // (`core >= 0`) consuming an internal place produced by one of `src`'s off-CPU
        // `suspend_transitions` (excluding `<id>_idle` and `entry_places`).
        std::set<PlaceId> post_suspend_places;
        for (const TransitionId st : src->suspend_transitions)
        {
            if (!st.is_valid() || st.index() >= net.num_transitions())
            {
                continue;
            }
            for (const petri::PlaceArc &arc : net.post_arcs(st))
            {
                if (!arc.place.is_valid())
                {
                    continue;
                }
                const bool is_internal =
                    !task.admitted_places.empty()
                        ? contains_place(task.admitted_places, arc.place)
                        : (contains_place(task.all_places, arc.place) && !contains_place(task.entry_places, arc.place));
                if (is_internal)
                {
                    post_suspend_places.insert(arc.place);
                }
            }
        }
        if (!post_suspend_places.empty())
        {
            for (const TransitionId tid : task.all_transitions)
            {
                if (!tid.is_valid() || tid.index() >= net.num_transitions() || net.transition(tid).core < 0)
                {
                    continue;
                }
                for (const PlaceId ps : post_suspend_places)
                {
                    if (net.pre_weight(ps, tid) > 0)
                    {
                        task.post_suspend_resume_transitions.push_back(tid);
                        break;
                    }
                }
            }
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
        locks_[lid].is_global = locks_[lid].used_cores.size() >= 2;
        locks_[lid].local_core =
            (locks_[lid].used_cores.size() == 1) ? *locks_[lid].used_cores.begin() : kControlCore;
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
    state.semaphore_exhausted.assign(num_locks, 0);

    if (net_ == nullptr || marking.size() != net_->num_places())
    {
        return state;
    }

    for (std::size_t i = 0; i < task_count; ++i)
    {
        const TaskRecord &task = tasks_[i];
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
        if (non_entry_tokens == 0 && entry_nonzero == needed_entries)
        {
            state.supported[i] = true;
            state.at_entry[i] = true;
            state.token_place[i] = task.entry_place.is_valid() ? task.entry_place : first_entry_marked;
        }
        // `<id>_idle` guarantees at most 1 active job inside `non_entry_places`, so a
        // waiting next job arriving in `entry_places` during a job overrun must NOT
        // invalidate `supported[i]` or discard the active job's lock ownership/requests.
        else if (non_entry_tokens == 1 && unique_non_entry.is_valid())
        {
            state.supported[i] = true;
            state.at_entry[i] = false;
            state.token_place[i] = unique_non_entry;
        }
    }

    // Track Baker (1991) semaphore exhaustion (`marking[R] == 0`, so `mu_R = 1 > v_R = 0`).
    for (std::size_t lid = 0; lid < num_locks; ++lid)
    {
        const LockInfo &info = locks_[lid];
        if (info.is_semaphore && !info.is_spin && info.lock_place.is_valid() &&
            info.lock_place.index() < marking.size() && marking[info.lock_place.index()] == 0)
        {
            state.semaphore_exhausted[lid] = 1;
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

std::optional<int> LockTopology::resource_ceiling(const std::string &lock) const
{
    const auto it = lock_id_by_name_.find(lock);
    if (it == lock_id_by_name_.end())
    {
        return std::nullopt;
    }
    return resource_ceiling(it->second);
}

std::optional<int> LockTopology::resource_ceiling(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return std::nullopt;
    }
    const LockInfo &info = locks_[static_cast<std::size_t>(lock_id)];
    if (info.is_spin)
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

bool LockTopology::is_global_lock(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return false;
    }
    return locks_[static_cast<std::size_t>(lock_id)].is_global;
}

int LockTopology::lock_local_core(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return kControlCore;
    }
    return locks_[static_cast<std::size_t>(lock_id)].local_core;
}

const std::set<int> &LockTopology::lock_cores(int lock_id) const noexcept
{
    static const std::set<int> kEmptyCores;
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return kEmptyCores;
    }
    return locks_[static_cast<std::size_t>(lock_id)].used_cores;
}

const std::string &LockTopology::lock_name(int lock_id) const noexcept
{
    static const std::string kEmptyName;
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return kEmptyName;
    }
    return locks_[static_cast<std::size_t>(lock_id)].name;
}

PlaceId LockTopology::lock_place(int lock_id) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return kInvalidPlace;
    }
    return locks_[static_cast<std::size_t>(lock_id)].lock_place;
}

int LockTopology::request_priority(int task_ordinal, int lock_id, PlaceId token_place) const noexcept
{
    if (net_ == nullptr || task_ordinal < 0 || static_cast<std::size_t>(task_ordinal) >= tasks_.size())
    {
        return 0;
    }
    const TaskRecord &task = tasks_[static_cast<std::size_t>(task_ordinal)];
    std::optional<int> prio;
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
                const int tp = net_->transition(acq).priority;
                prio = prio ? std::max(*prio, tp) : tp;
            }
        }
    }
    return prio.value_or(task.base_priority);
}

bool LockTopology::task_holds_lock(const MarkingState &state, int task, int lock_id) const noexcept
{
    if (task < 0 || static_cast<std::size_t>(task) >= tasks_.size() || lock_id < 0 ||
        static_cast<std::size_t>(lock_id) >= locks_.size())
    {
        return false;
    }
    const std::size_t ord = static_cast<std::size_t>(task);
    if (ord >= state.supported.size() || !state.supported[ord] || state.at_entry[ord])
    {
        return false;
    }
    const PlaceId pos = state.token_place[ord];
    for (const LockBinding &binding : tasks_[ord].locks)
    {
        if (binding.lock_id == lock_id && contains_place(binding.hold_places, pos))
        {
            return true;
        }
    }
    return false;
}

bool LockTopology::lock_in_task_domain(int lock_id, int holder_task, int target_task, bool include_component,
                                       bool allow_semaphore) const noexcept
{
    if (lock_id < 0 || static_cast<std::size_t>(lock_id) >= locks_.size() || target_task < 0 ||
        static_cast<std::size_t>(target_task) >= tasks_.size())
    {
        return false;
    }
    const LockInfo &info = locks_[static_cast<std::size_t>(lock_id)];
    if (info.is_spin || (!allow_semaphore && info.is_semaphore) || !info.ceiling.has_value())
    {
        return false;
    }
    const TaskRecord &target = tasks_[static_cast<std::size_t>(target_task)];

    // Core-local locks (`!is_global`) ONLY participate in ceiling/blocking for tasks
    // executing on that same core, even when the core shares a different global lock
    // with another core.
    if (!info.is_global)
    {
        if (info.local_core >= 0)
        {
            return target.core == info.local_core;
        }
        return holder_task >= 0 && static_cast<std::size_t>(holder_task) < tasks_.size() &&
               tasks_[static_cast<std::size_t>(holder_task)].core == target.core;
    }

    // Cross-core global locks (`is_global`) apply on the holder's core and, when
    // `include_component` is set (e.g. PCP cross-core AB-BA deadlock freedom),
    // across cores in the shared lock-core connected component.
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
    // Baker (1991) single-core SRP aggregates:
    //   1) Every held binary mutex in `task`'s core domain (excluding mutexes held by
    //      `task` itself, e.g. if resuming after suspension), AND
    //   2) Every exhausted counting/binary semaphore (`marking[R] == 0 < mu_R == 1`)
    //      in `task`'s core domain not currently held by `task`.
    // Note: Single-core SRP does NOT guarantee cross-core deadlock freedom when
    // mutexes/semaphores are shared across distinct cores (multi-core SRP requires
    // MSRP/MPCP); `SrpRule` rejects cross-core shared mutexes/semaphores at construction.
    const bool uses_res = std::any_of(tasks_[static_cast<std::size_t>(task)].locks.begin(),
                                      tasks_[static_cast<std::size_t>(task)].locks.end(),
                                      [](const LockBinding &b) { return !b.is_spin; });
    std::optional<int> ceiling;
    for (std::size_t lid = 0; lid < locks_.size(); ++lid)
    {
        const LockInfo &info = locks_[lid];
        if (info.is_spin || !info.ceiling.has_value())
        {
            continue;
        }
        if (info.is_semaphore)
        {
            if (lid >= state.semaphore_exhausted.size() || state.semaphore_exhausted[lid] == 0)
            {
                continue;
            }
            if (task_holds_lock(state, task, static_cast<int>(lid)))
            {
                continue;
            }
            if (!lock_in_task_domain(static_cast<int>(lid), /*holder_task=*/-1, task,
                                     /*include_component=*/uses_res, /*allow_semaphore=*/true))
            {
                continue;
            }
            if (!ceiling || *info.ceiling > *ceiling)
            {
                ceiling = *info.ceiling;
            }
            continue;
        }

        const int holder = lid < state.unique_holder.size() ? state.unique_holder[lid] : -1;
        if (holder < 0 || holder == task)
        {
            continue;
        }
        if (!lock_in_task_domain(static_cast<int>(lid), holder, task, /*include_component=*/uses_res,
                                 /*allow_semaphore=*/false))
        {
            continue;
        }
        if (!ceiling || *info.ceiling > *ceiling)
        {
            ceiling = *info.ceiling;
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
