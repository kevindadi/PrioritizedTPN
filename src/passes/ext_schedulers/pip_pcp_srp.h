// ============================================================================
// Module: passes/ext_schedulers/pip_pcp_srp.h
// Role:   Real-time resource-access protocol rules (`PipRule`, `PcpRule`,
//         `SrpRule`) implementing Priority Inheritance Protocol, Priority
//         Ceiling Protocol, and Baker (1991) Stack Resource Policy over
//         `LockTopology` and `engine::ISchedulerRule`.
// Key Formal Semantics & Scope:
//   - `PipRule`: transitive priority inheritance across blocked binary mutex
//     wait-for chains using actual acquire-transition priorities (honoring
//     downward per-segment priority overrides).
//   - `PcpRule`: system-ceiling admission gating on mutex acquisition using
//     active dynamic priority `max(tr.priority, inherited[task])`, with
//     ceiling-blocking inheritance propagated to EVERY blocking lock holder
//     (`held_ceiling >= waiter_prio`). Core-local mutexes stay isolated per
//     core; cross-core global mutexes participate across their component.
//   - `SrpRule`: Baker (1991) single-core / partitioned multi-core SRP over
//     binary mutexes AND counting/binary semaphores (dynamic ceiling active
//     when `marking[R] == 0 < mu_R == 1`), gating both job-entry transitions
//     and post-suspension CPU resume transitions while leaving off-CPU
//     `suspend` transitions (`core < 0`) unblocked and honoring monotone
//     `AdmissionStatus` admission checks.
//     Multi-core SRP with cross-core shared mutexes/semaphores or SMT cores
//     (`cores_per_cpu > 1`) is rejected with `UnsupportedClassError` (exact
//     multi-core extension requires MSRP / MPCP).
// ============================================================================

#ifndef PTPN_PASSES_EXT_SCHEDULERS_PIP_PCP_SRP_H
#define PTPN_PASSES_EXT_SCHEDULERS_PIP_PCP_SRP_H

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "passes/ext_schedulers/lock_topology.h"

namespace ptpn::passes::ext
{

/// Priority Inheritance Protocol (PIP) scheduling rule.
/// Boosts a binary-mutex holder's effective priority transitively to the highest
/// priority among tasks currently blocked waiting on that mutex.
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
/// Gates binary-mutex acquisition against the system ceiling of locks held by
/// other tasks using active dynamic priority `max(tr.priority, inherited[task])`
/// and propagates priority inheritance to every ceiling-blocking holder
/// (`held_ceiling >= waiter_prio`).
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

/// Baker (1991) Stack Resource Policy (SRP) scheduling rule.
/// Admits a job entry or post-suspension CPU resume transition onto a single-
/// threaded core (`cores_per_cpu == 1`) only when its priority strictly exceeds
/// the current system ceiling of held mutexes and exhausted semaphores on that
/// core. Rejects cross-core shared mutexes/semaphores and `cores_per_cpu > 1`
/// (which require MSRP/MPCP).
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

    /// Returns the SRP static ceiling for a binary mutex or semaphore.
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
