#ifndef PTPN_PASSES_EXT_SCHEDULERS_EDF_FIFO_LLF_H
#define PTPN_PASSES_EXT_SCHEDULERS_EDF_FIFO_LLF_H

#include <cstddef>
#include <vector>

#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes::ext
{

/// Earliest Deadline First (EDF) scheduling rule using per-task release clocks
/// and symbolic zone-splitting constraints `d_i - r_i <= d_j - r_j`.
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
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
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
/// job release age (`r_i >= r_j`).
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
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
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

/// Least Laxity First (LLF) scheduling rule using dynamic laxity clocks
/// `l_i = D_i - elapsed_i - remaining_i`.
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
    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override;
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
