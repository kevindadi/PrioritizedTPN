// ============================================================================
// Module: engine/arena.h
// Role:   Hash-consed `DiscreteLayoutTable` (interning markings, active sets,
//         and clock layouts into 32-bit IDs) and bump-allocated `ZoneArena`
//         slab storage for flattened DBM matrices inside `ZoneGraph`.
// ============================================================================

#ifndef PTPN_ENGINE_ARENA_H
#define PTPN_ENGINE_ARENA_H

#include <ankerl/unordered_dense.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "engine/state_class.h"

namespace ptpn::engine
{

/// Deduplicated discrete state-class payload (marking, active/suspended sets,
/// and clock variable layout) shared across ZoneGraph vertices.
struct DiscreteLayout
{
    std::vector<int> marking;
    TransitionSet struct_enabled;
    TransitionSet priority_enabled;
    TransitionSet suspended;
    TransitionSet recovery_pending;
    TransitionSet interrupted_running;
    std::uint8_t observer_phase = 0;
    std::vector<ClockVar> clock_vars;
    std::vector<int> exec_clock_of_transition;
    std::vector<int> susp_clock_of_transition;
    std::vector<int> release_clock_of_task;
    std::vector<int> laxity_clock_of_task;

    std::uint32_t marking_id = 0;
    std::uint32_t marking_active_id = 0;
    std::uint64_t layout_hash = 0;

    [[nodiscard]] int release_index(std::size_t task) const noexcept
    {
        return task < release_clock_of_task.size() ? release_clock_of_task[task] : -1;
    }

    [[nodiscard]] int laxity_index(std::size_t task) const noexcept
    {
        return task < laxity_clock_of_task.size() ? laxity_clock_of_task[task] : -1;
    }
};

/// Hash-consing table that interns markings, (marking, active) pairs, and full
/// DiscreteLayouts so ZoneGraph vertices store a compact 32-bit layout ID.
class DiscreteLayoutTable
{
  public:
    std::uint32_t intern(const StateClass &state);
    void clear();

    [[nodiscard]] const DiscreteLayout &get(std::uint32_t id) const noexcept
    {
        return layouts_[id];
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return layouts_.size();
    }

    [[nodiscard]] std::size_t memory_bytes() const noexcept;

  private:
    struct MarkingKeyEqual
    {
        bool operator()(const std::vector<int> *a, const std::vector<int> *b) const noexcept
        {
            return *a == *b;
        }
    };
    struct MarkingKeyHash
    {
        std::size_t operator()(const std::vector<int> *m) const noexcept;
    };

    struct MarkingActivePair
    {
        std::uint32_t marking_id = 0;
        const TransitionSet *active = nullptr;
        std::size_t hash = 0;

        bool operator==(const MarkingActivePair &other) const noexcept
        {
            return marking_id == other.marking_id && *active == *other.active;
        }
    };
    struct MarkingActivePairHash
    {
        std::size_t operator()(const MarkingActivePair &p) const noexcept
        {
            return p.hash;
        }
    };

    std::deque<std::vector<int>> markings_;
    ankerl::unordered_dense::map<const std::vector<int> *, std::uint32_t, MarkingKeyHash, MarkingKeyEqual>
        marking_to_id_;

    std::deque<TransitionSet> active_sets_;
    ankerl::unordered_dense::map<MarkingActivePair, std::uint32_t, MarkingActivePairHash> marking_active_to_id_;

    std::deque<DiscreteLayout> layouts_;
    ankerl::unordered_dense::map<std::uint64_t, std::vector<std::uint32_t>> layout_buckets_;
};

/// Bump-allocated slab arena storing flattened DBM integer matrices for ZoneGraph.
class ZoneArena
{
  public:
    static constexpr std::size_t kDefaultSlabInts = 262144;

    const int *allocate_copy(const int *data, std::size_t count);
    void clear();

    [[nodiscard]] std::size_t total_ints_allocated() const noexcept
    {
        return total_ints_;
    }

    [[nodiscard]] std::size_t slab_count() const noexcept
    {
        return slabs_.size();
    }

    [[nodiscard]] std::size_t memory_bytes() const noexcept;

  private:
    struct Slab
    {
        std::unique_ptr<int[]> data;
        std::size_t capacity = 0;
        std::size_t used = 0;
    };

    std::vector<Slab> slabs_;
    std::size_t total_ints_ = 0;
};

} // namespace ptpn::engine

#endif // PTPN_ENGINE_ARENA_H
