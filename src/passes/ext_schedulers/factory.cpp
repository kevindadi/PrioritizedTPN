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
    if (trace != nullptr && !trace->core_policies.empty())
    {
        bool differs = false;
        for (const auto &[core, cp] : trace->core_policies)
        {
            (void)core;
            if (cp != policy)
            {
                differs = true;
                break;
            }
        }
        if (differs)
        {
            std::set<int> cores_with_tasks;
            for (const auto &t : trace->tasks)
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
                    // Lock protocols (PIP/PCP/SRP) must observe remote lock holders/waiters across cores.
                    auto sub = make_single_rule(eff, net, trace);
                    sub->set_tie_mode(net.tie_mode());
                    by_core.emplace(core, std::move(sub));
                }
                else
                {
                    const lower::LoweringTrace core_trace = slice_trace_for_core(*trace, core);
                    auto sub = make_single_rule(eff, net, &core_trace);
                    sub->set_tie_mode(net.tie_mode());
                    by_core.emplace(core, std::move(sub));
                }
            }
            // Fallback rule for any remaining cores without explicit task-bearing entries.
            // Never construct a whole-trace EDF/FIFO/LLF rule here because non-job-clock
            // overridden cores would violate its task-class invariants.
            auto def = is_job_clock_policy(policy)
                           ? std::make_unique<engine::DefaultPtpnRule>(engine::PreemptionMode::Resume)
                           : make_single_rule(policy, net, trace);
            def->set_tie_mode(net.tie_mode());
            auto composite =
                std::make_unique<CompositeCoreSchedulerRule>(net, *trace, std::move(by_core), std::move(def));
            composite->set_tie_mode(net.tie_mode());
            return composite;
        }
    }
    return make_single_rule(policy, net, trace);
}

} // namespace ptpn::passes::ext
