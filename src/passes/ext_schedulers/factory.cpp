#include "passes/ext_schedulers/factory.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "common/result.h"
#include "passes/ext_schedulers/edf_fifo_llf.h"
#include "passes/ext_schedulers/pip_pcp_srp.h"

namespace ptpn::passes::ext
{

namespace
{

class CompositeCoreSchedulerRule final : public engine::ISchedulerRule
{
  public:
    CompositeCoreSchedulerRule(const petri::Net &net, const lower::LoweringTrace &trace,
                               std::map<int, std::unique_ptr<engine::ISchedulerRule>> rules_by_core,
                               std::unique_ptr<engine::ISchedulerRule> default_rule)
        : rules_by_core_(std::move(rules_by_core)), default_rule_(std::move(default_rule)),
          control_rule_(std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume))
    {
        control_rule_->set_tie_mode(net.tie_mode());
        transition_core_.resize(net.num_transitions(), kControlCore);
        for (std::size_t t = 0; t < net.num_transitions(); ++t)
        {
            transition_core_[t] = net.transition(TransitionId{t}).core;
        }
        supports_obs_ = default_rule_->supports_completion_observation();
        for (const auto &[core, rule] : rules_by_core_)
        {
            (void)core;
            if (rule->uses_release_clocks())
            {
                uses_release_ = true;
            }
            if (rule->uses_laxity_clocks())
            {
                uses_laxity_ = true;
            }
            if (rule->preemption_mode() == engine::PreemptionMode::Restart)
            {
                has_restart_ = true;
            }
            if (!rule->supports_completion_observation())
            {
                supports_obs_ = false;
            }
        }
        if (default_rule_->uses_release_clocks())
        {
            uses_release_ = true;
        }
        if (default_rule_->uses_laxity_clocks())
        {
            uses_laxity_ = true;
        }
        if (default_rule_->preemption_mode() == engine::PreemptionMode::Restart)
        {
            has_restart_ = true;
        }
        if (uses_release_ && uses_laxity_)
        {
            throw UnsupportedClassError("heterogeneous core_policies cannot combine release-clock (EDF/FIFO) and "
                                        "laxity-clock (LLF) cores simultaneously",
                                        "config:core_policies");
        }
        (void)trace;
    }

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override
    {
        const int core = transition < transition_core_.size() ? transition_core_[transition] : kControlCore;
        if (core < 0)
        {
            return control_rule_->effective_priority(context, transition);
        }
        return rule_for(core).effective_priority(context, transition);
    }

    bool admissible(const engine::PolicyContext &context, std::size_t transition) const override
    {
        const int core = transition < transition_core_.size() ? transition_core_[transition] : kControlCore;
        if (core < 0)
        {
            return control_rule_->admissible(context, transition);
        }
        return rule_for(core).admissible(context, transition);
    }

    engine::PreemptionMode preemption_mode() const override
    {
        return has_restart_ ? engine::PreemptionMode::Restart : engine::PreemptionMode::Resume;
    }

    bool resets_on_preemption(const petri::Net &net, std::size_t transition) const override
    {
        const int core = transition < transition_core_.size() ? transition_core_[transition] : kControlCore;
        if (core < 0)
        {
            return false;
        }
        return rule_for(core).resets_on_preemption(net, transition);
    }

    bool preserves_clock_when_suspended(const petri::Net &net, std::size_t transition) const override
    {
        const int core = transition < transition_core_.size() ? transition_core_[transition] : kControlCore;
        if (core < 0)
        {
            return net.transition(TransitionId{transition}).suspendable;
        }
        return rule_for(core).preserves_clock_when_suspended(net, transition);
    }

    bool is_non_preemptive_transition(const petri::Net &net, std::size_t transition) const override
    {
        const int core = transition < transition_core_.size() ? transition_core_[transition] : kControlCore;
        if (core < 0)
        {
            return !net.transition(TransitionId{transition}).suspendable;
        }
        return rule_for(core).is_non_preemptive_transition(net, transition);
    }

    bool supports_completion_observation() const override
    {
        return supports_obs_;
    }

    bool uses_release_clocks() const override
    {
        return uses_release_;
    }

    bool uses_laxity_clocks() const override
    {
        return uses_laxity_;
    }

    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override
    {
        engine::TransitionSet control;
        std::map<int, engine::TransitionSet> by_core;
        for (const std::size_t t : struct_enabled)
        {
            const int c = net.transition(TransitionId{t}).core;
            if (c < 0)
            {
                control.push_back(t);
            }
            else
            {
                by_core[c].push_back(t);
            }
        }

        // Control transitions on core -1 use static priority filtering directly (never EDF/FIFO/LLF).
        engine::TransitionSet active_control;
        if (!control.empty())
        {
            const auto ctrl_branches = control_rule_->branches(control, net, context);
            if (!ctrl_branches.empty())
            {
                active_control = ctrl_branches.front().active;
            }
        }

        if (by_core.empty())
        {
            std::sort(active_control.begin(), active_control.end());
            return {engine::PolicyBranch{std::move(active_control), {}}};
        }

        std::map<int, std::vector<engine::CoreChoice>> choices_by_core;
        for (const auto &[core, group] : by_core)
        {
            const auto &rule = rule_for(core);
            const auto sub_branches = rule.branches(group, net, context);
            std::vector<engine::CoreChoice> choices;
            choices.reserve(sub_branches.size());
            for (const engine::PolicyBranch &b : sub_branches)
            {
                engine::CoreChoice c;
                c.active = b.active;
                c.constraints = b.constraints;
                choices.push_back(std::move(c));
            }
            choices_by_core.emplace(core, std::move(choices));
        }
        return engine::combine_core_choices(active_control, choices_by_core);
    }

    void on_transition_fired(const engine::StateClass &source, std::size_t transition,
                             const petri::Net &net) const override
    {
        default_rule_->on_transition_fired(source, transition, net);
        for (const auto &[c, rule] : rules_by_core_)
        {
            (void)c;
            rule->on_transition_fired(source, transition, net);
        }
    }

  private:
    const engine::ISchedulerRule &rule_for(int core) const noexcept
    {
        const auto it = rules_by_core_.find(core);
        return it == rules_by_core_.end() ? *default_rule_ : *it->second;
    }

    std::vector<int> transition_core_;
    std::map<int, std::unique_ptr<engine::ISchedulerRule>> rules_by_core_;
    std::unique_ptr<engine::ISchedulerRule> default_rule_;
    std::unique_ptr<engine::ISchedulerRule> control_rule_;
    bool uses_release_ = false;
    bool uses_laxity_ = false;
    bool has_restart_ = false;
    bool supports_obs_ = false;
};

void enumerate_combos(const std::vector<std::size_t> &items, std::size_t k, std::size_t start,
                      std::vector<std::size_t> &cur, std::vector<engine::TransitionSet> &out)
{
    if (cur.size() == k)
    {
        out.push_back(cur);
        return;
    }
    const std::size_t rem = k - cur.size();
    for (std::size_t i = start; i + rem <= items.size(); ++i)
    {
        cur.push_back(items[i]);
        enumerate_combos(items, k, i + 1, cur, out);
        cur.pop_back();
    }
}

// Hardware interrupt overlay wrapping any task scheduler rule (Fixed/RM/DM/EDF/FIFO/LLF/PIP/PCP/SRP
// or CompositeCoreSchedulerRule). Enforces hardware IRQ preemption strictly above all tasks on the
// same core while honoring NMI (maskable=false), nested vs non-nested ISRs, and task IRQ-masking
// critical sections (`disable_irq` segments and `disable_irq` spinlocks).
class InterruptOverlayRule final : public engine::ISchedulerRule
{
  public:
    InterruptOverlayRule(const petri::Net &net, const lower::LoweringTrace &trace,
                         std::unique_ptr<engine::ISchedulerRule> base_rule)
        : base_rule_(std::move(base_rule)),
          control_rule_(std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume))
    {
        control_rule_->set_tie_mode(net.tie_mode());
        const std::size_t nt = net.num_transitions();
        is_isr_trans_.assign(nt, 0);
        isr_maskable_.assign(nt, 1);
        isr_nested_.assign(nt, 0);
        isr_priority_.assign(nt, 0);
        isr_admitted_places_.resize(nt);
        isr_spin_hold_places_.resize(nt);
        isr_spin_wait_places_.resize(nt);
        task_masks_irq_.assign(nt, 0);
        task_irq_mask_hold_places_.resize(nt);

        int max_core = -1;
        for (const lower::TaskTrace &task : trace.tasks)
        {
            max_core = std::max(max_core, task.core);
        }
        const std::size_t num_cores = max_core >= 0 ? static_cast<std::size_t>(max_core + 1) : 0;
        core_has_isr_.assign(num_cores, 0);
        core_has_nmi_.assign(num_cores, 0);
        core_isr_spin_waits_.resize(num_cores);
        core_irq_mask_hold_tasks_.resize(num_cores);

        for (const lower::TaskTrace &task : trace.tasks)
        {
            if (task.is_isr)
            {
                if (task.core >= 0 && static_cast<std::size_t>(task.core) < core_has_isr_.size())
                {
                    core_has_isr_[static_cast<std::size_t>(task.core)] = 1;
                    if (!task.maskable)
                    {
                        core_has_nmi_[static_cast<std::size_t>(task.core)] = 1;
                    }
                }
                std::vector<std::size_t> admitted;
                for (const PlaceId pid : task.admitted_places)
                {
                    if (pid.is_valid())
                    {
                        admitted.push_back(pid.index());
                    }
                }
                std::vector<PlaceId> spin_holds;
                for (const lower::LockSpanTrace &span : task.lock_spans)
                {
                    if (!span.is_spin)
                    {
                        continue;
                    }
                    spin_holds.insert(spin_holds.end(), span.hold_places.begin(), span.hold_places.end());
                    IsrSpinWaitInfo sw;
                    sw.maskable = task.maskable;
                    for (const PlaceId rp : span.request_places)
                    {
                        if (rp.is_valid())
                        {
                            sw.wait_places.push_back(rp.index());
                        }
                    }
                    for (const TransitionId acq : span.acquire_transitions)
                    {
                        if (acq.is_valid() && acq.index() < nt)
                        {
                            sw.acquire_transitions.push_back(acq.index());
                            for (const PlaceId rp : span.request_places)
                            {
                                if (rp.is_valid() && net.pre_weight(rp, acq) > 0)
                                {
                                    isr_spin_wait_places_[acq.index()].push_back(rp.index());
                                }
                            }
                        }
                    }
                    if (!sw.wait_places.empty() && task.core >= 0 &&
                        static_cast<std::size_t>(task.core) < core_isr_spin_waits_.size())
                    {
                        core_isr_spin_waits_[static_cast<std::size_t>(task.core)].push_back(std::move(sw));
                    }
                }
                auto register_isr_transition = [&](TransitionId tid) {
                    if (!tid.is_valid() || tid.index() >= nt || net.transition(tid).core < 0)
                    {
                        return;
                    }
                    const std::size_t idx = tid.index();
                    is_isr_trans_[idx] = 1;
                    isr_maskable_[idx] = task.maskable ? 1 : 0;
                    // A nested ISR holding a spinlock has suspendable=false and cannot be preempted by maskable ISRs.
                    isr_nested_[idx] = (task.nested && net.transition(tid).suspendable) ? 1 : 0;
                    isr_priority_[idx] = task.irq_priority;
                    if (!task.nested && !admitted.empty())
                    {
                        isr_admitted_places_[idx] = admitted;
                    }
                    for (const PlaceId hp : spin_holds)
                    {
                        if (hp.is_valid() && net.pre_weight(hp, tid) > 0)
                        {
                            isr_spin_hold_places_[idx].push_back(hp.index());
                        }
                    }
                };
                for (const TransitionId tid : task.all_transitions)
                {
                    register_isr_transition(tid);
                }
                for (const TransitionId tid : task.exec_transitions)
                {
                    if (!tid.is_valid() || tid.index() >= nt)
                    {
                        continue;
                    }
                    if (const auto rec = net.recovery_transition_of(tid.index()); rec.has_value() && *rec < nt)
                    {
                        register_isr_transition(TransitionId{*rec});
                    }
                }
            }
            else
            {
                for (const TransitionId tid : task.irq_masked_transitions)
                {
                    if (tid.is_valid() && tid.index() < nt)
                    {
                        task_masks_irq_[tid.index()] = 1;
                    }
                }
                if (!task.irq_mask_hold_places.empty())
                {
                    IrqMaskHoldTaskInfo info;
                    for (const PlaceId pid : task.irq_mask_hold_places)
                    {
                        if (pid.is_valid())
                        {
                            info.hold_places.push_back(pid.index());
                        }
                    }
                    for (const TransitionId tid : task.all_transitions)
                    {
                        if (!tid.is_valid() || tid.index() >= nt || net.transition(tid).core < 0)
                        {
                            continue;
                        }
                        info.transitions.push_back(tid.index());
                        for (const PlaceId pid : task.irq_mask_hold_places)
                        {
                            if (pid.is_valid() && net.pre_weight(pid, tid) > 0)
                            {
                                task_irq_mask_hold_places_[tid.index()].push_back(pid.index());
                            }
                        }
                    }
                    if (!info.hold_places.empty() && task.core >= 0 &&
                        static_cast<std::size_t>(task.core) < core_irq_mask_hold_tasks_.size())
                    {
                        core_irq_mask_hold_tasks_[static_cast<std::size_t>(task.core)].push_back(std::move(info));
                    }
                }
            }
        }
    }

    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override
    {
        if (transition < is_isr_trans_.size() && is_isr_trans_[transition])
        {
            return isr_priority_[transition];
        }
        return base_rule_->effective_priority(context, transition);
    }

    bool admissible(const engine::PolicyContext &context, std::size_t transition) const override
    {
        if (transition < is_isr_trans_.size() && is_isr_trans_[transition])
        {
            return true;
        }
        return base_rule_->admissible(context, transition);
    }

    engine::PreemptionMode preemption_mode() const override
    {
        return base_rule_->preemption_mode();
    }

    bool resets_on_preemption(const petri::Net &net, std::size_t transition) const override
    {
        if (transition < is_isr_trans_.size() && is_isr_trans_[transition])
        {
            return false;
        }
        return base_rule_->resets_on_preemption(net, transition);
    }

    bool preserves_clock_when_suspended(const petri::Net &net, std::size_t transition) const override
    {
        const petri::Transition &tr = net.transition(TransitionId{transition});
        if (tr.suspendable)
        {
            return true;
        }
        if (tr.core >= 0 && static_cast<std::size_t>(tr.core) < core_has_isr_.size() &&
            core_has_isr_[static_cast<std::size_t>(tr.core)] != 0)
        {
            const int latest = tr.time_interval.effective_latest();
            if (latest == kInfTime || latest > 0)
            {
                if (transition < is_isr_trans_.size() && is_isr_trans_[transition])
                {
                    // Non-nested ISR can still be interrupted by an NMI on the same core.
                    return core_has_nmi_[static_cast<std::size_t>(tr.core)] != 0;
                }
                // Non-preemptive task segment can be interrupted by a hardware ISR on the same core.
                return true;
            }
        }
        return base_rule_->preserves_clock_when_suspended(net, transition);
    }

    bool is_non_preemptive_transition(const petri::Net &net, std::size_t transition) const override
    {
        if (transition < is_isr_trans_.size() && is_isr_trans_[transition])
        {
            return isr_nested_[transition] == 0;
        }
        if (transition < task_masks_irq_.size() && task_masks_irq_[transition] != 0)
        {
            return true;
        }
        return base_rule_->is_non_preemptive_transition(net, transition);
    }

    bool supports_completion_observation() const override
    {
        return base_rule_->supports_completion_observation();
    }

    bool uses_release_clocks() const override
    {
        return base_rule_->uses_release_clocks();
    }

    bool uses_laxity_clocks() const override
    {
        return base_rule_->uses_laxity_clocks();
    }

    std::vector<engine::PolicyBranch> branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                               const engine::PolicyContext &context) const override
    {
        bool any_isr_enabled = false;
        for (const std::size_t t : struct_enabled)
        {
            if (t < is_isr_trans_.size() && is_isr_trans_[t])
            {
                any_isr_enabled = true;
                break;
            }
        }
        bool any_isr_spinning = false;
        if (!any_isr_enabled && context.state != nullptr)
        {
            const auto &marking = context.state->marking;
            for (const auto &sw_list : core_isr_spin_waits_)
            {
                for (const IsrSpinWaitInfo &sw : sw_list)
                {
                    for (const std::size_t wp : sw.wait_places)
                    {
                        if (wp < marking.size() && marking[wp] > 0)
                        {
                            any_isr_spinning = true;
                            break;
                        }
                    }
                    if (any_isr_spinning)
                    {
                        break;
                    }
                }
                if (any_isr_spinning)
                {
                    break;
                }
            }
        }
        if (!any_isr_enabled && !any_isr_spinning)
        {
            return base_rule_->branches(struct_enabled, net, context);
        }

        engine::TransitionSet control;
        std::map<int, engine::TransitionSet> isrs_by_core;
        std::map<int, engine::TransitionSet> tasks_by_core;
        std::set<int> real_cores;

        for (const std::size_t t : struct_enabled)
        {
            const int c = net.transition(TransitionId{t}).core;
            if (c < 0)
            {
                control.push_back(t);
            }
            else
            {
                real_cores.insert(c);
                if (t < is_isr_trans_.size() && is_isr_trans_[t])
                {
                    isrs_by_core[c].push_back(t);
                }
                else
                {
                    tasks_by_core[c].push_back(t);
                }
            }
        }

        engine::TransitionSet active_control;
        if (!control.empty())
        {
            const auto ctrl_branches = control_rule_->branches(control, net, context);
            if (!ctrl_branches.empty())
            {
                active_control = ctrl_branches.front().active;
            }
        }

        const auto is_running = [&](std::size_t t) -> bool {
            return context.running != nullptr &&
                   std::binary_search(context.running->begin(), context.running->end(), t);
        };
        const auto has_marked_place = [&](const std::vector<std::size_t> &places) -> bool {
            if (context.state == nullptr)
            {
                return false;
            }
            for (const std::size_t p : places)
            {
                if (p < context.state->marking.size() && context.state->marking[p] > 0)
                {
                    return true;
                }
            }
            return false;
        };
        const auto isr_locked_now = [&](std::size_t t) -> bool {
            if (isr_nested_[t] == 0)
            {
                return is_running(t) || has_marked_place(isr_admitted_places_[t]) ||
                       has_marked_place(isr_spin_hold_places_[t]) || has_marked_place(isr_spin_wait_places_[t]);
            }
            return has_marked_place(isr_spin_hold_places_[t]) || has_marked_place(isr_spin_wait_places_[t]);
        };
        const auto task_masks_irq_now = [&](std::size_t t) -> bool {
            if (t < task_masks_irq_.size() && task_masks_irq_[t] != 0 && is_running(t))
            {
                return true;
            }
            if (t < task_irq_mask_hold_places_.size() && has_marked_place(task_irq_mask_hold_places_[t]))
            {
                return true;
            }
            return false;
        };

        auto select_top_isrs = [&](const engine::TransitionSet &pool, std::size_t slots)
            -> std::vector<engine::TransitionSet> {
            if (slots == 0 || pool.empty())
            {
                return {{}};
            }
            if (pool.size() <= slots)
            {
                return {pool};
            }
            engine::TransitionSet sorted = pool;
            std::sort(sorted.begin(), sorted.end(), [&](std::size_t a, std::size_t b) {
                if (isr_priority_[a] != isr_priority_[b])
                {
                    return isr_priority_[a] > isr_priority_[b];
                }
                return a < b;
            });
            const int cutoff = isr_priority_[sorted[slots - 1]];
            engine::TransitionSet strict_above;
            engine::TransitionSet tied;
            for (const std::size_t t : sorted)
            {
                if (isr_priority_[t] > cutoff)
                {
                    strict_above.push_back(t);
                }
                else if (isr_priority_[t] == cutoff)
                {
                    tied.push_back(t);
                }
            }
            const std::size_t need = slots - strict_above.size();
            if (need == 0)
            {
                return {strict_above};
            }
            if (tie_mode() == petri::TieMode::Fifo)
            {
                // Prefer already-running ISRs among equal-priority ties.
                engine::TransitionSet running_tied;
                engine::TransitionSet waiting_tied;
                for (const std::size_t t : tied)
                {
                    if (is_running(t))
                    {
                        running_tied.push_back(t);
                    }
                    else
                    {
                        waiting_tied.push_back(t);
                    }
                }
                if (running_tied.size() >= need)
                {
                    std::vector<engine::TransitionSet> combos;
                    std::vector<std::size_t> cur;
                    enumerate_combos(running_tied, need, 0, cur, combos);
                    for (auto &c : combos)
                    {
                        c.insert(c.end(), strict_above.begin(), strict_above.end());
                        std::sort(c.begin(), c.end());
                    }
                    return combos;
                }
                strict_above.insert(strict_above.end(), running_tied.begin(), running_tied.end());
                const std::size_t rem_need = slots - strict_above.size();
                std::vector<engine::TransitionSet> combos;
                std::vector<std::size_t> cur;
                enumerate_combos(waiting_tied, rem_need, 0, cur, combos);
                for (auto &c : combos)
                {
                    c.insert(c.end(), strict_above.begin(), strict_above.end());
                    std::sort(c.begin(), c.end());
                }
                return combos;
            }
            std::vector<engine::TransitionSet> combos;
            std::vector<std::size_t> cur;
            enumerate_combos(tied, need, 0, cur, combos);
            for (auto &c : combos)
            {
                c.insert(c.end(), strict_above.begin(), strict_above.end());
                std::sort(c.begin(), c.end());
            }
            return combos;
        };

        auto select_top_irq_locked = [&](const engine::TransitionSet &pool, std::size_t slots)
            -> std::vector<engine::TransitionSet> {
            if (slots == 0 || pool.empty())
            {
                return {{}};
            }
            if (pool.size() <= slots)
            {
                return {pool};
            }
            const auto rank_of = [&](std::size_t t) -> std::pair<int, int> {
                if (t < is_isr_trans_.size() && is_isr_trans_[t])
                {
                    return {1, isr_priority_[t]};
                }
                const int prio =
                    base_rule_->uses_job_clocks() ? net.transition(TransitionId{t}).priority
                                                  : base_rule_->effective_priority(context, t);
                return {0, prio};
            };
            engine::TransitionSet sorted = pool;
            std::sort(sorted.begin(), sorted.end(), [&](std::size_t a, std::size_t b) {
                const auto ra = rank_of(a);
                const auto rb = rank_of(b);
                if (ra != rb)
                {
                    return ra > rb;
                }
                return a < b;
            });
            const auto cutoff = rank_of(sorted[slots - 1]);
            engine::TransitionSet strict_above;
            engine::TransitionSet tied;
            for (const std::size_t t : sorted)
            {
                const auto r = rank_of(t);
                if (r > cutoff)
                {
                    strict_above.push_back(t);
                }
                else if (r == cutoff)
                {
                    tied.push_back(t);
                }
            }
            const std::size_t need = slots - strict_above.size();
            if (need == 0)
            {
                return {strict_above};
            }
            if (tie_mode() == petri::TieMode::Fifo)
            {
                engine::TransitionSet running_tied;
                engine::TransitionSet waiting_tied;
                for (const std::size_t t : tied)
                {
                    if (is_running(t))
                    {
                        running_tied.push_back(t);
                    }
                    else
                    {
                        waiting_tied.push_back(t);
                    }
                }
                if (running_tied.size() >= need)
                {
                    std::vector<engine::TransitionSet> combos;
                    std::vector<std::size_t> cur;
                    enumerate_combos(running_tied, need, 0, cur, combos);
                    for (auto &c : combos)
                    {
                        c.insert(c.end(), strict_above.begin(), strict_above.end());
                        std::sort(c.begin(), c.end());
                    }
                    return combos;
                }
                strict_above.insert(strict_above.end(), running_tied.begin(), running_tied.end());
                const std::size_t rem_need = slots - strict_above.size();
                std::vector<engine::TransitionSet> combos;
                std::vector<std::size_t> cur;
                enumerate_combos(waiting_tied, rem_need, 0, cur, combos);
                for (auto &c : combos)
                {
                    c.insert(c.end(), strict_above.begin(), strict_above.end());
                    std::sort(c.begin(), c.end());
                }
                return combos;
            }
            std::vector<engine::TransitionSet> combos;
            std::vector<std::size_t> cur;
            enumerate_combos(tied, need, 0, cur, combos);
            for (auto &c : combos)
            {
                c.insert(c.end(), strict_above.begin(), strict_above.end());
                std::sort(c.begin(), c.end());
            }
            return combos;
        };

        std::map<int, std::vector<engine::CoreChoice>> choices_by_core;
        for (const int core : real_cores)
        {
            const auto isr_it = isrs_by_core.find(core);
            const auto task_it = tasks_by_core.find(core);
            const engine::TransitionSet empty_set;
            const engine::TransitionSet &core_isrs = (isr_it != isrs_by_core.end()) ? isr_it->second : empty_set;
            const engine::TransitionSet &core_tasks = (task_it != tasks_by_core.end()) ? task_it->second : empty_set;
            const std::size_t cap = static_cast<std::size_t>(std::max(1, net.parallelism_of_core(core)));

            std::size_t spinning_nmi_slots = 0;
            std::size_t spinning_maskable_slots = 0;
            if (context.state != nullptr && core >= 0 &&
                static_cast<std::size_t>(core) < core_isr_spin_waits_.size())
            {
                for (const IsrSpinWaitInfo &sw : core_isr_spin_waits_[static_cast<std::size_t>(core)])
                {
                    if (!has_marked_place(sw.wait_places))
                    {
                        continue;
                    }
                    bool acq_enabled = false;
                    for (const std::size_t acq : sw.acquire_transitions)
                    {
                        if (std::binary_search(core_isrs.begin(), core_isrs.end(), acq))
                        {
                            acq_enabled = true;
                            break;
                        }
                    }
                    if (!acq_enabled)
                    {
                        if (sw.maskable)
                        {
                            ++spinning_maskable_slots;
                        }
                        else
                        {
                            ++spinning_nmi_slots;
                        }
                    }
                }
            }

            if (core_isrs.empty())
            {
                const std::size_t spin_total = spinning_nmi_slots + spinning_maskable_slots;
                if (spin_total == 0)
                {
                    const auto sub = base_rule_->branches(core_tasks, net, context);
                    std::vector<engine::CoreChoice> cc;
                    cc.reserve(sub.size());
                    for (const auto &b : sub)
                    {
                        cc.push_back(engine::CoreChoice{b.active, b.constraints});
                    }
                    choices_by_core.emplace(core, std::move(cc));
                }
                else if (spin_total >= cap || core_tasks.empty())
                {
                    choices_by_core.emplace(core, std::vector<engine::CoreChoice>{engine::CoreChoice{{}, {}}});
                }
                else if (!base_rule_->uses_job_clocks())
                {
                    const auto actives = engine::priority_branches(core_tasks, net, *base_rule_, context,
                                                                   static_cast<int>(cap - spin_total));
                    std::vector<engine::CoreChoice> cc;
                    cc.reserve(actives.size());
                    for (const auto &a : actives)
                    {
                        cc.push_back(engine::CoreChoice{a, {}});
                    }
                    choices_by_core.emplace(core, std::move(cc));
                }
                else
                {
                    choices_by_core.emplace(core, std::vector<engine::CoreChoice>{engine::CoreChoice{{}, {}}});
                }
                continue;
            }

            engine::TransitionSet locked_nmi;
            engine::TransitionSet other_nmis;
            engine::TransitionSet locked_maskable;
            engine::TransitionSet other_maskables;

            for (const std::size_t t : core_isrs)
            {
                if (isr_maskable_[t] == 0)
                {
                    if (isr_locked_now(t))
                    {
                        locked_nmi.push_back(t);
                    }
                    else
                    {
                        other_nmis.push_back(t);
                    }
                }
                else
                {
                    if (isr_locked_now(t))
                    {
                        locked_maskable.push_back(t);
                    }
                    else
                    {
                        other_maskables.push_back(t);
                    }
                }
            }

            // Tier 1: Running/admitted non-nested NMIs + other NMIs (cannot be masked by tasks or maskable ISRs).
            const std::size_t nmi_cap = cap > spinning_nmi_slots ? cap - spinning_nmi_slots : 0;
            std::vector<engine::TransitionSet> partials;
            if (locked_nmi.size() >= nmi_cap)
            {
                partials = select_top_isrs(locked_nmi, nmi_cap);
            }
            else
            {
                const std::size_t nmi_slots = nmi_cap - locked_nmi.size();
                const auto nmi_picks = select_top_isrs(other_nmis, nmi_slots);
                for (const auto &pick : nmi_picks)
                {
                    engine::TransitionSet s = locked_nmi;
                    s.insert(s.end(), pick.begin(), pick.end());
                    std::sort(s.begin(), s.end());
                    partials.push_back(std::move(s));
                }
            }

            // Tier 2: Remaining slots after NMIs honor running/spinning IRQ-masked tasks & non-nested maskable ISRs,
            // then fill remaining slots with highest-priority maskable ISRs.
            engine::TransitionSet irq_locked = locked_maskable;
            for (const std::size_t t : core_tasks)
            {
                if (task_masks_irq_now(t))
                {
                    irq_locked.push_back(t);
                }
            }
            std::sort(irq_locked.begin(), irq_locked.end());

            std::size_t spinning_irq_masked_slots = 0;
            if (context.state != nullptr && core >= 0 &&
                static_cast<std::size_t>(core) < core_irq_mask_hold_tasks_.size())
            {
                for (const IrqMaskHoldTaskInfo &info : core_irq_mask_hold_tasks_[static_cast<std::size_t>(core)])
                {
                    if (!has_marked_place(info.hold_places))
                    {
                        continue;
                    }
                    bool has_locked_tr = false;
                    for (const std::size_t tr : info.transitions)
                    {
                        if (std::binary_search(irq_locked.begin(), irq_locked.end(), tr))
                        {
                            has_locked_tr = true;
                            break;
                        }
                    }
                    if (!has_locked_tr)
                    {
                        ++spinning_irq_masked_slots;
                    }
                }
            }
            const std::size_t tier2_spin_reserved = spinning_maskable_slots + spinning_irq_masked_slots;

            std::vector<engine::TransitionSet> after_isr;
            for (const auto &base_pick : partials)
            {
                const std::size_t used_tier1 = base_pick.size() + spinning_nmi_slots;
                const std::size_t rem_after_nmi =
                    (used_tier1 + tier2_spin_reserved >= cap) ? 0 : (cap - used_tier1 - tier2_spin_reserved);
                if (rem_after_nmi == 0)
                {
                    after_isr.push_back(base_pick);
                    continue;
                }
                const auto locked_picks = select_top_irq_locked(irq_locked, rem_after_nmi);
                for (const auto &keep_locked : locked_picks)
                {
                    const std::size_t maskable_slots = rem_after_nmi - keep_locked.size();
                    const auto maskable_picks = select_top_isrs(other_maskables, maskable_slots);
                    for (const auto &mp : maskable_picks)
                    {
                        engine::TransitionSet s = base_pick;
                        s.insert(s.end(), keep_locked.begin(), keep_locked.end());
                        s.insert(s.end(), mp.begin(), mp.end());
                        std::sort(s.begin(), s.end());
                        after_isr.push_back(std::move(s));
                    }
                }
            }

            // Tier 3 (only when cap > 1 and slots remain after all enabled/spinning ISRs): fill with tasks.
            const std::size_t total_spin_reserved = spinning_nmi_slots + tier2_spin_reserved;
            std::vector<engine::CoreChoice> core_choices;
            for (auto &picked : after_isr)
            {
                const std::size_t occupied = picked.size() + total_spin_reserved;
                const std::size_t rem_for_tasks = occupied >= cap ? 0 : (cap - occupied);
                if (rem_for_tasks == 0 || core_tasks.empty())
                {
                    core_choices.push_back(engine::CoreChoice{std::move(picked), {}});
                    continue;
                }
                engine::TransitionSet avail_tasks;
                for (const std::size_t t : core_tasks)
                {
                    if (!std::binary_search(picked.begin(), picked.end(), t))
                    {
                        avail_tasks.push_back(t);
                    }
                }
                if (avail_tasks.empty())
                {
                    core_choices.push_back(engine::CoreChoice{std::move(picked), {}});
                    continue;
                }
                if (!base_rule_->uses_job_clocks())
                {
                    const auto actives = engine::priority_branches(avail_tasks, net, *base_rule_, context,
                                                                   static_cast<int>(rem_for_tasks));
                    for (const auto &act : actives)
                    {
                        engine::TransitionSet merged = picked;
                        for (const std::size_t t : act)
                        {
                            if (!std::binary_search(merged.begin(), merged.end(), t))
                            {
                                merged.push_back(t);
                            }
                        }
                        std::sort(merged.begin(), merged.end());
                        core_choices.push_back(engine::CoreChoice{std::move(merged), {}});
                    }
                }
                else
                {
                    const auto sub = base_rule_->branches(avail_tasks, net, context);
                    for (const auto &b : sub)
                    {
                        engine::TransitionSet merged = picked;
                        std::size_t added = 0;
                        for (const std::size_t t : b.active)
                        {
                            if (added >= rem_for_tasks)
                            {
                                break;
                            }
                            if (!std::binary_search(merged.begin(), merged.end(), t))
                            {
                                merged.push_back(t);
                                ++added;
                            }
                        }
                        std::sort(merged.begin(), merged.end());
                        core_choices.push_back(engine::CoreChoice{std::move(merged), b.constraints});
                    }
                }
            }
            choices_by_core.emplace(core, std::move(core_choices));
        }
        return engine::combine_core_choices(active_control, choices_by_core);
    }

    void on_transition_fired(const engine::StateClass &source, std::size_t transition,
                             const petri::Net &net) const override
    {
        base_rule_->on_transition_fired(source, transition, net);
    }

  private:
    struct IsrSpinWaitInfo
    {
        std::vector<std::size_t> wait_places;
        std::vector<std::size_t> acquire_transitions;
        bool maskable = true;
    };

    struct IrqMaskHoldTaskInfo
    {
        std::vector<std::size_t> hold_places;
        std::vector<std::size_t> transitions;
    };

    std::unique_ptr<engine::ISchedulerRule> base_rule_;
    std::unique_ptr<engine::ISchedulerRule> control_rule_;
    std::vector<char> is_isr_trans_;
    std::vector<char> isr_maskable_;
    std::vector<char> isr_nested_;
    std::vector<int> isr_priority_;
    std::vector<std::vector<std::size_t>> isr_admitted_places_;
    std::vector<std::vector<std::size_t>> isr_spin_hold_places_;
    std::vector<std::vector<std::size_t>> isr_spin_wait_places_;
    std::vector<char> task_masks_irq_;
    std::vector<std::vector<std::size_t>> task_irq_mask_hold_places_;
    std::vector<char> core_has_isr_;
    std::vector<char> core_has_nmi_;
    std::vector<std::vector<IsrSpinWaitInfo>> core_isr_spin_waits_;
    std::vector<std::vector<IrqMaskHoldTaskInfo>> core_irq_mask_hold_tasks_;
};

lower::LoweringTrace filter_non_isr_trace(const lower::LoweringTrace &trace)
{
    lower::LoweringTrace filtered = trace;
    filtered.tasks.clear();
    std::set<std::string> used_locks;
    for (const auto &t : trace.tasks)
    {
        if (!t.is_isr)
        {
            filtered.tasks.push_back(t);
            used_locks.insert(t.locks.begin(), t.locks.end());
        }
    }
    std::erase_if(filtered.lock_places, [&](const auto &kv) { return !used_locks.contains(kv.first); });
    filtered.rebuild_index();
    return filtered;
}

bool is_lock_protocol_policy(tdg::SchedulePolicy policy) noexcept
{
    return policy == tdg::SchedulePolicy::Pip || policy == tdg::SchedulePolicy::Pcp ||
           policy == tdg::SchedulePolicy::Srp;
}

bool is_job_clock_policy(tdg::SchedulePolicy policy) noexcept
{
    return policy == tdg::SchedulePolicy::Edf || policy == tdg::SchedulePolicy::Fifo ||
           policy == tdg::SchedulePolicy::Llf;
}

lower::LoweringTrace slice_trace_for_core(const lower::LoweringTrace &trace, int target_core)
{
    lower::LoweringTrace sliced = trace;
    sliced.tasks.clear();
    sliced.core_policies.clear();
    sliced.core_policies[target_core] = trace.policy_for_core(target_core);
    std::set<std::string> used_locks;
    for (const auto &t : trace.tasks)
    {
        if (t.core == target_core)
        {
            sliced.tasks.push_back(t);
            used_locks.insert(t.locks.begin(), t.locks.end());
        }
    }
    std::erase_if(sliced.lock_places, [&](const auto &kv) { return !used_locks.contains(kv.first); });
    sliced.rebuild_index();
    return sliced;
}

std::unique_ptr<engine::ISchedulerRule> make_single_rule(tdg::SchedulePolicy policy, const petri::Net &net,
                                                         const lower::LoweringTrace *trace)
{
    std::unique_ptr<engine::ISchedulerRule> rule;
    const auto require_trace = [&](const char *name) -> const lower::LoweringTrace & {
        if (trace == nullptr)
        {
            throw UnsupportedClassError(std::string(name) + " scheduling policy requires LoweringTrace metadata",
                                        "policy:" + tdg::to_string(policy));
        }
        return *trace;
    };

    switch (policy)
    {
    case tdg::SchedulePolicy::Fixed:
    case tdg::SchedulePolicy::FixedResume:
    case tdg::SchedulePolicy::Rm:
    case tdg::SchedulePolicy::Dm:
        rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume);
        break;
    case tdg::SchedulePolicy::FixedRestart:
        rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Restart);
        break;
    case tdg::SchedulePolicy::Pip:
        rule = std::make_unique<PipRule>(net, require_trace("PIP"));
        break;
    case tdg::SchedulePolicy::Pcp:
        rule = std::make_unique<PcpRule>(net, require_trace("PCP"));
        break;
    case tdg::SchedulePolicy::Srp:
        rule = std::make_unique<SrpRule>(net, require_trace("SRP"));
        break;
    case tdg::SchedulePolicy::Edf:
        rule = std::make_unique<EdfRule>(net, require_trace("EDF"));
        break;
    case tdg::SchedulePolicy::Fifo:
        rule = std::make_unique<FifoRule>(net, require_trace("FIFO"));
        break;
    case tdg::SchedulePolicy::Llf:
        rule = std::make_unique<LlfRule>(net, require_trace("LLF"));
        break;
    case tdg::SchedulePolicy::Unknown:
    default:
        rule = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::NonPreemptive);
        break;
    }

    rule->set_tie_mode(net.tie_mode());
    return rule;
}

} // namespace

std::unique_ptr<engine::ISchedulerRule> make_scheduler_rule(tdg::SchedulePolicy policy, const petri::Net &net,
                                                            const lower::LoweringTrace *trace)
{
    const bool has_isr = trace != nullptr && trace->has_interrupts();
    std::optional<lower::LoweringTrace> non_isr_storage;
    const lower::LoweringTrace *task_trace = trace;
    if (has_isr)
    {
        non_isr_storage = filter_non_isr_trace(*trace);
        task_trace = &(*non_isr_storage);
    }

    const auto wrap_if_isr = [&](std::unique_ptr<engine::ISchedulerRule> base) -> std::unique_ptr<engine::ISchedulerRule> {
        if (!has_isr)
        {
            return base;
        }
        auto wrapped = std::make_unique<InterruptOverlayRule>(net, *trace, std::move(base));
        wrapped->set_tie_mode(net.tie_mode());
        return wrapped;
    };

    bool use_composite = false;
    if (trace != nullptr && !trace->core_policies.empty())
    {
        for (const auto &[core, cp] : trace->core_policies)
        {
            (void)core;
            if (cp != policy)
            {
                use_composite = true;
                break;
            }
        }
    }
    if (!use_composite && has_isr && trace != nullptr && is_job_clock_policy(policy) && !task_trace->tasks.empty())
    {
        // Multi-core EDF/FIFO/LLF under InterruptOverlayRule must slice per core so calling
        // base_rule_->branches() on one non-ISR core does not observe in-flight tasks on another core.
        std::set<int> real_cores;
        for (const auto &t : trace->tasks)
        {
            if (t.core >= 0)
            {
                real_cores.insert(t.core);
            }
        }
        if (real_cores.size() > 1)
        {
            use_composite = true;
        }
    }
    if (use_composite && trace != nullptr)
    {
        std::set<int> cores_with_tasks;
        for (const auto &t : task_trace->tasks)
        {
            if (t.core >= 0)
            {
                cores_with_tasks.insert(t.core);
            }
        }
        std::map<int, std::unique_ptr<engine::ISchedulerRule>> by_core;
        for (const int core : cores_with_tasks)
        {
            const tdg::SchedulePolicy eff = trace->policy_for_core(core);
            if (is_lock_protocol_policy(eff))
            {
                auto sub = make_single_rule(eff, net, task_trace);
                sub->set_tie_mode(net.tie_mode());
                by_core.emplace(core, std::move(sub));
            }
            else
            {
                // Pass full core slice (including ISR traces) so EDF/FIFO/LLF
                // recognizes same-core ISR transitions and ignores them cleanly.
                const lower::LoweringTrace core_trace = slice_trace_for_core(*trace, core);
                auto sub = make_single_rule(eff, net, &core_trace);
                sub->set_tie_mode(net.tie_mode());
                by_core.emplace(core, std::move(sub));
            }
        }
        auto def = (is_job_clock_policy(policy) || task_trace->tasks.empty())
                       ? std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume)
                       : make_single_rule(policy, net, is_lock_protocol_policy(policy) ? task_trace : trace);
        def->set_tie_mode(net.tie_mode());
        auto composite =
            std::make_unique<CompositeCoreSchedulerRule>(net, *task_trace, std::move(by_core), std::move(def));
        composite->set_tie_mode(net.tie_mode());
        return wrap_if_isr(std::move(composite));
    }
    if (has_isr && task_trace->tasks.empty() && (is_job_clock_policy(policy) || is_lock_protocol_policy(policy)))
    {
        auto def = std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume);
        def->set_tie_mode(net.tie_mode());
        return wrap_if_isr(std::move(def));
    }
    return wrap_if_isr(make_single_rule(policy, net, is_lock_protocol_policy(policy) ? task_trace : trace));
}

} // namespace ptpn::passes::ext
