// ============================================================================
// Module: engine/semantics.h
// Role:   Abstract scheduling / firing-rule interface (`ISchedulerRule`),
//         intrinsic static-priority P-TPN rule (`DefaultPtpnRule`), symbolic
//         FIFO admission classification (`AdmissionStatus`), and core-parallel
//         priority branching (`priority_branches`, `combine_core_choices`).
// Invariants:
//   - Per-core job-clock queries (`uses_release_clocks_on_core`,
//     `uses_laxity_clocks_on_core`) default to the global flags for backwards
//     compatibility and are overridden by heterogeneous/overlay rules so
//     fixed-priority cores and ISRs never allocate unbounded job clocks.
//   - `priority_branches` enforces:
//       1) Non-suspendable Core-Lock Law (`T_NS`) & `NonPreemptive` stickiness,
//       2) Structured per-span multicore SpinLock busy-occupancy without
//          double-counting ISRs or hijacking higher-priority running tasks,
//       3) Exact monotone four-bucket `TieMode::Fifo` cutoff branching.
// ============================================================================

#ifndef PTPN_ENGINE_SEMANTICS_H
#define PTPN_ENGINE_SEMANTICS_H

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "engine/state_class.h"
#include "model/ptpn/net.h"

namespace ptpn::engine
{

enum class PreemptionMode
{
    Resume,        // Freeze execution clock on preemption; resume from frozen value
    Restart,       // Structural restart encoding
    NonPreemptive, // No preemption
};

/// Symbolic job-admission classification used by `TieMode::Fifo` cutoff
/// tie-breaking. Distinguishes definite admission (token past entry or
/// `min_Z h_t > 0`) from mixed zones (`min_Z h_t == 0 < max_Z h_t`) so branch
/// enumeration stays sound and monotone under zone inclusion (`Z1 <= Z2`).
enum class AdmissionStatus
{
    NotAdmitted,        // Token at entry and h_t == 0 across the entire source zone
    PossiblyAdmitted,   // Mixed source zone containing both h_t == 0 and h_t > 0 valuations
    DefinitelyAdmitted, // Token past entry, or h_t > 0 across the entire source zone
};

struct BranchConstraint
{
    std::size_t left_task = 0;
    std::size_t right_task = 0;
    int bound = 0;
    ClockKind domain = ClockKind::Release;

    bool operator==(const BranchConstraint &other) const noexcept = default;
};

struct PolicyBranch
{
    TransitionSet active;
    std::vector<BranchConstraint> constraints;

    bool operator==(const PolicyBranch &other) const noexcept = default;
};

struct CoreChoice
{
    TransitionSet active;
    std::vector<BranchConstraint> constraints;
};

struct PolicyContext
{
    const petri::Net &net;
    const StateClass *state = nullptr;
    const TransitionSet *running = nullptr;
    std::span<const JobClockProbe> probes{};
    const StateClass *source_state = nullptr;
    std::size_t fired_transition = NO_TRANSITION;
};

std::vector<PolicyBranch> combine_core_choices(const TransitionSet &control,
                                               const std::map<int, std::vector<CoreChoice>> &by_core);

// Abstract firing-rule interface for the pure P-TPN reachability engine.
// DefaultPtpnRule implements intrinsic static-priority P-TPN semantics;
// external schedulers in passes/ext_schedulers/ plug in via this interface.
class ISchedulerRule
{
  public:
    virtual ~ISchedulerRule() = default;

    virtual int effective_priority(const PolicyContext &context, std::size_t transition) const = 0;

    virtual bool admissible(const PolicyContext &context, std::size_t transition) const;

    virtual PreemptionMode preemption_mode() const = 0;

    /// Returns true if `transition` resets its execution clock to 0 upon preemption.
    /// Defaults to `preemption_mode() == PreemptionMode::Restart`; heterogeneous
    /// multi-core rules override this to consult the transition's core policy.
    [[nodiscard]] virtual bool resets_on_preemption(const petri::Net & /*net*/, std::size_t /*transition*/) const
    {
        return preemption_mode() == PreemptionMode::Restart;
    }

    /// Returns true if `transition` preserves (freezes) its execution clock while
    /// suspended. Defaults to `net.transition(t).suspendable`; interrupt overlays
    /// override this so non-preemptive tasks/ISRs interrupted by hardware IRQs or
    /// NMIs freeze their execution clocks and resume cleanly after the ISR finishes.
    [[nodiscard]] virtual bool preserves_clock_when_suspended(const petri::Net &net, std::size_t transition) const
    {
        return net.transition(TransitionId{transition}).suspendable;
    }

    /// Returns true if `transition` is non-preemptive once running (either a
    /// non-suspendable transition, a non-nested ISR, or running under a
    /// NonPreemptive policy such as FIFO). Used to preserve running context
    /// across hardware interrupt / NMI preemption.
    [[nodiscard]] virtual bool is_non_preemptive_transition(const petri::Net &net, std::size_t transition) const
    {
        return !net.transition(TransitionId{transition}).suspendable ||
               preemption_mode() == PreemptionMode::NonPreemptive;
    }

    [[nodiscard]] petri::TieMode tie_mode() const noexcept
    {
        return tie_;
    }

    void set_tie_mode(petri::TieMode mode) noexcept
    {
        tie_ = mode;
    }

    /// Returns the symbolic admission status of `transition` for `TieMode::Fifo`
    /// tie preference, or `std::nullopt` when no probe metadata covers it.
    [[nodiscard]] virtual std::optional<AdmissionStatus> job_admission_status(const PolicyContext &context,
                                                                              std::size_t transition) const;

    /// Backwards-compatible boolean admission query; returns `true` iff
    /// `job_admission_status` returns `AdmissionStatus::DefinitelyAdmitted`.
    [[nodiscard]] std::optional<bool> job_admitted(const PolicyContext &context, std::size_t transition) const;

    virtual bool uses_release_clocks() const
    {
        return false;
    }

    virtual bool uses_laxity_clocks() const
    {
        return false;
    }

    /// Returns true if `core` requires per-job `ClockKind::Release` clocks for
    /// scheduling. Heterogeneous and overlay rules override this so fixed-priority
    /// cores and ISRs do not allocate unbounded release clocks.
    [[nodiscard]] virtual bool uses_release_clocks_on_core(int /*core*/) const
    {
        return uses_release_clocks();
    }

    /// Returns true if `core` requires per-job `ClockKind::Laxity` clocks for
    /// scheduling. Heterogeneous and overlay rules override this so non-LLF cores
    /// and ISRs do not allocate laxity clocks.
    [[nodiscard]] virtual bool uses_laxity_clocks_on_core(int /*core*/) const
    {
        return uses_laxity_clocks();
    }

    [[nodiscard]] bool uses_job_clocks_on_core(int core) const
    {
        return uses_release_clocks_on_core(core) || uses_laxity_clocks_on_core(core);
    }

    virtual bool supports_completion_observation() const
    {
        return false;
    }

    [[nodiscard]] bool uses_job_clocks() const
    {
        return uses_release_clocks() || uses_laxity_clocks();
    }

    virtual std::vector<PolicyBranch> branches(const TransitionSet &struct_enabled, const petri::Net &net,
                                               const PolicyContext &context) const;

    /// Optional firing-order gate evaluated on the post-guard DBM `fired` before
    /// `Net::fire()` executes. Allows dynamic job-clock schedulers (EDF/FIFO/LLF)
    /// to enforce synchronous boundary ordering (`t = T_i^-` urgent completion
    /// before `t = T_i^+` next-job release) without suppressing genuine overruns.
    [[nodiscard]] virtual bool allow_fire(const StateClass & /*elapsed*/, const DBM & /*fired*/,
                                          std::size_t /*transition*/, const petri::Net & /*net*/) const
    {
        return true;
    }

    virtual void on_transition_fired(const StateClass & /*source*/, std::size_t /*transition*/,
                                     const petri::Net & /*net*/) const
    {
    }

  private:
    petri::TieMode tie_ = petri::TieMode::Fifo;

    void ensure_admission_index(const petri::Net &net, std::span<const JobClockProbe> probes) const;

    mutable const petri::Net *admission_net_ = nullptr;
    mutable std::size_t admission_net_transitions_ = 0;
    mutable const JobClockProbe *admission_probes_ptr_ = nullptr;
    mutable std::size_t admission_probes_size_ = 0;
    mutable std::vector<int> admission_task_;
};

// Intrinsic P-TPN firing rule reading priority directly from Net transitions.
class DefaultPtpnRule final : public ISchedulerRule
{
  public:
    explicit DefaultPtpnRule(PreemptionMode mode = PreemptionMode::Resume) : mode_(mode)
    {
    }

    int effective_priority(const PolicyContext &context, std::size_t transition) const override;
    PreemptionMode preemption_mode() const override
    {
        return mode_;
    }
    bool supports_completion_observation() const override
    {
        return true;
    }

  private:
    PreemptionMode mode_;
};

[[nodiscard]] TransitionSet structural_enabled(const petri::Net &net, std::span<const int> marking);

[[nodiscard]] std::vector<TransitionSet> priority_branches(const TransitionSet &struct_enabled, const petri::Net &net,
                                                           const ISchedulerRule &rule, const PolicyContext &context,
                                                           int capacity_override = -1);

} // namespace ptpn::engine

#endif // PTPN_ENGINE_SEMANTICS_H
