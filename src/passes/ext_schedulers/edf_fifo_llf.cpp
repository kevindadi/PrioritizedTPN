// ============================================================================
// Module: passes/ext_schedulers/edf_fifo_llf.cpp
// Role:   Implements `EdfRule`, `FifoRule`, and `LlfRule` symbolic branch
//         selection, synchronous exact-boundary firing-order gating
//         (`allow_fire`), and single-job-in-flight overlap rejection
//         (`on_transition_fired`).
// Key Formal Invariants:
//   1. Exact-boundary `R_i == T_i` ordering (`allow_release_fire`): suppresses a
//      job-releasing transition ONLY when the target task is already in flight
//      AND has an active completion transition `c` pinned to its exact upper
//      bound (`h_c == latest`) in the post-guard DBM `fired`. Genuine overruns
//      (`h_c < latest` or suspended `c`) remain enabled so `on_transition_fired`
//      cleanly detects and rejects overlapping releases.
//   2. Control-transition max-priority filtering (`partition_enabled_transitions`):
//      control transitions (`core < 0`) are filtered per negative core to those
//      attaining maximum static priority, matching `engine::priority_branches`
//      and `CompositeCoreSchedulerRule`.
//   3. `TieMode::Fifo` point-tie stickiness (`EdfRule`, `LlfRule`): skips
//      preemption of an already-running candidate `r` by `cand` when the zone
//      entails an exact point tie (`D_r - r_r == D_c - r_c` for EDF; `chi_r ==
//      chi_c` for LLF). Monotone under zone inclusion `Z1 <= Z2` because any
//      superset zone `Z2` cannot introduce a tighter point equality than `Z1`.
//      Strict `<` tie-breaking over non-point mixed zones requires strict DBM
//      inequality bits (left as future work).
//   4. Local-event discrete LLF compositionality (`LlfRule::branches`):
//      re-evaluates LLF on `core` ONLY when `core` experiences a local
//      scheduling event (`fired_core == core` or `core`'s structurally enabled
//      task transition set changed from `source_state`). Remote-core firings
//      never perturb `core`'s active task, avoiding continuous-time Zeno
//      thrashing and preserving soundness of `--reduction cone` / `screen`.
//      (Oh-Yang MLLF extension: add `chi_o - chi_c <= 0` invariants in
//      `StateClassExplorer::time_elapse()` plus synthetic switch events at `t*`.)
// ============================================================================

#include "passes/ext_schedulers/edf_fifo_llf.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "common/result.h"
#include "engine/dbm/dbm_simd.h"
#include "passes/ext_schedulers/policy_common.h"

namespace ptpn::passes::ext
{

namespace
{

/// Returns true if firing `transition` at `marking` completes a full entry
/// barrier for `task` (always true for single-entry tasks; for conjunctive
/// AND-join tasks, true iff every entry place will be marked after firing).
bool transition_completes_entry_release(const lower::TaskTrace &task, std::span<const int> marking,
                                        std::size_t transition, const petri::Net &net)
{
    if (task.entry_places.size() <= 1)
    {
        return true;
    }
    for (const PlaceId ep : task.entry_places)
    {
        if (!ep.is_valid())
        {
            return false;
        }
        const int cur = ep.index() < marking.size() ? marking[ep.index()] : 0;
        const int post = net.post_weight(TransitionId{transition}, ep);
        if (cur + post <= 0)
        {
            return false;
        }
    }
    return true;
}

/// Returns true iff `task` has an active completion transition `c != firing_transition`
/// currently in `elapsed.priority_enabled` whose execution clock is pinned to its exact
/// upper bound `latest` in the post-guard DBM `fired`.
bool has_pinned_urgent_completion(const lower::TaskTrace &task, const engine::StateClass &elapsed,
                                  const engine::DBM &fired, std::size_t firing_transition, const petri::Net &net)
{
    for (const TransitionId c : task.completion_transitions)
    {
        if (!c.is_valid() || c.index() == firing_transition || c.index() >= net.num_transitions())
        {
            continue;
        }
        if (!engine::contains(elapsed.priority_enabled, c.index()))
        {
            continue;
        }
        const int latest = net.transition(c).time_interval.effective_latest();
        if (latest == kInfTime || latest == engine::INF_TIME)
        {
            continue;
        }
        const int c_idx = elapsed.exec_index(c.index());
        if (c_idx <= 0 || static_cast<std::size_t>(c_idx) >= fired.size())
        {
            continue;
        }
        const std::size_t ci = static_cast<std::size_t>(c_idx);
        if (fired.get_constraint(ci, 0) == latest && fired.get_constraint(0, ci) == -latest)
        {
            return true;
        }
    }
    return false;
}

/// Synchronous exact-boundary `R_i == T_i` firing-order gate shared by EDF, FIFO,
/// and LLF. Suppresses the spurious `t = T_i^+` release-before-`t = T_i^-` urgent
/// completion interleaving while leaving genuine job overruns (`h_c < latest` or
/// suspended `c`) enabled for clean detection by `on_transition_fired`.
bool allow_release_fire(const std::vector<lower::TaskTrace> &tasks,
                        const std::vector<int> &task_of_release_transition, const engine::StateClass &elapsed,
                        const engine::DBM &fired, std::size_t transition, const petri::Net &net)
{
    const int rt = transition < task_of_release_transition.size() ? task_of_release_transition[transition] : -1;
    if (rt >= 0 && rt < static_cast<int>(tasks.size()))
    {
        const lower::TaskTrace &task = tasks[static_cast<std::size_t>(rt)];
        if (task_is_in_flight(task, elapsed.marking) &&
            transition_completes_entry_release(task, elapsed.marking, transition, net) &&
            has_pinned_urgent_completion(task, elapsed, fired, transition, net))
        {
            return false;
        }
    }
    if (transition >= net.num_transitions())
    {
        return true;
    }
    for (const petri::PlaceArc &arc : net.post_arcs(TransitionId{transition}))
    {
        for (const lower::TaskTrace &task : tasks)
        {
            const bool posts_to_entry = !task.entry_places.empty()
                                            ? std::find(task.entry_places.begin(), task.entry_places.end(),
                                                        arc.place) != task.entry_places.end()
                                            : (arc.place == task.entry_place);
            if (!posts_to_entry)
            {
                continue;
            }
            const bool is_own_completion =
                std::find(task.completion_transitions.begin(), task.completion_transitions.end(),
                          TransitionId{transition}) != task.completion_transitions.end();
            if (!is_own_completion && task_is_in_flight(task, elapsed.marking) &&
                transition_completes_entry_release(task, elapsed.marking, transition, net) &&
                has_pinned_urgent_completion(task, elapsed, fired, transition, net))
            {
                return false;
            }
        }
    }
    return true;
}

void check_release_or_entry_overlap(const char *label, const std::vector<lower::TaskTrace> &tasks,
                                    const std::vector<int> &task_of_release_transition,
                                    const engine::StateClass &source, std::size_t transition, const petri::Net &net)
{
    const int rt = transition < task_of_release_transition.size() ? task_of_release_transition[transition] : -1;
    if (rt >= 0 && rt < static_cast<int>(tasks.size()) &&
        task_is_in_flight(tasks[static_cast<std::size_t>(rt)], source.marking) &&
        transition_completes_entry_release(tasks[static_cast<std::size_t>(rt)], source.marking, transition, net))
    {
        throw UnsupportedClassError(std::string(label) + " job layout is ambiguous: task '" +
                                        tasks[static_cast<std::size_t>(rt)].name +
                                        "' released a new periodic job while the previous job was still in flight",
                                    "task:" + tasks[static_cast<std::size_t>(rt)].name);
    }
    if (transition >= net.num_transitions())
    {
        return;
    }
    for (const petri::PlaceArc &arc : net.post_arcs(TransitionId{transition}))
    {
        for (const lower::TaskTrace &task : tasks)
        {
            const bool posts_to_entry = !task.entry_places.empty()
                                            ? std::find(task.entry_places.begin(), task.entry_places.end(),
                                                        arc.place) != task.entry_places.end()
                                            : (arc.place == task.entry_place);
            if (!posts_to_entry)
            {
                continue;
            }
            const bool is_own_completion =
                std::find(task.completion_transitions.begin(), task.completion_transitions.end(),
                          TransitionId{transition}) != task.completion_transitions.end();
            if (!is_own_completion && task_is_in_flight(task, source.marking) &&
                transition_completes_entry_release(task, source.marking, transition, net))
            {
                throw UnsupportedClassError(std::string(label) + " job layout is ambiguous: task '" + task.name +
                                                "' received a new release while the previous job was still in flight",
                                            "task:" + task.name);
            }
            if (!is_own_completion && task.entry_places.size() > 1 && arc.place.is_valid() &&
                arc.place.index() < source.marking.size() && source.marking[arc.place.index()] > 0)
            {
                throw UnsupportedClassError(
                    std::string(label) + " job layout is ambiguous: task '" + task.name +
                        "' received a duplicate join input while a prior input token was still waiting",
                    "task:" + task.name);
            }
        }
    }
}

bool has_enabled_suspend_step(const lower::TaskTrace &task, const petri::Net &net, std::span<const int> marking)
{
    for (const TransitionId st : task.suspend_transitions)
    {
        if (st.is_valid() && net.is_enabled(marking, st))
        {
            return true;
        }
    }
    return false;
}

/// Partitions `struct_enabled` into max-priority-filtered control transitions
/// (`core < 0`, matching `engine::priority_branches` for `capacity <= 0`) and
/// per-task real-core transitions.
void partition_enabled_transitions(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                   const std::vector<lower::TaskTrace> &tasks,
                                   const std::vector<int> &task_of_transition,
                                   const std::vector<int> &task_of_periodic_transition, std::span<const int> marking,
                                   const char *label, engine::TransitionSet &control,
                                   std::vector<engine::TransitionSet> &enabled_per_task)
{
    std::map<int, engine::TransitionSet> control_by_core;
    for (const std::size_t transition : struct_enabled)
    {
        const int core = net.transition(TransitionId{transition}).core;
        if (core < 0)
        {
            const int periodic_task =
                transition < task_of_periodic_transition.size() ? task_of_periodic_transition[transition] : -1;
            if (periodic_task >= 0)
            {
                const lower::TaskTrace &task = tasks[static_cast<std::size_t>(periodic_task)];
                if (task.exit_place.is_valid() && task.exit_place.index() < marking.size() &&
                    marking[task.exit_place.index()] > 0)
                {
                    continue;
                }
            }
            control_by_core[core].push_back(transition);
            continue;
        }
        const int ordinal = transition < task_of_transition.size() ? task_of_transition[transition] : -1;
        if (ordinal < 0)
        {
            throw std::invalid_argument(std::string(label) + " cannot schedule real-core transition T" +
                                        std::to_string(transition) + " because it does not belong to a task chain");
        }
        enabled_per_task[static_cast<std::size_t>(ordinal)].push_back(transition);
    }

    // Apply max-priority filtering to every negative (control) core group so custom
    // priorities on non-collapsed Fork/Join control transitions match `DefaultPtpnRule`.
    for (const auto &[ctrl_core, group] : control_by_core)
    {
        (void)ctrl_core;
        int max_prio = std::numeric_limits<int>::min();
        for (const std::size_t t : group)
        {
            max_prio = std::max(max_prio, net.transition(TransitionId{t}).priority);
        }
        for (const std::size_t t : group)
        {
            if (net.transition(TransitionId{t}).priority == max_prio)
            {
                control.push_back(t);
            }
        }
    }
    std::sort(control.begin(), control.end());
}

} // namespace

EdfRule::EdfRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    ReleaseClassOptions options;
    options.label = "EDF";
    options.require_deadline = true;
    options.allow_dependencies = true;
    ReleaseTaskIndex index = build_release_task_index(net, trace, options);
    tasks_ = std::move(index.tasks);
    task_of_transition_ = std::move(index.task_of_transition);
    task_of_periodic_transition_ = std::move(index.task_of_periodic_transition);
    task_of_release_transition_ = std::move(index.task_of_release_transition);
}

int EdfRule::effective_priority(const engine::PolicyContext & /*context*/, std::size_t /*transition*/) const
{
    throw std::logic_error("EDF does not have a scalar static priority; scheduling is represented by "
                           "release clocks and deadline-order branches");
}

bool EdfRule::allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                         const petri::Net &net) const
{
    return allow_release_fire(tasks_, task_of_release_transition_, elapsed, fired, transition, net);
}

void EdfRule::on_transition_fired(const engine::StateClass &source, std::size_t transition, const petri::Net &net) const
{
    check_release_or_entry_overlap("EDF", tasks_, task_of_release_transition_, source, transition, net);
}

std::vector<engine::PolicyBranch> EdfRule::branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                                    const engine::PolicyContext &context) const
{
    if (context.state == nullptr)
    {
        throw std::invalid_argument("EDF branch selection requires a prepared state class with release clocks");
    }
    const engine::StateClass &state = *context.state;
    if (state.marking.size() != net.num_places())
    {
        throw std::invalid_argument("EDF state marking does not match the net");
    }
    if (state.release_clock_of_task.size() < tasks_.size())
    {
        throw std::invalid_argument("EDF state does not carry the release-clock layout for every task");
    }

    // Map local task ordinal -> global probe ordinal (equal when un-sliced, matched by name when sliced).
    std::vector<std::size_t> probe_ordinal(tasks_.size());
    for (std::size_t i = 0; i < tasks_.size(); ++i)
    {
        probe_ordinal[i] = i;
        if (!context.probes.empty() && (i >= context.probes.size() || context.probes[i].name != tasks_[i].name))
        {
            for (std::size_t p = 0; p < context.probes.size(); ++p)
            {
                if (context.probes[p].name == tasks_[i].name)
                {
                    probe_ordinal[i] = p;
                    break;
                }
            }
        }
    }

    engine::TransitionSet control;
    std::vector<engine::TransitionSet> enabled_per_task(tasks_.size());
    partition_enabled_transitions(struct_enabled, net, tasks_, task_of_transition_, task_of_periodic_transition_,
                                  state.marking, "EDF", control, enabled_per_task);

    std::map<int, std::vector<std::size_t>> candidates_by_core;
    std::map<int, std::size_t> locked_by_core;
    for (std::size_t ordinal = 0; ordinal < tasks_.size(); ++ordinal)
    {
        const std::size_t chain_tokens = count_task_tokens(tasks_[ordinal], state.marking);
        if (chain_tokens > 1)
        {
            throw UnsupportedClassError("EDF job layout is ambiguous: task '" + tasks_[ordinal].name + "' has " +
                                            std::to_string(chain_tokens) +
                                            " tokens in its task chain; the supported class allows one job per task "
                                            "(a periodic release fired while the previous job was still in flight)",
                                        "task:" + tasks_[ordinal].name);
        }
        const bool in_flight = task_is_in_flight(tasks_[ordinal], state.marking);
        const bool has_enabled = !enabled_per_task[ordinal].empty();
        if (in_flight && !has_enabled)
        {
            if (has_enabled_suspend_step(tasks_[ordinal], net, state.marking))
            {
                continue;
            }
            throw std::invalid_argument("EDF job layout is ambiguous: in-flight task '" + tasks_[ordinal].name +
                                        "' has no structurally enabled chain transition");
        }
        if (!in_flight && has_enabled)
        {
            throw std::invalid_argument("EDF job layout is ambiguous: task '" + tasks_[ordinal].name +
                                        "' has an enabled chain transition but no in-flight job/release clock");
        }
        if (in_flight)
        {
            candidates_by_core[tasks_[ordinal].core].push_back(ordinal);
            if (context.running != nullptr)
            {
                for (const std::size_t t : enabled_per_task[ordinal])
                {
                    if (engine::contains(*context.running, t) && !net.transition(TransitionId{t}).suspendable)
                    {
                        locked_by_core[tasks_[ordinal].core] = ordinal;
                        break;
                    }
                }
            }
        }
    }

    if (candidates_by_core.empty())
    {
        std::sort(control.begin(), control.end());
        return {engine::PolicyBranch{std::move(control), {}}};
    }

    std::map<int, std::vector<engine::CoreChoice>> choices_by_core;
    for (const auto &[core, candidates] : candidates_by_core)
    {
        if (const auto lock_it = locked_by_core.find(core); lock_it != locked_by_core.end())
        {
            engine::CoreChoice choice;
            choice.active = enabled_per_task[lock_it->second];
            std::sort(choice.active.begin(), choice.active.end());
            choices_by_core[core].push_back(std::move(choice));
            continue;
        }
        std::optional<std::size_t> running_task;
        if (context.running != nullptr)
        {
            for (const std::size_t ordinal : candidates)
            {
                for (const std::size_t t : enabled_per_task[ordinal])
                {
                    if (engine::contains(*context.running, t))
                    {
                        running_task = ordinal;
                        break;
                    }
                }
                if (running_task.has_value())
                {
                    break;
                }
            }
        }
        const int run_clock = (tie_mode() == petri::TieMode::Fifo && running_task.has_value())
                                  ? state.release_index(probe_ordinal[*running_task])
                                  : -1;

        std::vector<engine::CoreChoice> choices;
        choices.reserve(candidates.size());
        for (const std::size_t candidate : candidates)
        {
            const std::size_t cand_probe = probe_ordinal[candidate];
            const int candidate_clock = state.release_index(cand_probe);
            if (candidate_clock <= 0)
            {
                throw std::invalid_argument("EDF state is missing the release clock of in-flight task '" +
                                            task_name_or_ordinal(tasks_, candidate) + "'");
            }

            // `TieMode::Fifo` point-tie stickiness: if `running_task` and `candidate`
            // have identical remaining deadlines everywhere in `state.zone`
            // (`D_r - r_r == D_c - r_c`, i.e., `r_r - r_c == D_r - D_c`), keep the
            // currently running task without spurious tie preemption.
            // Sound & monotone under zone inclusion (`Z1 <= Z2`); strict `<` splitting
            // over non-point mixed zones requires strict DBM inequality bits.
            if (run_clock > 0 && candidate != *running_task)
            {
                const long long diff_rc = static_cast<long long>(tasks_[*running_task].deadline) -
                                          static_cast<long long>(tasks_[candidate].deadline);
                if (diff_rc > -static_cast<long long>(engine::INF_TIME) &&
                    diff_rc < static_cast<long long>(engine::INF_TIME))
                {
                    const int d_rc = static_cast<int>(diff_rc);
                    const std::size_t rc = static_cast<std::size_t>(run_clock);
                    const std::size_t cc = static_cast<std::size_t>(candidate_clock);
                    if (state.zone.get_constraint(rc, cc) == d_rc && state.zone.get_constraint(cc, rc) == -d_rc)
                    {
                        continue;
                    }
                }
            }

            // Exact O(k) feasibility check on canonical DBM: all new edges share target
            // `candidate_clock` (x_other - x_cand <= bound), so a simple negative cycle
            // can traverse at most one new edge.
            std::vector<engine::BranchConstraint> constraints;
            constraints.reserve(candidates.size() > 0 ? candidates.size() - 1 : 0);
            bool feasible = true;
            for (const std::size_t other : candidates)
            {
                if (other == candidate)
                {
                    continue;
                }
                const std::size_t other_probe = probe_ordinal[other];
                const int other_clock = state.release_index(other_probe);
                if (other_clock <= 0)
                {
                    throw std::invalid_argument("EDF state is missing the release clock of in-flight task '" +
                                                task_name_or_ordinal(tasks_, other) + "'");
                }
                const long long bound =
                    static_cast<long long>(tasks_[other].deadline) - static_cast<long long>(tasks_[candidate].deadline);
                if (bound < std::numeric_limits<int>::min() || bound > std::numeric_limits<int>::max())
                {
                    throw std::invalid_argument("EDF deadline difference does not fit in an int");
                }
                const int rev = state.zone.get_constraint(static_cast<std::size_t>(candidate_clock),
                                                          static_cast<std::size_t>(other_clock));
                if (rev != engine::INF_TIME &&
                    engine::detail::add_bound_exact(rev, static_cast<int>(bound)) < 0)
                {
                    feasible = false;
                    break;
                }
                constraints.push_back(engine::BranchConstraint{cand_probe, other_probe, static_cast<int>(bound)});
            }
            if (!feasible)
            {
                continue;
            }

            engine::CoreChoice choice;
            choice.active = enabled_per_task[candidate];
            std::sort(choice.active.begin(), choice.active.end());
            choice.constraints = std::move(constraints);
            choices.push_back(std::move(choice));
        }

        if (choices.empty())
        {
            throw std::runtime_error("EDF deadline ordering is inconsistent with the state zone on core " +
                                     std::to_string(core) + ": no candidate can be earliest");
        }
        choices_by_core.emplace(core, std::move(choices));
    }

    return engine::combine_core_choices(control, choices_by_core);
}

FifoRule::FifoRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    ReleaseClassOptions options;
    options.label = "FIFO";
    options.require_deadline = false;
    options.use_cpu_places = true;
    ReleaseTaskIndex index = build_release_task_index(net, trace, options);
    tasks_ = std::move(index.tasks);
    task_of_transition_ = std::move(index.task_of_transition);
    task_of_periodic_transition_ = std::move(index.task_of_periodic_transition);
    task_of_release_transition_ = std::move(index.task_of_release_transition);
}

int FifoRule::effective_priority(const engine::PolicyContext & /*context*/, std::size_t /*transition*/) const
{
    throw std::logic_error("FIFO does not have a scalar static priority; scheduling is represented by "
                           "release clocks and arrival-order branches");
}

bool FifoRule::allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                          const petri::Net &net) const
{
    return allow_release_fire(tasks_, task_of_release_transition_, elapsed, fired, transition, net);
}

void FifoRule::on_transition_fired(const engine::StateClass &source, std::size_t transition,
                                   const petri::Net &net) const
{
    check_release_or_entry_overlap("FIFO", tasks_, task_of_release_transition_, source, transition, net);
}

std::vector<engine::PolicyBranch> FifoRule::branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                                     const engine::PolicyContext &context) const
{
    if (context.state == nullptr)
    {
        throw std::invalid_argument("FIFO branch selection requires a prepared state class with release clocks");
    }
    const engine::StateClass &state = *context.state;
    if (state.marking.size() != net.num_places())
    {
        throw std::invalid_argument("FIFO state marking does not match the net");
    }
    if (state.release_clock_of_task.size() < tasks_.size())
    {
        throw std::invalid_argument("FIFO state does not carry the release-clock layout for every task");
    }

    std::vector<std::size_t> probe_ordinal(tasks_.size());
    for (std::size_t i = 0; i < tasks_.size(); ++i)
    {
        probe_ordinal[i] = i;
        if (!context.probes.empty() && (i >= context.probes.size() || context.probes[i].name != tasks_[i].name))
        {
            for (std::size_t p = 0; p < context.probes.size(); ++p)
            {
                if (context.probes[p].name == tasks_[i].name)
                {
                    probe_ordinal[i] = p;
                    break;
                }
            }
        }
    }

    engine::TransitionSet control;
    std::vector<engine::TransitionSet> enabled_per_task(tasks_.size());
    partition_enabled_transitions(struct_enabled, net, tasks_, task_of_transition_, task_of_periodic_transition_,
                                  state.marking, "FIFO", control, enabled_per_task);

    std::map<int, std::vector<std::size_t>> pending_by_core;
    std::map<int, std::size_t> running_by_core;
    for (std::size_t ordinal = 0; ordinal < tasks_.size(); ++ordinal)
    {
        const lower::TaskTrace &task = tasks_[ordinal];
        const std::size_t chain_tokens = count_task_tokens(task, state.marking);
        if (chain_tokens > 1)
        {
            throw UnsupportedClassError("FIFO job layout is ambiguous: task '" + task.name + "' has " +
                                            std::to_string(chain_tokens) +
                                            " tokens in its task chain; the supported class allows one job per task "
                                            "(a periodic release fired while the previous job was still in flight)",
                                        "task:" + task.name);
        }

        const bool in_flight = task_is_in_flight(task, state.marking);
        const bool has_enabled = !enabled_per_task[ordinal].empty();
        if (!in_flight)
        {
            if (has_enabled)
            {
                throw std::invalid_argument("FIFO job layout is ambiguous: task '" + task.name +
                                            "' has an enabled chain transition but no in-flight job/release clock");
            }
            continue;
        }

        const bool at_entry = task.entry_place.is_valid() && task.entry_place.index() < state.marking.size() &&
                              state.marking[task.entry_place.index()] > 0;
        bool continuing = false;
        if (context.running != nullptr)
        {
            for (const std::size_t t : enabled_per_task[ordinal])
            {
                if (engine::contains(*context.running, t))
                {
                    continuing = true;
                    break;
                }
            }
        }
        if (at_entry && !continuing)
        {
            pending_by_core[task.core].push_back(ordinal);
            continue;
        }

        const auto [it, inserted] = running_by_core.emplace(task.core, ordinal);
        if (!inserted)
        {
            throw UnsupportedClassError("FIFO supported class allows at most one running job per real core; tasks '" +
                                            tasks_[it->second].name + "' and '" + task.name +
                                            "' both have a job past the task entry on core " +
                                            std::to_string(task.core),
                                        "task:" + task.name);
        }
    }

    std::map<int, std::vector<engine::CoreChoice>> choices_by_core;
    for (const auto &[core, ordinal] : running_by_core)
    {
        if (enabled_per_task[ordinal].empty())
        {
            throw std::invalid_argument("FIFO job layout is ambiguous: running task '" + tasks_[ordinal].name +
                                        "' has no structurally enabled chain transition on core " +
                                        std::to_string(core));
        }
        engine::CoreChoice choice;
        choice.active = enabled_per_task[ordinal];
        std::sort(choice.active.begin(), choice.active.end());
        choices_by_core[core].push_back(std::move(choice));
    }

    for (const auto &[core, pending] : pending_by_core)
    {
        if (running_by_core.contains(core))
        {
            continue;
        }
        for (const std::size_t ordinal : pending)
        {
            if (enabled_per_task[ordinal].empty())
            {
                throw std::invalid_argument("FIFO job layout is ambiguous: pending task '" + tasks_[ordinal].name +
                                            "' has no structurally enabled start transition while its core is free");
            }
        }

        std::vector<engine::CoreChoice> choices;
        choices.reserve(pending.size());
        for (const std::size_t candidate : pending)
        {
            const std::size_t cand_probe = probe_ordinal[candidate];
            const int candidate_clock = state.release_index(cand_probe);
            if (candidate_clock <= 0)
            {
                throw std::invalid_argument("FIFO state is missing the release clock of pending task '" +
                                            task_name_or_ordinal(tasks_, candidate) + "'");
            }

            // Exact O(k) feasibility check on canonical DBM (x_other - x_cand <= 0).
            std::vector<engine::BranchConstraint> constraints;
            constraints.reserve(pending.size() > 0 ? pending.size() - 1 : 0);
            bool feasible = true;
            for (const std::size_t other : pending)
            {
                if (other == candidate)
                {
                    continue;
                }
                const std::size_t other_probe = probe_ordinal[other];
                const int other_clock = state.release_index(other_probe);
                if (other_clock <= 0)
                {
                    throw std::invalid_argument("FIFO state is missing the release clock of pending task '" +
                                                task_name_or_ordinal(tasks_, other) + "'");
                }
                const int rev = state.zone.get_constraint(static_cast<std::size_t>(candidate_clock),
                                                          static_cast<std::size_t>(other_clock));
                if (rev != engine::INF_TIME && rev < 0)
                {
                    feasible = false;
                    break;
                }
                constraints.push_back(engine::BranchConstraint{cand_probe, other_probe, 0});
            }
            if (!feasible)
            {
                continue;
            }

            engine::CoreChoice choice;
            choice.active = enabled_per_task[candidate];
            std::sort(choice.active.begin(), choice.active.end());
            choice.constraints = std::move(constraints);
            choices.push_back(std::move(choice));
        }

        if (choices.empty())
        {
            throw std::runtime_error("FIFO arrival ordering is inconsistent with the state zone on core " +
                                     std::to_string(core) + ": no pending job can be earliest");
        }
        choices_by_core.emplace(core, std::move(choices));
    }

    return engine::combine_core_choices(control, choices_by_core);
}

LlfRule::LlfRule(const petri::Net &net, const lower::LoweringTrace &trace)
{
    ReleaseClassOptions options;
    options.label = "LLF";
    options.require_deadline = true;
    options.allow_dependencies = true;
    options.use_cpu_places = false;
    options.require_deterministic_segments = true;
    ReleaseTaskIndex index = build_release_task_index(net, trace, options);
    tasks_ = std::move(index.tasks);
    task_of_transition_ = std::move(index.task_of_transition);
    task_of_periodic_transition_ = std::move(index.task_of_periodic_transition);
    task_of_release_transition_ = std::move(index.task_of_release_transition);
}

int LlfRule::effective_priority(const engine::PolicyContext & /*context*/, std::size_t /*transition*/) const
{
    throw std::logic_error("Event-driven LLF does not have a scalar static priority; scheduling is "
                           "represented by laxity clocks and maximum-chi branches");
}

bool LlfRule::allow_fire(const engine::StateClass &elapsed, const engine::DBM &fired, std::size_t transition,
                         const petri::Net &net) const
{
    return allow_release_fire(tasks_, task_of_release_transition_, elapsed, fired, transition, net);
}

void LlfRule::on_transition_fired(const engine::StateClass &source, std::size_t transition, const petri::Net &net) const
{
    check_release_or_entry_overlap("LLF", tasks_, task_of_release_transition_, source, transition, net);
}

std::vector<engine::PolicyBranch> LlfRule::branches(const engine::TransitionSet &struct_enabled, const petri::Net &net,
                                                    const engine::PolicyContext &context) const
{
    if (context.state == nullptr)
    {
        throw std::invalid_argument("LLF branch selection requires a prepared state class with laxity clocks");
    }
    const engine::StateClass &state = *context.state;
    if (state.marking.size() != net.num_places())
    {
        throw std::invalid_argument("LLF state marking does not match the net");
    }
    if (state.laxity_clock_of_task.size() < tasks_.size())
    {
        throw std::invalid_argument("LLF state does not carry the laxity-clock layout for every task");
    }

    std::vector<std::size_t> probe_ordinal(tasks_.size());
    for (std::size_t i = 0; i < tasks_.size(); ++i)
    {
        probe_ordinal[i] = i;
        if (!context.probes.empty() && (i >= context.probes.size() || context.probes[i].name != tasks_[i].name))
        {
            for (std::size_t p = 0; p < context.probes.size(); ++p)
            {
                if (context.probes[p].name == tasks_[i].name)
                {
                    probe_ordinal[i] = p;
                    break;
                }
            }
        }
    }

    engine::TransitionSet control;
    std::vector<engine::TransitionSet> enabled_per_task(tasks_.size());
    partition_enabled_transitions(struct_enabled, net, tasks_, task_of_transition_, task_of_periodic_transition_,
                                  state.marking, "LLF", control, enabled_per_task);

    std::map<int, std::vector<std::size_t>> candidates_by_core;
    std::map<int, std::size_t> locked_by_core;
    for (std::size_t ordinal = 0; ordinal < tasks_.size(); ++ordinal)
    {
        const std::size_t chain_tokens = count_task_tokens(tasks_[ordinal], state.marking);
        if (chain_tokens > 1)
        {
            throw UnsupportedClassError("LLF job layout is ambiguous: task '" + tasks_[ordinal].name + "' has " +
                                            std::to_string(chain_tokens) +
                                            " tokens in its task chain; the supported class allows one job per task "
                                            "(a release fired while the previous job was still in flight, i.e. an "
                                            "overlapping release)",
                                        "task:" + tasks_[ordinal].name);
        }
        const bool in_flight = task_is_in_flight(tasks_[ordinal], state.marking);
        const bool has_enabled = !enabled_per_task[ordinal].empty();
        if (in_flight && !has_enabled)
        {
            if (has_enabled_suspend_step(tasks_[ordinal], net, state.marking))
            {
                continue;
            }
            throw std::invalid_argument("LLF job layout is ambiguous: in-flight task '" + tasks_[ordinal].name +
                                        "' has no structurally enabled chain transition");
        }
        if (!in_flight && has_enabled)
        {
            throw std::invalid_argument("LLF job layout is ambiguous: task '" + tasks_[ordinal].name +
                                        "' has an enabled chain transition but no in-flight job/laxity clock");
        }
        if (in_flight)
        {
            candidates_by_core[tasks_[ordinal].core].push_back(ordinal);
            if (context.running != nullptr)
            {
                for (const std::size_t t : enabled_per_task[ordinal])
                {
                    if (engine::contains(*context.running, t) && !net.transition(TransitionId{t}).suspendable)
                    {
                        locked_by_core[tasks_[ordinal].core] = ordinal;
                        break;
                    }
                }
            }
        }
    }

    std::map<int, std::vector<engine::CoreChoice>> choices_by_core;
    for (const auto &[core, candidates] : candidates_by_core)
    {
        if (const auto lock_it = locked_by_core.find(core); lock_it != locked_by_core.end())
        {
            engine::CoreChoice choice;
            choice.active = enabled_per_task[lock_it->second];
            std::sort(choice.active.begin(), choice.active.end());
            choices_by_core[core].push_back(std::move(choice));
            continue;
        }
        std::optional<std::size_t> running_task;
        if (context.running != nullptr)
        {
            for (const std::size_t ordinal : candidates)
            {
                for (const std::size_t t : enabled_per_task[ordinal])
                {
                    if (engine::contains(*context.running, t))
                    {
                        running_task = ordinal;
                        break;
                    }
                }
                if (running_task.has_value())
                {
                    break;
                }
            }
        }

        // Local-event discrete LLF compositionality:
        // Re-evaluate LLF on `core` ONLY when `core` experienced a local scheduling
        // event (`fired_core == core`, OR `core`'s set of structurally enabled task
        // transitions changed relative to `source_state` — e.g. local release,
        // dependency arrival, or self-suspension wake-up). If an unrelated remote-core
        // transition fired without altering `core`'s enabled task set, keep the
        // previously running task active so adding an independent Core 1 task never
        // alters Core 0's LLF schedule (preserving `--reduction cone` / `screen`
        // soundness and avoiding continuous-time Zeno thrashing).
        // Note: Oh-Yang MLLF would require adding `chi_other - chi_curr <= 0`
        // invariants in `StateClassExplorer::time_elapse()` plus synthetic switch
        // events at the crossing instant `t*`.
        if (running_task.has_value() && context.fired_transition != engine::NO_TRANSITION &&
            context.fired_transition < net.num_transitions() && context.source_state != nullptr)
        {
            const int fired_core = net.transition(TransitionId{context.fired_transition}).core;
            if (fired_core != core)
            {
                engine::TransitionSet cur_core_enabled;
                for (const std::size_t ordinal : candidates)
                {
                    cur_core_enabled.insert(cur_core_enabled.end(), enabled_per_task[ordinal].begin(),
                                            enabled_per_task[ordinal].end());
                }
                std::sort(cur_core_enabled.begin(), cur_core_enabled.end());

                engine::TransitionSet src_core_enabled;
                for (const std::size_t t : context.source_state->struct_enabled)
                {
                    if (t < task_of_transition_.size() && net.transition(TransitionId{t}).core == core)
                    {
                        const int ord = task_of_transition_[t];
                        if (ord >= 0 && static_cast<std::size_t>(ord) < tasks_.size() &&
                            tasks_[static_cast<std::size_t>(ord)].core == core)
                        {
                            src_core_enabled.push_back(t);
                        }
                    }
                }
                std::sort(src_core_enabled.begin(), src_core_enabled.end());

                if (cur_core_enabled == src_core_enabled)
                {
                    engine::CoreChoice choice;
                    choice.active = enabled_per_task[*running_task];
                    std::sort(choice.active.begin(), choice.active.end());
                    choices_by_core[core].push_back(std::move(choice));
                    continue;
                }
            }
        }

        const int run_clock = (tie_mode() == petri::TieMode::Fifo && running_task.has_value())
                                  ? state.laxity_index(probe_ordinal[*running_task])
                                  : -1;

        std::vector<engine::CoreChoice> choices;
        choices.reserve(candidates.size());
        for (const std::size_t candidate : candidates)
        {
            const std::size_t cand_probe = probe_ordinal[candidate];
            const int candidate_clock = state.laxity_index(cand_probe);
            if (candidate_clock <= 0)
            {
                throw std::invalid_argument("LLF state is missing the laxity clock of in-flight task '" +
                                            task_name_or_ordinal(tasks_, candidate) + "'");
            }

            // `TieMode::Fifo` point-tie stickiness: if `running_task` and `candidate`
            // have identical laxity everywhere in `state.zone` (`chi_r == chi_c`),
            // keep `running_task` active without spurious tie preemption.
            // Sound & monotone under zone inclusion (`Z1 <= Z2`); strict `<` splitting
            // over non-point mixed zones requires strict DBM inequality bits.
            if (run_clock > 0 && candidate != *running_task)
            {
                const std::size_t rc = static_cast<std::size_t>(run_clock);
                const std::size_t cc = static_cast<std::size_t>(candidate_clock);
                if (state.zone.get_constraint(rc, cc) == 0 && state.zone.get_constraint(cc, rc) == 0)
                {
                    continue;
                }
            }

            // Exact O(k) feasibility check on canonical DBM (l_other - l_cand <= 0).
            std::vector<engine::BranchConstraint> constraints;
            constraints.reserve(candidates.size() > 0 ? candidates.size() - 1 : 0);
            bool feasible = true;
            for (const std::size_t other : candidates)
            {
                if (other == candidate)
                {
                    continue;
                }
                const std::size_t other_probe = probe_ordinal[other];
                const int other_clock = state.laxity_index(other_probe);
                if (other_clock <= 0)
                {
                    throw std::invalid_argument("LLF state is missing the laxity clock of in-flight task '" +
                                                task_name_or_ordinal(tasks_, other) + "'");
                }
                const int rev = state.zone.get_constraint(static_cast<std::size_t>(candidate_clock),
                                                          static_cast<std::size_t>(other_clock));
                if (rev != engine::INF_TIME && rev < 0)
                {
                    feasible = false;
                    break;
                }
                constraints.push_back(engine::BranchConstraint{cand_probe, other_probe, 0, engine::ClockKind::Laxity});
            }
            if (!feasible)
            {
                continue;
            }

            engine::CoreChoice choice;
            choice.active = enabled_per_task[candidate];
            std::sort(choice.active.begin(), choice.active.end());
            choice.constraints = std::move(constraints);
            choices.push_back(std::move(choice));
        }

        if (choices.empty())
        {
            throw std::runtime_error("LLF urgency ordering is inconsistent with the state zone on core " +
                                     std::to_string(core) + ": no candidate can have maximum chi");
        }
        choices_by_core.emplace(core, std::move(choices));
    }

    return engine::combine_core_choices(control, choices_by_core);
}

} // namespace ptpn::passes::ext
