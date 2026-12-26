#ifndef PTPN_PASSES_EXT_SCHEDULERS_PIP_PCP_SRP_H
#define PTPN_PASSES_EXT_SCHEDULERS_PIP_PCP_SRP_H

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "passes/ext_schedulers/lock_topology.h"

namespace ptpn::passes::ext
{

/// Priority Inheritance Protocol (PIP) scheduling rule.
/// Boosts a lock holder's effective priority transitively to the highest priority
/// among tasks currently blocked waiting on that lock.
class PipRule final : public engine::ISchedulerRule
{
  public:
    PipRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    bool admissible(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::Resume;
    }
    bool supports_completion_observation() const override
    {
        return true;
    }

  private:
    const std::vector<int> &inherited_priorities(const petri::Net &net, std::span<const int> marking) const;

    LockTopology index_;
    mutable const petri::Net *cached_net_ = nullptr;
    mutable petri::Marking cached_marking_;
    mutable std::vector<int> cached_inherited_;
    mutable bool cache_valid_ = false;
};

/// Priority Ceiling Protocol (PCP) scheduling rule.
/// Gates lock acquisition against the system ceiling of locks held by other tasks
/// and applies priority inheritance to ceiling-blocking holders.
class PcpRule final : public engine::ISchedulerRule
{
  public:
    PcpRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    bool admissible(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::Resume;
    }
    bool supports_completion_observation() const override
    {
        return true;
    }

    [[nodiscard]] std::optional<int> lock_ceiling(const std::string &lock) const;

  private:
    struct DynamicState
    {
        std::vector<int> effective;
        std::vector<int> inherited;
        LockTopology::MarkingState layout;
    };

    const DynamicState &dynamic_state(const petri::Net &net, std::span<const int> marking) const;

    LockTopology index_;
    mutable const petri::Net *cached_net_ = nullptr;
    mutable petri::Marking cached_marking_;
    mutable DynamicState cached_dynamic_;
    mutable bool cache_valid_ = false;
};

/// Stack Resource Policy (SRP) scheduling rule.
/// Admits a job/transition onto a core only when its base priority exceeds the
/// current system ceiling of all held locks.
class SrpRule final : public engine::ISchedulerRule
{
  public:
    SrpRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    bool admissible(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::Resume;
    }
    bool supports_completion_observation() const override
    {
        return true;
    }

    [[nodiscard]] std::optional<int> lock_ceiling(const std::string &lock) const;

  private:
    const LockTopology::MarkingState &dynamic_state(const petri::Net &net, std::span<const int> marking) const;

    LockTopology index_;
    mutable const petri::Net *cached_net_ = nullptr;
    mutable petri::Marking cached_marking_;
    mutable LockTopology::MarkingState cached_layout_;
    mutable bool cache_valid_ = false;
};

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_PIP_PCP_SRP_H
