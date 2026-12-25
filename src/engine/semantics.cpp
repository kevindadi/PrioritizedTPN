#include "engine/semantics.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ptpn::engine
{

namespace
{

void enumerate_combinations(const std::vector<std::size_t> &group, std::size_t k, std::size_t start,
                            std::vector<std::size_t> &current, std::vector<TransitionSet> &out)
{
    if (current.size() == k)
    {
        out.push_back(current);
        return;
    }
    const std::size_t remaining = k - current.size();
    for (std::size_t i = start; i + remaining <= group.size(); ++i)
    {
        current.push_back(group[i]);
        enumerate_combinations(group, k, i + 1, current, out);
        current.pop_back();
    }
}

} // namespace

bool ISchedulerRule::admissible(const PolicyContext & /*context*/, std::size_t /*transition*/) const
{
    return true;
}

void ISchedulerRule::ensure_admission_index(const petri::Net &net, std::span<const JobClockProbe> probes) const
{
    if (admission_net_ == &net && admission_net_transitions_ == net.num_transitions() &&
        admission_probes_ptr_ == probes.data() && admission_probes_size_ == probes.size())
    {
        return;
    }
    admission_task_.assign(net.num_transitions(), -1);
    for (std::size_t ordinal = 0; ordinal < probes.size(); ++ordinal)
    {
        for (const TransitionId tid : probes[ordinal].probe_transitions)
        {
            if (tid.index() < admission_task_.size())
            {
                admission_task_[tid.index()] = static_cast<int>(ordinal);
            }
        }
    }
    admission_net_ = &net;
    admission_net_transitions_ = net.num_transitions();
    admission_probes_ptr_ = probes.data();
    admission_probes_size_ = probes.size();
}

std::optional<bool> ISchedulerRule::job_admitted(const PolicyContext &context, std::size_t transition) const
{
    if (context.state == nullptr || context.probes.empty())
    {
        return std::nullopt;
    }
    ensure_admission_index(context.net, context.probes);
    if (transition >= admission_task_.size())
    {
        return std::nullopt;
    }
    const int ordinal = admission_task_[transition];
    if (ordinal < 0 || static_cast<std::size_t>(ordinal) >= context.probes.size())
    {
        return std::nullopt;
    }
    const JobClockProbe &probe = context.probes[static_cast<std::size_t>(ordinal)];
    const bool has_valid_entry =
        (probe.entry_place.is_valid() && probe.entry_place.index() < context.state->marking.size()) ||
        std::any_of(probe.entry_places.begin(), probe.entry_places.end(), [&](PlaceId ep) {
            return ep.is_valid() && ep.index() < context.state->marking.size();
        });
    if (!has_valid_entry && probe.admitted_places.empty())
    {
        return std::nullopt;
    }
    if (probe_admitted(probe, context.state->marking))
    {
        return true;
    }
    if (context.source_state != nullptr && transition != context.fired_transition &&
        transition < context.net.num_transitions())
    {
        const int idx = context.source_state->exec_index(transition);
        if (idx > 0 && context.source_state->zone.get_constraint(0, static_cast<std::size_t>(idx)) < 0)
        {
            return true;
        }
    }
    return false;
}

std::vector<PolicyBranch> ISchedulerRule::branches(const TransitionSet &struct_enabled, const petri::Net &net,
                                                   const PolicyContext &context) const
{
    std::vector<TransitionSet> actives = priority_branches(struct_enabled, net, *this, context);
    std::vector<PolicyBranch> out;
    out.reserve(actives.size());
    for (TransitionSet &active : actives)
    {
        out.push_back(PolicyBranch{std::move(active), {}});
    }
    return out;
}

int DefaultPtpnRule::effective_priority(const PolicyContext &context, std::size_t transition) const
{
    return context.net.transition(TransitionId{transition}).priority;
}

std::vector<PolicyBranch> combine_core_choices(const TransitionSet &control,
                                               const std::map<int, std::vector<CoreChoice>> &by_core)
{
    std::vector<PolicyBranch> combined(1);
    for (const auto &[core, choices] : by_core)
    {
        if (choices.empty())
        {
            throw std::invalid_argument("combine_core_choices: core " + std::to_string(core) +
                                        " has no feasible scheduling choice");
        }
        std::vector<PolicyBranch> next;
        next.reserve(combined.size() * choices.size());
        for (const PolicyBranch &prefix : combined)
        {
            for (const CoreChoice &choice : choices)
            {
                PolicyBranch branch;
                branch.active = prefix.active;
                branch.active.insert(branch.active.end(), choice.active.begin(), choice.active.end());
                branch.constraints = prefix.constraints;
                branch.constraints.insert(branch.constraints.end(), choice.constraints.begin(),
                                          choice.constraints.end());
                next.push_back(std::move(branch));
            }
        }
        combined = std::move(next);
    }

    for (PolicyBranch &branch : combined)
    {
        branch.active.insert(branch.active.end(), control.begin(), control.end());
        std::sort(branch.active.begin(), branch.active.end());
    }

    std::vector<PolicyBranch> unique;
    unique.reserve(combined.size());
    for (PolicyBranch &branch : combined)
    {
        if (std::find(unique.begin(), unique.end(), branch) == unique.end())
        {
            unique.push_back(std::move(branch));
        }
    }
    return unique;
}

TransitionSet structural_enabled(const petri::Net &net, std::span<const int> marking)
{
    TransitionSet enabled;
    const std::size_t nt = net.num_transitions();
    for (std::size_t t = 0; t < nt; ++t)
    {
        if (net.is_enabled(marking, TransitionId{t}))
        {
            enabled.push_back(t);
        }
    }
    return enabled;
}

std::vector<TransitionSet> priority_branches(const TransitionSet &struct_enabled, const petri::Net &net,
                                             const ISchedulerRule &rule, const PolicyContext &context,
                                             int capacity_override)
{
    struct ScoredTransition
    {
        std::size_t t = 0;
        int prio = 0;
    };
    struct CoreGroup
    {
        int core = kControlCore;
        std::vector<ScoredTransition> items;
    };

    std::vector<CoreGroup> per_core;
    per_core.reserve(8);
    for (const std::size_t t : struct_enabled)
    {
        if (!rule.admissible(context, t))
        {
            continue;
        }
        const int core = net.transition(TransitionId{t}).core;
        const int prio = rule.effective_priority(context, t);
        auto it = std::find_if(per_core.begin(), per_core.end(), [&](const CoreGroup &g) { return g.core == core; });
        if (it == per_core.end())
        {
            per_core.push_back(CoreGroup{core, {ScoredTransition{t, prio}}});
        }
        else
        {
            it->items.push_back(ScoredTransition{t, prio});
        }
    }
    std::sort(per_core.begin(), per_core.end(),
              [](const CoreGroup &a, const CoreGroup &b) { return a.core < b.core; });

    std::vector<TransitionSet> branches(1);
    for (CoreGroup &cg : per_core)
    {
        const int core = cg.core;
        auto &sorted = cg.items;
        std::sort(sorted.begin(), sorted.end(), [](const ScoredTransition &a, const ScoredTransition &b) {
            if (a.prio != b.prio)
            {
                return a.prio > b.prio;
            }
            return a.t < b.t;
        });

        std::vector<TransitionSet> choices;
        const int base_capacity = net.parallelism_of_core(core);
        const int capacity =
            (capacity_override > 0 && base_capacity > 0) ? std::min(base_capacity, capacity_override) : base_capacity;
        if (capacity <= 0)
        {
            const int max_priority = sorted.front().prio;
            TransitionSet top;
            top.reserve(sorted.size());
            for (const ScoredTransition &st : sorted)
            {
                if (st.prio == max_priority)
                {
                    top.push_back(st.t);
                }
                else
                {
                    break;
                }
            }
            choices.push_back(std::move(top));
        }
        else
        {
            TransitionSet locked_keep;
            std::size_t spin_occupied_slots = 0;

            // 1. Non-suspendable Core-Lock Law (T_NS) & NonPreemptive policy:
            //    a running non-suspendable transition (or any running transition under
            //    PreemptionMode::NonPreemptive) retains its core slot until it fires.
            if (context.running != nullptr)
            {
                for (const ScoredTransition &st : sorted)
                {
                    if (contains(*context.running, st.t) && rule.is_non_preemptive_transition(net, st.t))
                    {
                        locked_keep.push_back(st.t);
                    }
                }
            }

            // 2. Multicore RTOS SpinLock busy-occupancy & non-preemption across spinlock spans:
            //    - Any enabled same-core transition consuming a marked spinlock hold place stays
            //      non-preemptible across internal CS segment boundaries.
            //    - A task waiting at a spinlock request place holds its core busy while spinning
            //      for a remote lock holder, and acquires immediately once the lock becomes free.
            if (context.state != nullptr && !context.probes.empty())
            {
                const auto &marking = context.state->marking;
                for (const JobClockProbe &probe : context.probes)
                {
                    if (probe.core != core)
                    {
                        continue;
                    }
                    if (!probe.spin_hold_places.empty())
                    {
                        for (const PlaceId hp : probe.spin_hold_places)
                        {
                            if (!hp.is_valid() || hp.index() >= marking.size() || marking[hp.index()] <= 0)
                            {
                                continue;
                            }
                            for (const ScoredTransition &st : sorted)
                            {
                                if (net.pre_weight(hp, TransitionId{st.t}) > 0)
                                {
                                    locked_keep.push_back(st.t);
                                }
                            }
                        }
                    }
                    if (probe.spin_wait_places.empty())
                    {
                        continue;
                    }
                    bool at_spin_req = false;
                    for (const PlaceId wp : probe.spin_wait_places)
                    {
                        if (wp.is_valid() && wp.index() < marking.size() && marking[wp.index()] > 0)
                        {
                            at_spin_req = true;
                            break;
                        }
                    }
                    if (!at_spin_req)
                    {
                        continue;
                    }
                    bool acq_enabled = false;
                    for (const TransitionId acq : probe.spin_acquire_transitions)
                    {
                        const auto found = std::find_if(sorted.begin(), sorted.end(), [&](const ScoredTransition &st) {
                            return st.t == acq.index();
                        });
                        if (found != sorted.end())
                        {
                            acq_enabled = true;
                            locked_keep.push_back(acq.index());
                        }
                    }
                    if (!acq_enabled)
                    {
                        ++spin_occupied_slots;
                    }
                }
            }

            std::sort(locked_keep.begin(), locked_keep.end());
            locked_keep.erase(std::unique(locked_keep.begin(), locked_keep.end()), locked_keep.end());
            const std::size_t cap_sz = static_cast<std::size_t>(capacity);
            if (locked_keep.size() > cap_sz)
            {
                // Preserve highest-priority order if locked_keep exceeds core parallelism.
                TransitionSet capped;
                capped.reserve(cap_sz);
                for (const ScoredTransition &st : sorted)
                {
                    if (contains(locked_keep, st.t))
                    {
                        capped.push_back(st.t);
                        if (capped.size() == cap_sz)
                        {
                            break;
                        }
                    }
                }
                std::sort(capped.begin(), capped.end());
                locked_keep = std::move(capped);
            }

            const std::size_t effective_capacity = static_cast<std::size_t>(capacity) > spin_occupied_slots
                                                       ? static_cast<std::size_t>(capacity) - spin_occupied_slots
                                                       : 0;

            TransitionSet keep = locked_keep;
            std::vector<ScoredTransition> candidates;
            candidates.reserve(sorted.size() - std::min(sorted.size(), keep.size()));
            for (const ScoredTransition &st : sorted)
            {
                if (!contains(keep, st.t))
                {
                    candidates.push_back(st);
                }
            }

            const std::size_t free_slots = keep.size() >= effective_capacity ? 0 : effective_capacity - keep.size();
            std::vector<TransitionSet> fills;
            if (free_slots == 0)
            {
                fills.emplace_back();
            }
            else if (candidates.size() <= free_slots)
            {
                TransitionSet all_cands;
                all_cands.reserve(candidates.size());
                for (const ScoredTransition &st : candidates)
                {
                    all_cands.push_back(st.t);
                }
                fills.push_back(std::move(all_cands));
            }
            else
            {
                const int cutoff = candidates[free_slots - 1].prio;
                TransitionSet mandatory;
                std::vector<std::size_t> tied;
                for (const ScoredTransition &st : candidates)
                {
                    if (st.prio > cutoff)
                    {
                        mandatory.push_back(st.t);
                    }
                    else if (st.prio == cutoff)
                    {
                        tied.push_back(st.t);
                    }
                    else
                    {
                        break;
                    }
                }
                const std::size_t need = free_slots - mandatory.size();
                std::vector<std::size_t> current;
                std::vector<TransitionSet> tie_choices;
                if (rule.tie_mode() == petri::TieMode::Fifo)
                {
                    // Three-tier FIFO tie preference at cutoff priority:
                    //   1. Currently running transitions (works for both single-core and multi-core)
                    //   2. Already-admitted jobs (past entry_place or positive prior progress)
                    //   3. Queued/newly arrived jobs
                    std::vector<std::size_t> running_cutoff;
                    std::vector<std::size_t> admitted_cutoff;
                    std::vector<std::size_t> other_cutoff;
                    for (const std::size_t t : tied)
                    {
                        if (context.running != nullptr && contains(*context.running, t))
                        {
                            running_cutoff.push_back(t);
                            continue;
                        }
                        const std::optional<bool> admitted = rule.job_admitted(context, t);
                        if (admitted.has_value() && *admitted)
                        {
                            admitted_cutoff.push_back(t);
                        }
                        else
                        {
                            other_cutoff.push_back(t);
                        }
                    }
                    if (running_cutoff.size() >= need)
                    {
                        enumerate_combinations(running_cutoff, need, 0, current, tie_choices);
                    }
                    else if (running_cutoff.size() + admitted_cutoff.size() >= need)
                    {
                        const std::size_t rest = need - running_cutoff.size();
                        std::vector<TransitionSet> extra;
                        enumerate_combinations(admitted_cutoff, rest, 0, current, extra);
                        for (TransitionSet &subset : extra)
                        {
                            TransitionSet choice = running_cutoff;
                            choice.insert(choice.end(), subset.begin(), subset.end());
                            std::sort(choice.begin(), choice.end());
                            tie_choices.push_back(std::move(choice));
                        }
                    }
                    else
                    {
                        TransitionSet fixed = running_cutoff;
                        fixed.insert(fixed.end(), admitted_cutoff.begin(), admitted_cutoff.end());
                        const std::size_t rest = need - fixed.size();
                        std::vector<TransitionSet> extra;
                        enumerate_combinations(other_cutoff, rest, 0, current, extra);
                        for (TransitionSet &subset : extra)
                        {
                            TransitionSet choice = fixed;
                            choice.insert(choice.end(), subset.begin(), subset.end());
                            std::sort(choice.begin(), choice.end());
                            tie_choices.push_back(std::move(choice));
                        }
                    }
                }
                else
                {
                    enumerate_combinations(tied, need, 0, current, tie_choices);
                }
                for (TransitionSet &subset : tie_choices)
                {
                    TransitionSet fill = mandatory;
                    fill.insert(fill.end(), subset.begin(), subset.end());
                    std::sort(fill.begin(), fill.end());
                    fills.push_back(std::move(fill));
                }
            }

            for (TransitionSet &fill : fills)
            {
                TransitionSet choice = keep;
                choice.insert(choice.end(), fill.begin(), fill.end());
                std::sort(choice.begin(), choice.end());
                choices.push_back(std::move(choice));
            }
        }

        std::vector<TransitionSet> next;
        next.reserve(branches.size() * choices.size());
        for (const TransitionSet &prefix : branches)
        {
            for (const TransitionSet &choice : choices)
            {
                TransitionSet merged = prefix;
                merged.insert(merged.end(), choice.begin(), choice.end());
                std::sort(merged.begin(), merged.end());
                next.push_back(std::move(merged));
            }
        }
        branches = std::move(next);
    }

    std::sort(branches.begin(), branches.end());
    branches.erase(std::unique(branches.begin(), branches.end()), branches.end());
    return branches;
}

} // namespace ptpn::engine
