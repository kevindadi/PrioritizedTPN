#ifndef ANALYSIS_REACHABILITY_STATE_ARENA_H
#define ANALYSIS_REACHABILITY_STATE_ARENA_H

#include <ankerl/unordered_dense.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "analysis/reachability/state_class.h"

namespace state_class {

// Shared discrete control configuration and precomputed clock layout for a
// symbolic state class. Stored once per distinct configuration in
// DiscreteLayoutTable so thousands of timing-zone variants share zero copies.
struct DiscreteLayout {
  std::vector<int> marking;
  TransitionSet struct_enabled;
  TransitionSet priority_enabled;
  TransitionSet suspended;
  std::vector<ClockVar> clock_vars;
  std::vector<int> exec_clock_of_transition;
  std::vector<int> susp_clock_of_transition;
  std::vector<int> release_clock_of_task;
  std::vector<int> laxity_clock_of_task;

  uint32_t marking_id = 0;
  uint32_t marking_active_id = 0;
  uint64_t layout_hash = 0;

  [[nodiscard]] int release_index(size_t task) const noexcept {
    return task < release_clock_of_task.size() ? release_clock_of_task[task] : -1;
  }

  [[nodiscard]] int laxity_index(size_t task) const noexcept {
    return task < laxity_clock_of_task.size() ? laxity_clock_of_task[task] : -1;
  }
};

// Pointer-stable interning table for markings, (marking, active_set) pairs,
// and full DiscreteLayouts.
class DiscreteLayoutTable {
 public:
  uint32_t intern(const StateClass& state);
  void clear();

  [[nodiscard]] const DiscreteLayout& get(uint32_t id) const noexcept {
    return layouts_[id];
  }

  [[nodiscard]] size_t size() const noexcept {
    return layouts_.size();
  }

 private:
  struct MarkingKeyEqual {
    bool operator()(const std::vector<int>* a, const std::vector<int>* b) const noexcept {
      return *a == *b;
    }
  };
  struct MarkingKeyHash {
    size_t operator()(const std::vector<int>* m) const noexcept;
  };

  struct MarkingActivePair {
    uint32_t marking_id = 0;
    const TransitionSet* active = nullptr;
    size_t hash = 0;

    bool operator==(const MarkingActivePair& other) const noexcept {
      return marking_id == other.marking_id && *active == *other.active;
    }
  };
  struct MarkingActivePairHash {
    size_t operator()(const MarkingActivePair& p) const noexcept {
      return p.hash;
    }
  };

  std::deque<std::vector<int>> markings_;
  ankerl::unordered_dense::map<const std::vector<int>*, uint32_t, MarkingKeyHash, MarkingKeyEqual>
      marking_to_id_;

  std::deque<TransitionSet> active_sets_;
  ankerl::unordered_dense::map<MarkingActivePair, uint32_t, MarkingActivePairHash>
      marking_active_to_id_;

  std::deque<DiscreteLayout> layouts_;
  ankerl::unordered_dense::map<uint64_t, std::vector<uint32_t>> layout_buckets_;
};

// Monotonic slab allocator for canonical DBM int32 matrices. Eliminates
// per-state std::vector heap allocations while preserving raw pointer stability.
class ZoneArena {
 public:
  static constexpr size_t kDefaultSlabInts = 262144;  // 1 MB per slab (int32_t)

  const int* allocate_copy(const int* data, size_t count);
  void clear();

  [[nodiscard]] size_t total_ints_allocated() const noexcept {
    return total_ints_;
  }

  [[nodiscard]] size_t slab_count() const noexcept {
    return slabs_.size();
  }

 private:
  struct Slab {
    std::unique_ptr<int[]> data;
    size_t capacity = 0;
    size_t used = 0;
  };

  std::vector<Slab> slabs_;
  size_t total_ints_ = 0;
};

}  // namespace state_class

#endif  // ANALYSIS_REACHABILITY_STATE_ARENA_H
