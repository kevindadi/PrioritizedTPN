// ============================================================================
// Module: passes/ext_schedulers/edf_fifo_llf.h
// Role:   External dynamic job-clock scheduling rules (`EdfRule`, `FifoRule`,
//         `LlfRule`) plugging into the pure P-TPN reachability engine via
//         `engine::ISchedulerRule`.
// Key Formal Semantics & Limitations:
//   - All three rules enforce synchronous exact-boundary ordering (`allow_fire`):
//     when a task's urgent completion transition is pinned at `h_c == latest` in
//     the post-guard DBM `fired` while a release transition attempts to fire at
//     `t = T_i`, `allow_fire` suppresses the spurious release-before-completion
//     interleaving so `U = 1.0` exact-boundary schedules (`R_i == T_i`) succeed
//     without masking genuine job overruns (`h_c < latest` or suspended `c`).
//   - `EdfRule` & `LlfRule` honor `TieMode::Fifo` stickiness on exact point ties
//     (`D_r - r_r == D_c - r_c` for EDF; `chi_r == chi_c` for LLF), which is
//     sound and monotone under zone inclusion (`Z1 <= Z2`). Exact strict `<`
//     tie-breaking over non-point mixed zones requires strict DBM inequality bits
//     and is intentionally not approximated here.
//   - `LlfRule` implements **local-event discrete LLF**: urgency is tracked via
//     the negated-laxity clock `chi_i = wcet_i - D_i + w_i = -l_i` (where `w_i`
//     is accumulated waiting time and `l_i = D_i - elapsed_i - remaining_i` is
//     remaining laxity, so maximum `chi_i` == minimum laxity `l_i`). Scheduling
//     is re-evaluated ONLY on local events on `core` (a firing on `core` or a
//     change to `core`'s structurally enabled task transitions), guaranteeing:
//       1) Freedom from continuous-time LLF Zeno thrashing when `l_A == l_B`,
//       2) Strict core-independence / compositionality (adding an unrelated
//          Core 1 task never alters Core 0's LLF schedule, keeping `--reduction
//          cone` and `--reduction screen` sound for LLF).
//     Future extension to Oh-Yang Modified LLF (MLLF) requires adding the
//     urgency-crossing invariant `chi_other - chi_curr <= 0` inside
//     `StateClassExplorer::time_elapse()` together with synthetic MLLF switch
//     events at the laxity-crossing instant `t*`.
// ============================================================================

#ifndef PTPN_PASSES_EXT_SCHEDULERS_EDF_FIFO_LLF_H
#define PTPN_PASSES_EXT_SCHEDULERS_EDF_FIFO_LLF_H

#include <algorithm>
#include <cstddef>
#include <vector>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes::ext
{

/// Earliest Deadline First (EDF) scheduling rule using per-task release clocks
/// `r_i` and symbolic zone-splitting constraints `D_i - r_i <= D_j - r_j`
/// (equivalently `r_j - r_i <= D_j - D_i`).
class EdfRule final : public engine::ISchedulerRule
{
  public:
    EdfRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::Resume;
    }
    bool uses_release_clocks() const override
    {
        return true;
    }
    bool uses_release_clocks_on_core(int core) const override
    {
        return core >= 0 &&
               std::any_of(tasks_.begin(), tasks_.end(), [core](const lower::TaskTrace &t) { return t.core == core; });
    }
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
    bool allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                    const petri::Net &net) const override;
    void on_transition_fired(const engine::StateClass &source, std::size_t transition,
                             const petri::Net &net) const override;

    [[nodiscard]] const std::vector<lower::TaskTrace> &tasks() const noexcept
    {
        return tasks_;
    }

  private:
    std::vector<lower::TaskTrace> tasks_;
    std::vector<int> task_of_transition_;
    std::vector<int> task_of_periodic_transition_;
    std::vector<int> task_of_release_transition_;
};

/// Non-preemptive First-In First-Out (FIFO) scheduling rule ordered by
/// job release age (`r_i >= r_j`, equivalently `r_j - r_i <= 0`).
class FifoRule final : public engine::ISchedulerRule
{
  public:
    FifoRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::NonPreemptive;
    }
    bool uses_release_clocks() const override
    {
        return true;
    }
    bool uses_release_clocks_on_core(int core) const override
    {
        return core >= 0 &&
               std::any_of(tasks_.begin(), tasks_.end(), [core](const lower::TaskTrace &t) { return t.core == core; });
    }
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
    bool allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                    const petri::Net &net) const override;
    void on_transition_fired(const engine::StateClass &source, std::size_t transition,
                             const petri::Net &net) const override;

    [[nodiscard]] const std::vector<lower::TaskTrace> &tasks() const noexcept
    {
        return tasks_;
    }

  private:
    std::vector<lower::TaskTrace> tasks_;
    std::vector<int> task_of_transition_;
    std::vector<int> task_of_periodic_transition_;
    std::vector<int> task_of_release_transition_;
};

/// Local-event discrete Least Laxity First (LLF) scheduling rule using negated-laxity
/// clocks `chi_i = wcet_i - D_i + w_i = -l_i` (frozen while executing, rate +1 while
/// waiting, where `l_i = D_i - elapsed_i - remaining_i` is remaining laxity).
/// Dispatches the task maximizing `chi_i` (minimizing `l_i`) on each local event of
/// its core, avoiding continuous-time Zeno thrashing and preserving strict core
/// compositionality.
class LlfRule final : public engine::ISchedulerRule
{
  public:
    LlfRule(const petri::Net &net, const lower::LoweringTrace &trace);

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override;
    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::Resume;
    }
    bool uses_laxity_clocks() const override
    {
        return true;
    }
    bool uses_laxity_clocks_on_core(int core) const override
    {
        return core >= 0 &&
               std::any_of(tasks_.begin(), tasks_.end(), [core](const lower::TaskTrace &t) { return t.core == core; });
    }
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
    bool allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                    const petri::Net &net) const override;
    void on_transition_fired(const engine::StateClass &source, std::size_t transition,
                             const petri::Net &net) const override;

    [[nodiscard]] const std::vector<lower::TaskTrace> &tasks() const noexcept
    {
        return tasks_;
    }

  private:
    std::vector<lower::TaskTrace> tasks_;
    std::vector<int> task_of_transition_;
    std::vector<int> task_of_periodic_transition_;
    std::vector<int> task_of_release_transition_;
};

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_EDF_FIFO_LLF_H
