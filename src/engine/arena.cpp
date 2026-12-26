// ============================================================================
// Module: engine/arena.cpp
// Role:   Implements `DiscreteLayoutTable` hash-consing (including
//         `observer_phase`, `interrupted_running`, `recovery_pending`, and
//         clock-layout vectors) and `ZoneArena` slab allocation.
// ============================================================================

#include "engine/arena.h"

#include <cstring>

namespace ptpn::engine
{

namespace
{

std::uint64_t mix64(std::uint64_t h, std::uint64_t v) noexcept
{
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

std::uint64_t hash_ints(const std::vector<int> &v) noexcept
{
    const std::uint64_t h = ankerl::unordered_dense::detail::wyhash::hash(v.data(), v.size() * sizeof(int));
    return mix64(h, v.size());
}

std::uint64_t hash_sizes(const std::vector<std::size_t> &v) noexcept
{
    const std::uint64_t h = ankerl::unordered_dense::detail::wyhash::hash(v.data(), v.size() * sizeof(std::size_t));
    return mix64(h, v.size());
}

std::uint64_t hash_layout_fields(const StateClass &s) noexcept
{
    std::uint64_t h = hash_ints(s.marking);
    h = mix64(h, hash_sizes(s.struct_enabled));
    h = mix64(h, hash_sizes(s.priority_enabled));
    h = mix64(h, hash_sizes(s.suspended));
    h = mix64(h, hash_sizes(s.recovery_pending));
    h = mix64(h, hash_sizes(s.interrupted_running));
    h = mix64(h, s.clock_vars.size());
    for (const ClockVar &var : s.clock_vars)
    {
        h = mix64(h, static_cast<std::uint64_t>(var.kind));
        h = mix64(h, var.transition);
        h = mix64(h, var.task);
    }
    h = mix64(h, hash_ints(s.exec_clock_of_transition));
    h = mix64(h, hash_ints(s.susp_clock_of_transition));
    h = mix64(h, hash_ints(s.release_clock_of_task));
    h = mix64(h, hash_ints(s.laxity_clock_of_task));
    h = mix64(h, static_cast<std::uint64_t>(s.observer_phase));
    return h;
}

bool layout_matches(const DiscreteLayout &layout, const StateClass &state) noexcept
{
    return layout.marking == state.marking && layout.struct_enabled == state.struct_enabled &&
           layout.priority_enabled == state.priority_enabled && layout.suspended == state.suspended &&
           layout.recovery_pending == state.recovery_pending &&
           layout.interrupted_running == state.interrupted_running &&
           layout.observer_phase == state.observer_phase &&
           layout.clock_vars == state.clock_vars && layout.exec_clock_of_transition == state.exec_clock_of_transition &&
           layout.susp_clock_of_transition == state.susp_clock_of_transition &&
           layout.release_clock_of_task == state.release_clock_of_task &&
           layout.laxity_clock_of_task == state.laxity_clock_of_task;
}

} // namespace

std::size_t DiscreteLayoutTable::MarkingKeyHash::operator()(const std::vector<int> *m) const noexcept
{
    return hash_ints(*m);
}

std::uint32_t DiscreteLayoutTable::intern(const StateClass &state)
{
    const std::uint64_t h = hash_layout_fields(state);
    const auto bucket_it = layout_buckets_.find(h);
    if (bucket_it != layout_buckets_.end())
    {
        for (const std::uint32_t existing_id : bucket_it->second)
        {
            if (layout_matches(layouts_[existing_id], state))
            {
                return existing_id;
            }
        }
    }

    std::uint32_t marking_id = 0;
    if (const auto m_it = marking_to_id_.find(&state.marking); m_it != marking_to_id_.end())
    {
        marking_id = m_it->second;
    }
    else
    {
        marking_id = static_cast<std::uint32_t>(markings_.size());
        markings_.push_back(state.marking);
        marking_to_id_.emplace(&markings_.back(), marking_id);
    }

    std::uint32_t marking_active_id = 0;
    const std::size_t ma_hash = mix64(marking_id, hash_sizes(state.priority_enabled));
    const MarkingActivePair probe{marking_id, &state.priority_enabled, ma_hash};
    if (const auto ma_it = marking_active_to_id_.find(probe); ma_it != marking_active_to_id_.end())
    {
        marking_active_id = ma_it->second;
    }
    else
    {
        marking_active_id = static_cast<std::uint32_t>(active_sets_.size());
        active_sets_.push_back(state.priority_enabled);
        marking_active_to_id_.emplace(MarkingActivePair{marking_id, &active_sets_.back(), ma_hash}, marking_active_id);
    }

    const std::uint32_t new_id = static_cast<std::uint32_t>(layouts_.size());
    DiscreteLayout entry;
    entry.marking = state.marking;
    entry.struct_enabled = state.struct_enabled;
    entry.priority_enabled = state.priority_enabled;
    entry.suspended = state.suspended;
    entry.recovery_pending = state.recovery_pending;
    entry.interrupted_running = state.interrupted_running;
    entry.observer_phase = state.observer_phase;
    entry.clock_vars = state.clock_vars;
    entry.exec_clock_of_transition = state.exec_clock_of_transition;
    entry.susp_clock_of_transition = state.susp_clock_of_transition;
    entry.release_clock_of_task = state.release_clock_of_task;
    entry.laxity_clock_of_task = state.laxity_clock_of_task;
    entry.marking_id = marking_id;
    entry.marking_active_id = marking_active_id;
    entry.layout_hash = h;

    layouts_.push_back(std::move(entry));
    layout_buckets_[h].push_back(new_id);
    return new_id;
}

void DiscreteLayoutTable::clear()
{
    markings_.clear();
    marking_to_id_.clear();
    active_sets_.clear();
    marking_active_to_id_.clear();
    layouts_.clear();
    layout_buckets_.clear();
}

std::size_t DiscreteLayoutTable::memory_bytes() const noexcept
{
    std::size_t bytes = 0;
    for (const auto &m : markings_)
    {
        bytes += sizeof(m) + m.capacity() * sizeof(int);
    }
    for (const auto &s : active_sets_)
    {
        bytes += sizeof(s) + s.capacity() * sizeof(std::size_t);
    }
    for (const auto &l : layouts_)
    {
        bytes += sizeof(l) + l.marking.capacity() * sizeof(int) +
                 (l.struct_enabled.capacity() + l.priority_enabled.capacity() + l.suspended.capacity() +
                  l.recovery_pending.capacity() + l.interrupted_running.capacity()) *
                     sizeof(std::size_t) +
                 l.clock_vars.capacity() * sizeof(ClockVar) +
                 (l.exec_clock_of_transition.capacity() + l.susp_clock_of_transition.capacity() +
                  l.release_clock_of_task.capacity() + l.laxity_clock_of_task.capacity()) *
                     sizeof(int);
    }
    bytes += marking_to_id_.size() * (sizeof(const std::vector<int> *) + sizeof(std::uint32_t));
    bytes += marking_active_to_id_.size() * (sizeof(MarkingActivePair) + sizeof(std::uint32_t));
    for (const auto &[hash, vec] : layout_buckets_)
    {
        (void)hash;
        bytes += sizeof(std::uint64_t) + sizeof(vec) + vec.capacity() * sizeof(std::uint32_t);
    }
    return bytes;
}

const int *ZoneArena::allocate_copy(const int *data, std::size_t count)
{
    if (count == 0 || data == nullptr)
    {
        return nullptr;
    }
    if (slabs_.empty() || slabs_.back().used + count > slabs_.back().capacity)
    {
        const std::size_t cap = count > kDefaultSlabInts ? count : kDefaultSlabInts;
        Slab slab;
        slab.data = std::make_unique<int[]>(cap);
        slab.capacity = cap;
        slab.used = 0;
        slabs_.push_back(std::move(slab));
    }
    Slab &current = slabs_.back();
    int *dst = current.data.get() + current.used;
    std::memcpy(dst, data, count * sizeof(int));
    current.used += count;
    total_ints_ += count;
    return dst;
}

void ZoneArena::clear()
{
    slabs_.clear();
    total_ints_ = 0;
}

std::size_t ZoneArena::memory_bytes() const noexcept
{
    return total_ints_ * sizeof(int) + slabs_.size() * sizeof(Slab);
}

} // namespace ptpn::engine
