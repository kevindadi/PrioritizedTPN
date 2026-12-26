// ============================================================================
// Module: passes/ext_schedulers/lock_topology.h
// Role:   Semantic lock-ownership, ceiling, multi-core scoping, and marking-
//         analysis index (`LockTopology`) derived purely from `LoweringTrace`
//         without assuming positional task-chain indices. Shared by `PipRule`,
//         `PcpRule`, and `SrpRule`.
// Key Formal Invariants:
//   - Static ceilings are computed per lock from the maximum priority of
//     transitions that actually acquire or execute while holding that lock
//     (`acquire_transitions` and `core >= 0` transitions consuming `hold_places`),
//     not from unrelated boosted segments outside the critical section.
//   - Counting and binary semaphores receive static ceilings (`resource_ceiling`)
//     for Baker (1991) SRP (`marking[R] == 0` under unit acquires `mu_R == 1`),
//     while remaining excluded from single-owner mutex protocols (`PipRule`,
//     `PcpRule`, `lock_ceiling`).
//   - Multi-core scoping separates core-local locks (`!is_global`: strictly scoped
//     to `local_core`) from cross-core global locks (`is_global`: coupled across
//     their connected core/lock component), preventing unrelated core-local
//     mutexes from leaking across cores that share a different global lock.
//   - `analyze_marking` remains sound across periodic job overruns because
//     `<id>_idle` bounds admitted tokens to `<= 1` even when a waiting next job
//     occupies `entry_places`.
// ============================================================================

#ifndef PTPN_PASSES_EXT_SCHEDULERS_LOCK_TOPOLOGY_H
#define PTPN_PASSES_EXT_SCHEDULERS_LOCK_TOPOLOGY_H

#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/ids.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes::ext
{

/// Semantic lock-ownership, resource-ceiling, and request topology derived from
/// `LoweringTrace` without assuming any positional `TaskChainLayout` indices.
class LockTopology
{
  public:
    struct LockBinding
    {
        std::string lock;
        int lock_id = -1;
        bool is_spin = false;
        bool is_semaphore = false;
        PlaceId lock_place = kInvalidPlace;
        std::vector<PlaceId> request_places;
        std::vector<TransitionId> acquire_transitions;
        std::vector<PlaceId> hold_places;
    };

    struct TaskRecord
    {
        std::string name;
        int core = kControlCore;
        int base_priority = 0;
        PlaceId entry_place = kInvalidPlace;
        std::vector<PlaceId> entry_places;
        std::vector<PlaceId> admitted_places;
        std::vector<PlaceId> all_places;
        std::vector<TransitionId> all_transitions;
        /// CPU-bound transitions (`core >= 0`) consuming a post-suspension internal
        /// place produced by one of the task's off-CPU `suspend_transitions`.
        std::vector<TransitionId> post_suspend_resume_transitions;
        std::vector<LockBinding> locks;
    };

    struct MarkingState
    {
        std::vector<bool> supported;
        std::vector<bool> at_entry;
        std::vector<PlaceId> token_place;
        /// Indexed by dense `lock_id` (sorted lexicographically by lock name); `-1` if no unique mutex holder.
        std::vector<int> unique_holder;
        /// Indexed by dense `lock_id`; `1` iff `lock_id` is a semaphore with `marking[lock_place] == 0`.
        std::vector<char> semaphore_exhausted;
        /// Pairs `(task_ordinal, lock_id)` for currently blocked mutex acquire requests.
        std::vector<std::pair<int, int>> blocked_requests;
        /// Pairs `(task_ordinal, lock_id)` for structurally enabled (free) mutex acquire requests.
        std::vector<std::pair<int, int>> free_requests;
    };

    /// Builds static lock-ceiling, multi-core scoping, post-suspension resume, and
    /// transition-ownership indices from `net` and `trace`.
    void build(const petri::Net &net, const lower::LoweringTrace &trace);

    [[nodiscard]] bool built_for(const petri::Net &net) const noexcept
    {
        return net_ == &net;
    }

    /// Inspects `marking` to identify active task positions, unique mutex holders,
    /// exhausted semaphores, free mutex requests, and blocked mutex requests.
    [[nodiscard]] MarkingState analyze_marking(std::span<const int> marking) const;

    /// Returns the static priority ceiling of a binary mutex (`std::nullopt` for spinlocks and semaphores).
    [[nodiscard]] std::optional<int> lock_ceiling(const std::string &lock) const;
    [[nodiscard]] std::optional<int> lock_ceiling(int lock_id) const noexcept;

    /// Returns the static priority ceiling of any non-spin resource (mutex OR semaphore), used by SRP.
    [[nodiscard]] std::optional<int> resource_ceiling(const std::string &lock) const;
    [[nodiscard]] std::optional<int> resource_ceiling(int lock_id) const noexcept;

    [[nodiscard]] bool is_spin_lock(int lock_id) const noexcept;
    [[nodiscard]] bool is_semaphore_lock(int lock_id) const noexcept;
    [[nodiscard]] bool is_mutex_lock(int lock_id) const noexcept;
    /// Returns true iff `lock_id` is accessed by tasks on `>= 2` distinct real cores.
    [[nodiscard]] bool is_global_lock(int lock_id) const noexcept;
    /// Returns the single core owning a core-local lock, or `kControlCore` if global/unassigned.
    [[nodiscard]] int lock_local_core(int lock_id) const noexcept;
    /// Returns the set of distinct real cores whose tasks access `lock_id`.
    [[nodiscard]] const std::set<int> &lock_cores(int lock_id) const noexcept;
    [[nodiscard]] const std::string &lock_name(int lock_id) const noexcept;
    [[nodiscard]] PlaceId lock_place(int lock_id) const noexcept;

    /// Returns the actual static priority of `task_ordinal`'s acquire transition for
    /// `lock_id` at `token_place` (honoring downward segment priority overrides,
    /// falling back to `task.base_priority` only if no matching acquire transition exists).
    [[nodiscard]] int request_priority(int task_ordinal, int lock_id, PlaceId token_place) const noexcept;

    /// Returns true iff `task` currently holds `lock_id` (mutex or semaphore) in `state`.
    [[nodiscard]] bool task_holds_lock(const MarkingState &state, int task, int lock_id) const noexcept;

    /// Determines whether `lock_id` participates in ceiling/blocking for `target_task`:
    /// - Core-local locks (`!is_global`) ONLY apply to tasks on `local_core`.
    /// - Cross-core global locks (`is_global`) apply on the holder's core and, when
    ///   `include_component` is true, across cores in the lock's connected component.
    [[nodiscard]] bool lock_in_task_domain(int lock_id, int holder_task, int target_task, bool include_component,
                                           bool allow_semaphore = false) const noexcept;

    [[nodiscard]] std::optional<int> system_ceiling_excluding(const MarkingState &state, int task) const;
    [[nodiscard]] std::optional<int> system_ceiling_excluding_for_task(const MarkingState &state, int task) const;
    /// Computes Baker's SRP system ceiling for `task`, aggregating held mutexes
    /// (excluding locks held by `task` itself) and exhausted semaphores (`v_R == 0`)
    /// in `task`'s domain.
    [[nodiscard]] std::optional<int> system_ceiling_for_task(const MarkingState &state, int task) const;
    [[nodiscard]] std::optional<int> system_ceiling(const MarkingState &state) const;

    [[nodiscard]] std::size_t lock_count() const noexcept
    {
        return locks_.size();
    }

    [[nodiscard]] const std::vector<TaskRecord> &tasks() const noexcept
    {
        return tasks_;
    }

    [[nodiscard]] const std::vector<int> &task_of_transition() const noexcept
    {
        return task_of_transition_;
    }

    [[nodiscard]] const std::unordered_map<std::size_t, std::pair<int, std::size_t>> &acquire_transitions()
        const noexcept
    {
        return acquire_transitions_;
    }

    [[nodiscard]] const petri::Net *net() const noexcept
    {
        return net_;
    }

  private:
    struct LockInfo
    {
        std::string name;
        bool is_spin = false;
        bool is_semaphore = false;
        PlaceId lock_place = kInvalidPlace;
        std::optional<int> ceiling;
        int component = -1;
        bool is_global = false;
        int local_core = kControlCore;
        std::set<int> used_cores;
    };

    const petri::Net *net_ = nullptr;
    std::vector<TaskRecord> tasks_;
    std::vector<int> task_of_transition_;
    std::unordered_map<std::size_t, std::pair<int, std::size_t>> acquire_transitions_;
    std::vector<LockInfo> locks_;
    std::map<std::string, int> lock_id_by_name_;
    std::unordered_map<int, int> core_component_;
};

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_LOCK_TOPOLOGY_H
