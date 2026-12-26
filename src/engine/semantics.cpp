// ============================================================================
// Module: engine/semantics.cpp
// Role:   Implements `ISchedulerRule` defaults (`job_admission_status`,
//         `job_admitted`, `branches`), `DefaultPtpnRule`, `structural_enabled`,
//         `combine_core_choices`, and per-core `priority_branches`.
// Key Formal Invariants:
//   - `job_admission_status` verifies `is_persistently_enabled` and
//     `!resets_on_preemption` before reading `source_state->zone`, classifying
//     zones into `NotAdmitted`, `PossiblyAdmitted` (0 == min h < max h), or
//     `DefinitelyAdmitted` (token past entry or min h > 0).
//   - `TieMode::Fifo` cutoff branching takes the exact union over all concrete
//     realizations of `PossiblyAdmitted` transitions, guaranteeing monotonicity
//     `Z1 <= Z2 => branches(Z1) <= branches(Z2)` for zone-inclusion subsumption.
//   - SpinLock slot accounting skips ISR probes (owned by `InterruptOverlayRule`),
//     evaluates each structured `SpinLockProbeSpan` independently, guards
//     against unadmitted lower-priority tasks hijacking running higher-priority
//     tasks, and caps `locked_keep` against `effective_capacity` so
//     `active + spinning <= capacity` always holds.
// ============================================================================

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

std::optional<AdmissionStatus> ISchedulerRule::job_admission_status(const PolicyContext &context,
                                                                    std::size_t transition) const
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
        return AdmissionStatus::DefinitelyAdmitted;
    }
    // Only consult prior execution clock progress when the transition stayed
    // persistently enabled across `fired_transition` and does not reset on preemption.
    if (context.source_state != nullptr && context.fired_transition != NO_TRANSITION &&
        context.fired_transition < context.net.num_transitions() && transition != context.fired_transition &&
        transition < context.net.num_transitions() &&
        context.net.is_persistently_enabled(context.source_state->marking, TransitionId{context.fired_transition},
                                            TransitionId{transition}) &&
        !resets_on_preemption(context.net, transition))
    {
        const int idx = context.source_state->exec_index(transition);
        if (idx > 0 && static_cast<std::size_t>(idx) < context.source_state->zone.size())
        {
            const std::size_t cidx = static_cast<std::size_t>(idx);
            // Canonical DBM bounds: D[0, cidx] = -min(h_t), D[cidx, 0] = max(h_t).
            if (context.source_state->zone.get_constraint(0, cidx) < 0)
            {
                return AdmissionStatus::DefinitelyAdmitted;
            }
            if (context.source_state->zone.get_constraint(cidx, 0) > 0)
            {
                return AdmissionStatus::PossiblyAdmitted;
            }
        }
    }
    return AdmissionStatus::NotAdmitted;
}

std::optional<bool> ISchedulerRule::job_admitted(const PolicyContext &context, std::size_t transition) const
{
    const std::optional<AdmissionStatus> status = job_admission_status(context, transition);
    if (!status.has_value())
    {
        return std::nullopt;
    }
    return *status == AdmissionStatus::DefinitelyAdmitted;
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
            const std::size_t cap_sz = static_cast<std::size_t>(capacity);
            TransitionSet locked_keep;
            std::size_t spin_occupied_slots = 0;

            // 1. Non-suspendable Core-Lock Law (T_NS) & NonPreemptive policy:
            //    a running non-suspendable transition (or any running transition under
            //    PreemptionMode::NonPreemptive) retains its core slot until it fires.
            //    Also record running count and minimum running priority on `core` to
            //    prevent unadmitted lower-priority spin-waiters from hijacking running tasks.
            std::size_t running_on_core_count = 0;
            int min_running_prio = std::numeric_limits<int>::max();
            if (context.running != nullptr)
            {
                for (const ScoredTransition &st : sorted)
                {
                    if (contains(*context.running, st.t))
                    {
                        ++running_on_core_count;
                        min_running_prio = std::min(min_running_prio, st.prio);
                        if (rule.is_non_preemptive_transition(net, st.t))
                        {
                            locked_keep.push_back(st.t);
                        }
                    }
                }
            }

            // 2. Multicore RTOS SpinLock busy-occupancy & non-preemption across spinlock spans:
            //    - ISR probes are skipped here because `InterruptOverlayRule` owns ISR spinlock
            //      slot accounting (preventing double-counting on `capacity >= 2` cores).
            //    - Each structured `SpinLockProbeSpan` (falling back to legacy flat vectors when
            //      `spin_spans` is empty) correlates its own wait places with its own acquire
            //      transitions and accounts for per-token spinning multiplicity `marking[wp]`.
            //    - Hold places keep same-core CS continuations non-preemptible (`locked_keep`).
            //    - Wait places only occupy spinning slots / lock acquire transitions when either
            //      (a) the task was already admitted/running on `core`, or
            //      (b) it can legitimately claim a slot without hijacking higher-priority running
            //          or non-preemptible transitions on `core`.
            if (context.state != nullptr && !context.probes.empty())
            {
                const auto &marking = context.state->marking;
                const auto for_each_span = [](const JobClockProbe &probe, const auto &fn) {
                    if (!probe.spin_spans.empty())
                    {
                        for (const SpinLockProbeSpan &span : probe.spin_spans)
                        {
                            fn(span);
                        }
                    }
                    else if (!probe.spin_wait_places.empty() || !probe.spin_hold_places.empty() ||
                             !probe.spin_acquire_transitions.empty())
                    {
                        SpinLockProbeSpan legacy;
                        legacy.wait_places = probe.spin_wait_places;
                        legacy.hold_places = probe.spin_hold_places;
                        legacy.acquire_transitions = probe.spin_acquire_transitions;
                        fn(legacy);
                    }
                };

                // 2a. Spinlock hold places: lock same-core critical-section continuations first.
                for (const JobClockProbe &probe : context.probes)
                {
                    if (probe.core != core || probe.is_isr)
                    {
                        continue;
                    }
                    for_each_span(probe, [&](const SpinLockProbeSpan &span) {
                        for (const PlaceId hp : span.hold_places)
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
                    });
                }
                std::sort(locked_keep.begin(), locked_keep.end());
                locked_keep.erase(std::unique(locked_keep.begin(), locked_keep.end()), locked_keep.end());

                // 2b. Spinlock wait places: evaluate each span independently, prioritizing
                //     already-admitted/running spinners ahead of newly arrived waiters.
                struct WaitSpanCandidate
                {
                    bool already_on_core = false;
                    bool entered_from_core = false;
                    bool acq_in_running = false;
                    int spin_prio = 0;
                    std::size_t spin_tokens = 0;
                    TransitionSet enabled_acqs;
                };
                std::vector<WaitSpanCandidate> wait_candidates;

                const bool fired_valid =
                    context.fired_transition != NO_TRANSITION && context.fired_transition < net.num_transitions();
                const bool fired_on_this_core =
                    fired_valid && net.transition(TransitionId{context.fired_transition}).core == core;
                const bool fired_off_core = fired_valid && !fired_on_this_core;

                std::size_t source_active_on_core = 0;
                if (context.source_state != nullptr)
                {
                    for (const std::size_t src_t : context.source_state->priority_enabled)
                    {
                        if (src_t < net.num_transitions() && net.transition(TransitionId{src_t}).core == core)
                        {
                            ++source_active_on_core;
                        }
                    }
                }

                for (const JobClockProbe &probe : context.probes)
                {
                    if (probe.core != core || probe.is_isr)
                    {
                        continue;
                    }
                    for_each_span(probe, [&](const SpinLockProbeSpan &span) {
                        if (span.wait_places.empty())
                        {
                            return;
                        }
                        std::vector<PlaceId> marked_wps;
                        for (const PlaceId wp : span.wait_places)
                        {
                            if (wp.is_valid() && wp.index() < marking.size() && marking[wp.index()] > 0 &&
                                std::find(marked_wps.begin(), marked_wps.end(), wp) == marked_wps.end())
                            {
                                marked_wps.push_back(wp);
                            }
                        }
                        if (marked_wps.empty())
                        {
                            return;
                        }

                        bool entered_from_core = false;
                        if (fired_on_this_core)
                        {
                            for (const PlaceId wp : marked_wps)
                            {
                                if (net.post_weight(TransitionId{context.fired_transition}, wp) > 0)
                                {
                                    entered_from_core = true;
                                    break;
                                }
                            }
                        }

                        bool acq_in_running = false;
                        if (context.running != nullptr)
                        {
                            for (const TransitionId acq : span.acquire_transitions)
                            {
                                if (acq.is_valid() && contains(*context.running, acq.index()))
                                {
                                    acq_in_running = true;
                                    break;
                                }
                            }
                        }

                        // Detect tokens freshly deposited into a wait place from off-core
                        // (e.g. control-core arrival or self-suspension wake-up) so they do
                        // not falsely inherit on-core spinning status.
                        bool all_fresh_from_off_core = fired_off_core && context.source_state != nullptr;
                        bool any_wp_marked_in_source = false;
                        if (context.source_state != nullptr)
                        {
                            for (const PlaceId wp : marked_wps)
                            {
                                const int prev = wp.index() < context.source_state->marking.size()
                                                     ? context.source_state->marking[wp.index()]
                                                     : 0;
                                if (prev > 0)
                                {
                                    any_wp_marked_in_source = true;
                                }
                                if (all_fresh_from_off_core && prev >= marking[wp.index()])
                                {
                                    all_fresh_from_off_core = false;
                                }
                            }
                        }

                        bool any_wp_in_admitted = false;
                        for (const PlaceId wp : marked_wps)
                        {
                            if (std::find(probe.admitted_places.begin(), probe.admitted_places.end(), wp) !=
                                probe.admitted_places.end())
                            {
                                any_wp_in_admitted = true;
                                break;
                            }
                        }

                        // A task was already occupying a core slot for spinning iff:
                        //   - it just transitioned into `wp` from a firing on this core, OR
                        //   - its acquire transition is already in `context.running`, OR
                        //   - in `source_state` it was already waiting at `wp` while `core`
                        //     had `< capacity` active transitions (i.e. a slot was spinning), OR
                        //   - at initial state (`source_state == nullptr`) `wp` is explicitly
                        //     marked as an admitted place.
                        const bool already_spinning_in_source = context.source_state != nullptr &&
                                                                source_active_on_core < cap_sz &&
                                                                !all_fresh_from_off_core && any_wp_marked_in_source;
                        const bool already_on_core =
                            entered_from_core || acq_in_running ||
                            (context.source_state != nullptr ? already_spinning_in_source : any_wp_in_admitted);

                        // Determine effective priority of this spin-wait span.
                        bool has_prio = false;
                        int spin_prio = std::numeric_limits<int>::min();
                        const bool job_clock_core = rule.uses_job_clocks_on_core(core);
                        for (const TransitionId acq : span.acquire_transitions)
                        {
                            if (!acq.is_valid() || acq.index() >= net.num_transitions())
                            {
                                continue;
                            }
                            const auto it = std::find_if(sorted.begin(), sorted.end(), [&](const ScoredTransition &st) {
                                return st.t == acq.index();
                            });
                            const int p = it != sorted.end()
                                              ? it->prio
                                              : (job_clock_core ? net.transition(acq).priority
                                                                : rule.effective_priority(context, acq.index()));
                            spin_prio = has_prio ? std::max(spin_prio, p) : p;
                            has_prio = true;
                        }
                        if (!has_prio)
                        {
                            for (const TransitionId tid : probe.probe_transitions)
                            {
                                if (!tid.is_valid() || tid.index() >= net.num_transitions() ||
                                    net.transition(tid).core != core)
                                {
                                    continue;
                                }
                                const int p = job_clock_core ? net.transition(tid).priority
                                                             : rule.effective_priority(context, tid.index());
                                spin_prio = has_prio ? std::max(spin_prio, p) : p;
                                has_prio = true;
                            }
                        }
                        if (!has_prio)
                        {
                            spin_prio = min_running_prio;
                        }

                        TransitionSet enabled_acqs;
                        for (const TransitionId acq : span.acquire_transitions)
                        {
                            if (!acq.is_valid())
                            {
                                continue;
                            }
                            const auto found =
                                std::find_if(sorted.begin(), sorted.end(), [&](const ScoredTransition &st) {
                                    return st.t == acq.index();
                                });
                            if (found == sorted.end())
                            {
                                continue;
                            }
                            bool consumes_marked_wp = (span.wait_places.size() == 1);
                            if (!consumes_marked_wp)
                            {
                                for (const PlaceId wp : marked_wps)
                                {
                                    if (net.pre_weight(wp, acq) > 0)
                                    {
                                        consumes_marked_wp = true;
                                        break;
                                    }
                                }
                            }
                            if (consumes_marked_wp)
                            {
                                enabled_acqs.push_back(acq.index());
                            }
                        }
                        std::sort(enabled_acqs.begin(), enabled_acqs.end());
                        enabled_acqs.erase(std::unique(enabled_acqs.begin(), enabled_acqs.end()), enabled_acqs.end());

                        // Count spinning multiplicity across marked wait places whose acquire
                        // transition is currently disabled (lock held remotely).
                        std::size_t spin_tokens = 0;
                        if (enabled_acqs.empty())
                        {
                            for (const PlaceId wp : marked_wps)
                            {
                                spin_tokens += static_cast<std::size_t>(marking[wp.index()]);
                            }
                        }
                        else if (marked_wps.size() > 1)
                        {
                            for (const PlaceId wp : marked_wps)
                            {
                                bool wp_has_enabled_acq = false;
                                for (const std::size_t acq_t : enabled_acqs)
                                {
                                    if (net.pre_weight(wp, TransitionId{acq_t}) > 0)
                                    {
                                        wp_has_enabled_acq = true;
                                        break;
                                    }
                                }
                                if (!wp_has_enabled_acq)
                                {
                                    spin_tokens += static_cast<std::size_t>(marking[wp.index()]);
                                }
                            }
                        }

                        wait_candidates.push_back(WaitSpanCandidate{already_on_core, entered_from_core, acq_in_running,
                                                                    spin_prio, spin_tokens, std::move(enabled_acqs)});
                    });
                }

                std::stable_sort(wait_candidates.begin(), wait_candidates.end(),
                                 [](const WaitSpanCandidate &a, const WaitSpanCandidate &b) {
                                     if (a.already_on_core != b.already_on_core)
                                     {
                                         return a.already_on_core;
                                     }
                                     return a.spin_prio > b.spin_prio;
                                 });

                for (const WaitSpanCandidate &wc : wait_candidates)
                {
                    // Guard: if all `cap_sz` slots are already occupied by strictly
                    // higher-priority running transitions, a waiting task that did not
                    // just enter from `core` cannot hijack a running task.
                    if (running_on_core_count >= cap_sz && !wc.entered_from_core && !wc.acq_in_running &&
                        wc.spin_prio < min_running_prio)
                    {
                        continue;
                    }
                    if (!wc.already_on_core)
                    {
                        // Unadmitted waiters cannot preempt non-preemptible `locked_keep`
                        // transitions or beat `>= cap_sz` strictly higher-priority ready tasks.
                        if (locked_keep.size() + spin_occupied_slots >= cap_sz)
                        {
                            continue;
                        }
                        std::size_t strictly_higher_ready = 0;
                        for (const ScoredTransition &st : sorted)
                        {
                            if (st.prio > wc.spin_prio && !contains(wc.enabled_acqs, st.t))
                            {
                                ++strictly_higher_ready;
                            }
                        }
                        if (strictly_higher_ready + spin_occupied_slots >= cap_sz)
                        {
                            continue;
                        }
                    }

                    if (wc.already_on_core)
                    {
                        for (const std::size_t acq_t : wc.enabled_acqs)
                        {
                            if (std::find(locked_keep.begin(), locked_keep.end(), acq_t) == locked_keep.end())
                            {
                                locked_keep.push_back(acq_t);
                            }
                        }
                    }
                    if (wc.spin_tokens > 0)
                    {
                        if (wc.already_on_core)
                        {
                            spin_occupied_slots = std::min(cap_sz, spin_occupied_slots + wc.spin_tokens);
                        }
                        else
                        {
                            const std::size_t avail = cap_sz > locked_keep.size() + spin_occupied_slots
                                                          ? cap_sz - locked_keep.size() - spin_occupied_slots
                                                          : 0;
                            spin_occupied_slots += std::min(wc.spin_tokens, avail);
                        }
                    }
                }
            }

            // Compute remaining schedulable capacity AFTER busy-spinning occupancy FIRST,
            // then cap `locked_keep` to `effective_capacity` so active + spinning <= capacity.
            const std::size_t effective_capacity = cap_sz > spin_occupied_slots ? cap_sz - spin_occupied_slots : 0;

            std::sort(locked_keep.begin(), locked_keep.end());
            locked_keep.erase(std::unique(locked_keep.begin(), locked_keep.end()), locked_keep.end());
            if (locked_keep.size() > effective_capacity)
            {
                // Preserve highest-priority order when locked transitions exceed effective capacity.
                TransitionSet capped;
                capped.reserve(effective_capacity);
                for (const ScoredTransition &st : sorted)
                {
                    if (contains(locked_keep, st.t))
                    {
                        if (capped.size() == effective_capacity)
                        {
                            break;
                        }
                        capped.push_back(st.t);
                    }
                }
                std::sort(capped.begin(), capped.end());
                locked_keep = std::move(capped);
            }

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
                    // Exact monotone four-bucket FIFO tie preference at cutoff priority:
                    //   Tier 1 (`running_cutoff`): currently running transitions
                    //   Tier 2 (`def_admitted`):   definitely admitted (past entry or min_Z h > 0)
                    //   Mixed  (`poss_admitted`):  mixed source zone (min_Z h == 0 < max_Z h);
                    //                              concretely Tier 2 when h > 0, Tier 3 when h == 0
                    //   Tier 3 (`other_cutoff`):   queued / newly arrived (h == 0 or no probe)
                    //
                    // Soundness & monotonicity proof:
                    // Taking the union of exact concrete 3-tier FIFO selections over every
                    // concrete positive-progress subset S <= poss_admitted yields:
                    //   - |R| >= need:                C(R, need)
                    //   - |R| < need, |D| >= rest:    R u C(D u P, rest)
                    //   - |R| < need, |D| < rest:
                    //       (if |D| + |P| >= rest: R u C(D u P, rest))
                    //       u (R u D u C(P u O, rest - |D|))
                    // For any zone inclusion Z1 <= Z2, transitions can only migrate D -> P
                    // or O -> P; every concrete realization S1 <= P1 maps to
                    // S2 = (D1 \ D2) u S1 <= P2 with identical Tiers 2 and 3, proving
                    // Z1 <= Z2 => branches(Z1) <= branches(Z2).
                    //
                    // Limitation / future extension:
                    // Closed DBMs lack strict `<` bounds, so the `h > 0` sub-regime cannot
                    // tighten `0 < h_t` directly on the branch zone; adding strict DBM
                    // inequality bits will allow attaching exact `h_t == 0` vs `h_t > 0`
                    // zone splits alongside each cutoff branch.
                    std::vector<std::size_t> running_cutoff;
                    std::vector<std::size_t> def_admitted;
                    std::vector<std::size_t> poss_admitted;
                    std::vector<std::size_t> other_cutoff;
                    for (const std::size_t t : tied)
                    {
                        if (context.running != nullptr && contains(*context.running, t))
                        {
                            running_cutoff.push_back(t);
                            continue;
                        }
                        const std::optional<AdmissionStatus> status = rule.job_admission_status(context, t);
                        if (status.has_value() && *status == AdmissionStatus::DefinitelyAdmitted)
                        {
                            def_admitted.push_back(t);
                        }
                        else if (status.has_value() && *status == AdmissionStatus::PossiblyAdmitted)
                        {
                            poss_admitted.push_back(t);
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
                    else
                    {
                        const std::size_t rest = need - running_cutoff.size();
                        if (def_admitted.size() + poss_admitted.size() >= rest)
                        {
                            std::vector<std::size_t> tier2_pool = def_admitted;
                            tier2_pool.insert(tier2_pool.end(), poss_admitted.begin(), poss_admitted.end());
                            std::sort(tier2_pool.begin(), tier2_pool.end());
                            std::vector<TransitionSet> extra;
                            enumerate_combinations(tier2_pool, rest, 0, current, extra);
                            for (TransitionSet &subset : extra)
                            {
                                TransitionSet choice = running_cutoff;
                                choice.insert(choice.end(), subset.begin(), subset.end());
                                std::sort(choice.begin(), choice.end());
                                tie_choices.push_back(std::move(choice));
                            }
                        }
                        if (def_admitted.size() < rest)
                        {
                            TransitionSet fixed = running_cutoff;
                            fixed.insert(fixed.end(), def_admitted.begin(), def_admitted.end());
                            const std::size_t rem = rest - def_admitted.size();
                            std::vector<std::size_t> tier3_pool = poss_admitted;
                            tier3_pool.insert(tier3_pool.end(), other_cutoff.begin(), other_cutoff.end());
                            std::sort(tier3_pool.begin(), tier3_pool.end());
                            std::vector<TransitionSet> extra;
                            enumerate_combinations(tier3_pool, rem, 0, current, extra);
                            for (TransitionSet &subset : extra)
                            {
                                TransitionSet choice = fixed;
                                choice.insert(choice.end(), subset.begin(), subset.end());
                                std::sort(choice.begin(), choice.end());
                                tie_choices.push_back(std::move(choice));
                            }
                        }
                        if (tie_choices.size() > 1)
                        {
                            std::sort(tie_choices.begin(), tie_choices.end());
                            tie_choices.erase(std::unique(tie_choices.begin(), tie_choices.end()), tie_choices.end());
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
