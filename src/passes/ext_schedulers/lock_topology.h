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
        PlaceId lock_place = kInvalidPlace;
        std::vector<PlaceId> request_places;
        std::vector<TransitionId> acquire_transitions;
        std::vector<PlaceId> hold_places;
    };

    struct TaskRecord
    {
        std::string name;
        int base_priority = 0;
        PlaceId entry_place = kInvalidPlace;
        std::vector<PlaceId> all_places;
        std::vector<TransitionId> all_transitions;
        std::vector<LockBinding> locks;
    };

    struct MarkingState
    {
        std::vector<bool> supported;
        std::vector<PlaceId> token_place;
        std::map<std::string, int> unique_holder;
        std::vector<std::pair<int, std::string>> blocked_requests;
        std::vector<std::pair<int, std::string>> free_requests;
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
    [[nodiscard]] std::optional<int> system_ceiling_excluding(const MarkingState &state, int task) const;
    [[nodiscard]] std::optional<int> system_ceiling(const MarkingState &state) const;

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
    const petri::Net *net_ = nullptr;
    std::vector<TaskRecord> tasks_;
    std::vector<int> task_of_transition_;
    std::unordered_map<std::size_t, std::pair<int, std::size_t>> acquire_transitions_;
    std::map<std::string, int> lock_ceilings_;
};

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_LOCK_TOPOLOGY_H
