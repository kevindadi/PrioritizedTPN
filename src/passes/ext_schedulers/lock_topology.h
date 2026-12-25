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

// Semantic lock-ownership and request topology derived from LoweringTrace
// without assuming any positional TaskChainLayout indices.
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
        std::vector<LockBinding> locks;
    };

    struct MarkingState
    {
        std::vector<bool> supported;
        std::vector<bool> at_entry;
        std::vector<PlaceId> token_place;
        // Indexed by dense lock_id (sorted lexicographically by lock name); -1 if no unique holder.
        std::vector<int> unique_holder;
        // (task_ordinal, lock_id)
        std::vector<std::pair<int, int>> blocked_requests;
        std::vector<std::pair<int, int>> free_requests;
    };

    /// Builds static lock-ceiling and transition-ownership indices from `trace`.
    void build(const petri::Net &net, const lower::LoweringTrace &trace);

    [[nodiscard]] bool built_for(const petri::Net &net) const noexcept
    {
        return net_ == &net;
    }

    /// Inspects `marking` to identify active task positions, unique lock holders,
    /// free lock requests, and blocked lock requests.
    [[nodiscard]] MarkingState analyze_marking(std::span<const int> marking) const;

    [[nodiscard]] std::optional<int> lock_ceiling(const std::string &lock) const;
    [[nodiscard]] std::optional<int> lock_ceiling(int lock_id) const noexcept;
    [[nodiscard]] bool is_spin_lock(int lock_id) const noexcept;
    [[nodiscard]] bool is_semaphore_lock(int lock_id) const noexcept;
    [[nodiscard]] bool is_mutex_lock(int lock_id) const noexcept;
    [[nodiscard]] int request_priority(int task_ordinal, int lock_id, PlaceId token_place) const noexcept;
    [[nodiscard]] bool lock_in_task_domain(int lock_id, int holder_task, int target_task,
                                           bool include_component) const noexcept;
    [[nodiscard]] std::optional<int> system_ceiling_excluding(const MarkingState &state, int task) const;
    [[nodiscard]] std::optional<int> system_ceiling_excluding_for_task(const MarkingState &state, int task) const;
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
        std::optional<int> ceiling;
        int component = -1;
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
