// ============================================================================
// Module: engine/explorer.cpp
// Role:   Symbolic P-TPN State-Class Graph (SCG) reachability engine.
// Key Formal Invariants:
//   1. Stopwatch frozen-clock metadata: every initial, elapsed, successor, and
//      force-completed zone records exact `zone.frozen_clocks()` (suspended /
//      waiting `Execution` clocks and actively executing `Laxity` clocks) so
//      `DBM::extrapolate` preserves frozen stopwatch bounds.
//   2. Per-core job-clock scoping: `build_layout` passes per-probe masks built
//      from `uses_release_clocks_on_core` / `uses_laxity_clocks_on_core` and
//      `!probe.is_isr`; `time_elapse` only disables observation saturation on
//      tasks whose core actually schedules via release clocks.
//   3. Bipolar clock preservation: evicted non-suspendable (`T_NS`) transitions
//      reset `h_t := 0` in `build_successor_zone` rather than freezing silently.
//   4. Urgent force-completion: `force_completed_transitions` moves point-pinned
//      `h == latest > 0` transitions into `priority_enabled`, drops orphaned
//      observer suspension clocks if `observer_phase` flips 2 -> 1, unfreezes
//      moved clocks, and `fire_all` excludes over-capacity urgent completions
//      from `continuing_running` stickiness.
//   5. CRPD recovery: `r_u` inherits scheduling priority, core, and job-clock
//      ordering from `u` via post-`branches()` substitution; mixed-zone
//      preemptions (`0 == min h_u < max h_u`) split into zero-progress (no
//      recovery, `h_u <= 0`) and positive-progress (recovery armed) branches,
//      and simultaneous `r_u` completion + re-preemption re-arms recovery.
//   6. Sound early stopping: `check_stop_on_miss_edge` only trusts raw DBM
//      `observed_response > deadline` when no stopwatch over-approximation can
//      occur (`response_dominance` or stopwatch-free net), falling through to
//      concrete replay otherwise; `certified_deadlock_vertex` requires exact
//      unreduced exploration (`Equality`, `None`, no extrapolation/symmetry).
// ============================================================================

#include "engine/explorer.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <queue>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <utility>

#include "common/platform.h"
#include "common/result.h"
#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm_simd.h"

namespace ptpn::engine
{

namespace
{

void hash_combine(std::size_t &seed, std::size_t value) noexcept
{
    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

int safe_negate_lower(int d0i) noexcept
{
    if (d0i == INF_TIME)
    {
        return std::numeric_limits<int>::min();
    }
    if (d0i == std::numeric_limits<int>::min())
    {
        return INF_TIME;
    }
    return -d0i;
}

DBM all_clock_zeros(std::size_t clock_count, const std::vector<std::size_t> &frozen_clocks = {})
{
    if (clock_count == 0)
    {
        return DBM(0);
    }
    std::vector<int> raw(clock_count * clock_count, 0);
    return DBM::from_raw(clock_count, raw.data(), frozen_clocks, /*canonical=*/true);
}

bool apply_branch_constraints(StateClass &state, const std::vector<BranchConstraint> &constraints)
{
    for (const BranchConstraint &constraint : constraints)
    {
        if (!uses_job_clock_kind(constraint.domain))
        {
            throw std::invalid_argument("branch constraint must use the release or laxity clock domain");
        }
        const int left = job_clock_index(state, constraint.domain, constraint.left_task);
        const int right = job_clock_index(state, constraint.domain, constraint.right_task);
        if (left <= 0 || right <= 0)
        {
            throw std::invalid_argument(std::string(clock_kind_label(constraint.domain)) +
                                        "-clock constraint references a task without an in-flight job");
        }
        if (!state.zone.tighten(static_cast<std::size_t>(right), static_cast<std::size_t>(left), constraint.bound))
        {
            return false;
        }
    }
    return true;
}

void validate_response_net_structure(const petri::Net &net, const ISchedulerRule &rule)
{
    const auto unsupported = [](const char *reason) {
        return UnsupportedClassError(reason, "option:response-dominance");
    };
    if (rule.preemption_mode() != PreemptionMode::Resume || rule.uses_job_clocks() ||
        net.tie_mode() != petri::TieMode::Fifo || rule.tie_mode() != petri::TieMode::Fifo)
    {
        throw unsupported("--response-dominance requires fixed-priority resume, FIFO ties and no locks");
    }

    const std::size_t places = net.num_places();
    const std::size_t nodes = places + net.num_transitions();
    std::vector<std::vector<std::size_t>> outgoing(nodes);
    std::vector<std::size_t> incoming(nodes, 0);
    const auto &initial = net.initial_marking();
    if (std::any_of(initial.begin(), initial.end(), [](int tokens) { return tokens > 1; }))
    {
        throw unsupported("--response-dominance requires at most one initial token per place");
    }
    long long duration_bound = 0;
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        const TransitionId tid{t};
        const auto &interval = net.transition(tid).time_interval;
        duration_bound += interval.latest;
        if (interval.left_open || interval.right_open || duration_bound >= INF_TIME || net.pre_arcs(tid).empty())
        {
            throw unsupported("--response-dominance requires closed times and a finite execution budget");
        }
        for (const petri::PlaceArc &arc : net.pre_arcs(tid))
        {
            if (arc.weight != 1 || !outgoing[arc.place.index()].empty())
            {
                throw unsupported("--response-dominance requires conflict-free unit input arcs");
            }
            outgoing[arc.place.index()].push_back(places + t);
            ++incoming[places + t];
        }
        for (const petri::PlaceArc &arc : net.post_arcs(tid))
        {
            if (arc.weight != 1 || initial[arc.place.index()] != 0 || incoming[arc.place.index()] != 0)
            {
                throw unsupported("--response-dominance requires at most one token source per place");
            }
            outgoing[places + t].push_back(arc.place.index());
            ++incoming[arc.place.index()];
        }
    }

    std::vector<std::size_t> order;
    for (std::size_t node = 0; node < nodes; ++node)
    {
        if (incoming[node] == 0)
        {
            order.push_back(node);
        }
    }
    for (std::size_t i = 0; i < order.size(); ++i)
    {
        for (const std::size_t successor : outgoing[order[i]])
        {
            if (--incoming[successor] == 0)
            {
                order.push_back(successor);
            }
        }
    }
    if (order.size() != nodes)
    {
        throw unsupported("--response-dominance requires an acyclic net");
    }
}

} // namespace

StateClassExplorer::StateClassExplorer(const petri::Net &net, ExplorationConfig config,
                                       std::unique_ptr<ISchedulerRule> rule, std::vector<JobClockProbe> probes,
                                       StateCanonicalizerFn canonicalizer)
    : net_(net), config_(std::move(config)), probes_(std::move(probes)), canonicalizer_(std::move(canonicalizer))
{
    if (!rule)
    {
        auto def = std::make_unique<DefaultPtpnRule>(PreemptionMode::Resume);
        def->set_tie_mode(net_.tie_mode());
        rule = std::move(def);
    }
    set_firing_rule(std::move(rule));
    if (config_.extrapolation)
    {
        config_.extrapolation = false;
        set_extrapolation(true);
    }
    if (config_.response_dominance_task != NO_TASK)
    {
        const std::size_t task = config_.response_dominance_task;
        config_.response_dominance_task = NO_TASK;
        set_response_dominance(task);
    }
}

void StateClassExplorer::set_firing_rule(std::unique_ptr<ISchedulerRule> rule)
{
    if (!rule)
    {
        throw std::invalid_argument("firing rule must not be null");
    }
    if (config_.extrapolation && rule->uses_job_clocks())
    {
        throw UnsupportedClassError("k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states; disable "
                                    "extrapolation before installing this rule",
                                    "option:extrapolation");
    }
    firing_rule_ = std::move(rule);
}

void StateClassExplorer::set_probes(std::vector<JobClockProbe> probes)
{
    probes_ = std::move(probes);
    execution_task_valid_ = false;
}

void StateClassExplorer::set_canonicalizer(StateCanonicalizerFn canonicalizer)
{
    canonicalizer_ = std::move(canonicalizer);
}

void StateClassExplorer::set_canonicalization_mode(CanonicalizationMode mode)
{
    config_.canonicalization = mode;
}

void StateClassExplorer::set_reduction_mode(ReductionMode mode)
{
    config_.reduction = mode;
}

void StateClassExplorer::set_suspension_clock_projection(bool enabled)
{
    config_.project_suspension_clocks = enabled;
}

void StateClassExplorer::set_resource_budget(ResourceBudget budget)
{
    config_.budget = std::move(budget);
}

void StateClassExplorer::set_completion_observation(bool enabled, bool saturate)
{
    config_.completion_observation = enabled;
    config_.saturate_observation = saturate;
}

void StateClassExplorer::set_response_dominance(std::size_t probe_ordinal)
{
    validate_response_net_structure(net_, *firing_rule_);
    if (probe_ordinal >= probes_.size())
    {
        throw UnsupportedClassError("unknown response-dominance task ordinal", "option:response-dominance");
    }
    config_.response_dominance_task = probe_ordinal;
    set_completion_observation(true, /*saturate=*/false);
    response_upstream_places_.assign(net_.num_places(), 0);
    const auto &focus_probe = probes_[probe_ordinal];
    std::vector<std::size_t> queue;
    for (const PlaceId p : focus_probe.in_flight_places)
    {
        if (p.is_valid() && p.index() < net_.num_places() && !response_upstream_places_[p.index()])
        {
            response_upstream_places_[p.index()] = 1;
            queue.push_back(p.index());
        }
    }
    for (std::size_t head = 0; head < queue.size(); ++head)
    {
        const std::size_t p = queue[head];
        for (std::size_t t = 0; t < net_.num_transitions(); ++t)
        {
            if (net_.post_weight(TransitionId{t}, PlaceId{p}) <= 0)
            {
                continue;
            }
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{t}))
            {
                if (!response_upstream_places_[arc.place.index()])
                {
                    response_upstream_places_[arc.place.index()] = 1;
                    queue.push_back(arc.place.index());
                }
            }
        }
    }
}

void StateClassExplorer::set_response_dominance_by_name(std::string_view task_name)
{
    validate_response_net_structure(net_, *firing_rule_);
    for (std::size_t i = 0; i < probes_.size(); ++i)
    {
        if (probes_[i].name == task_name)
        {
            set_response_dominance(i);
            return;
        }
    }
    throw UnsupportedClassError("unknown response-dominance task: " + std::string(task_name),
                                "task:" + std::string(task_name));
}

void StateClassExplorer::set_extrapolation(bool enabled)
{
    if (enabled && job_clock_layout())
    {
        throw UnsupportedClassError("k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states: relaxing "
                                    "job-clock bounds can merge different scheduling orderings",
                                    "option:extrapolation");
    }
    config_.extrapolation = enabled;
    if (!enabled)
    {
        return;
    }
    int k = 0;
    for (std::size_t t = 0; t < net_.num_transitions(); ++t)
    {
        k = std::max(k, effective_earliest(t));
        const int latest = effective_latest(t);
        if (latest != INF_TIME)
        {
            k = std::max(k, latest);
        }
    }
    extrapolation_k_ = k;
}

void StateClassExplorer::set_time_horizon(int horizon)
{
    if (horizon < 0)
    {
        throw std::invalid_argument("time horizon must be non-negative");
    }
    config_.time_horizon = horizon;
}

bool StateClassExplorer::observation_active() const noexcept
{
    return config_.completion_observation && firing_rule_ && firing_rule_->supports_completion_observation();
}

bool StateClassExplorer::include_release_clocks() const noexcept
{
    return firing_rule_ && (firing_rule_->uses_release_clocks() || observation_active());
}

bool StateClassExplorer::job_clock_layout() const noexcept
{
    return include_release_clocks() || (firing_rule_ && firing_rule_->uses_laxity_clocks());
}

int StateClassExplorer::effective_earliest(std::size_t transition) const
{
    return net_.transition(TransitionId{transition}).time_interval.effective_earliest();
}

int StateClassExplorer::effective_latest(std::size_t transition) const
{
    const int latest = net_.transition(TransitionId{transition}).time_interval.effective_latest();
    return latest == kInfTime ? INF_TIME : latest;
}

const std::vector<int> &StateClassExplorer::execution_task_of_transition() const
{
    if (!execution_task_valid_)
    {
        execution_task_of_transition_.assign(net_.num_transitions(), -1);
        for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
        {
            for (const TransitionId tid : probes_[ordinal].exec_transitions)
            {
                if (tid.index() >= net_.num_transitions())
                {
                    throw std::invalid_argument("probe '" + probes_[ordinal].name +
                                                "' references an out-of-range transition");
                }
                if (execution_task_of_transition_[tid.index()] >= 0)
                {
                    throw std::invalid_argument("task probes share transition T" + std::to_string(tid.index()) +
                                                "; the laxity rate law requires disjoint execution segments");
                }
                execution_task_of_transition_[tid.index()] = static_cast<int>(ordinal);
            }
        }
        execution_task_valid_ = true;
    }
    return execution_task_of_transition_;
}

int StateClassExplorer::laxity_reset_value(std::size_t task) const
{
    if (task >= probes_.size())
    {
        throw std::invalid_argument("laxity clock references an unknown task ordinal");
    }
    const long long value = static_cast<long long>(probes_[task].wcet) - probes_[task].deadline;
    if (value <= std::numeric_limits<int>::min() || value >= INF_TIME)
    {
        throw std::invalid_argument("laxity initial value does not fit in bounded int for task '" + probes_[task].name +
                                    "'");
    }
    return static_cast<int>(value);
}

int StateClassExplorer::observation_cap(std::size_t task) const
{
    if (!config_.saturate_observation)
    {
        return INF_TIME;
    }
    if (task >= probes_.size())
    {
        return INF_TIME;
    }
    const int per_task = task_observation_cap(probes_[task].deadline, probes_[task].period);
    if (per_task != INF_TIME)
    {
        return per_task;
    }
    return fallback_observation_cap(net_, probes_);
}

int StateClassExplorer::observe_completion(const StateClass &elapsed, std::size_t transition,
                                           std::span<const int> target_marking) const
{
    for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
    {
        if (config_.response_dominance_task != NO_TASK && ordinal != config_.response_dominance_task)
        {
            continue;
        }
        const JobClockProbe &probe = probes_[ordinal];
        bool completes = false;
        if (!probe.completion_transitions.empty())
        {
            for (const TransitionId tid : probe.completion_transitions)
            {
                if (tid.index() == transition)
                {
                    completes = true;
                    break;
                }
            }
        }
        else if (probe.exit_place.is_valid() && probe.exit_place.index() < target_marking.size() &&
                 probe.exit_place.index() < elapsed.marking.size())
        {
            completes = target_marking[probe.exit_place.index()] > elapsed.marking[probe.exit_place.index()];
        }
        if (!completes)
        {
            continue;
        }
        const int release = elapsed.release_index(ordinal);
        if (release <= 0)
        {
            return -1;
        }
        DBM fired = elapsed.zone;
        const int exec_idx = elapsed.exec_index(transition);
        if (exec_idx <= 0)
        {
            return -1;
        }
        if (!fired.tighten(0, static_cast<std::size_t>(exec_idx), -effective_earliest(transition)))
        {
            return -1;
        }
        return fired.get_constraint(static_cast<std::size_t>(release), 0);
    }
    return -1;
}

bool StateClassExplorer::resource_budget_exhausted()
{
    if (!config_.budget.timeout_seconds.has_value() && !config_.budget.max_memory_mb.has_value())
    {
        return false;
    }
    ++budget_check_counter_;
    if (config_.budget.timeout_seconds.has_value())
    {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - build_start_).count();
        if (elapsed > *config_.budget.timeout_seconds)
        {
            stats_.budget_exhausted = true;
            stats_.budget_reason = "timeout";
            stats_.truncated = true;
            return true;
        }
    }
    if (config_.budget.max_memory_mb.has_value() && (budget_check_counter_ == 1 || budget_check_counter_ % 64 == 0))
    {
        const std::size_t rss = get_memory_usage_mb();
        if (rss != 0 && rss > *config_.budget.max_memory_mb)
        {
            stats_.budget_exhausted = true;
            stats_.budget_reason = "memory";
            stats_.truncated = true;
            return true;
        }
    }
    return false;
}

void StateClassExplorer::recompute_sets(StateClass &state, const TransitionSet &active) const
{
    recompute_sets(state, structural_enabled(net_, state.marking), active);
}

void StateClassExplorer::recompute_sets(StateClass &state, const TransitionSet &struct_enabled,
                                        const TransitionSet &active) const
{
    state.struct_enabled = struct_enabled;
    state.priority_enabled = active;
    std::sort(state.priority_enabled.begin(), state.priority_enabled.end());

    state.suspended.clear();
    for (const std::size_t t : state.struct_enabled)
    {
        if (contains(state.priority_enabled, t))
        {
            continue;
        }
        if (firing_rule_->preserves_clock_when_suspended(net_, t))
        {
            state.suspended.push_back(t);
        }
    }
}

void StateClassExplorer::build_layout(StateClass &state) const
{
    const bool want_release = include_release_clocks();
    const bool want_laxity = firing_rule_ && firing_rule_->uses_laxity_clocks();
    const bool obs = observation_active();

    char release_stack[64];
    std::vector<char> release_heap;
    std::span<const char> release_mask;
    if (want_release && !probes_.empty())
    {
        char *buf = nullptr;
        if (probes_.size() <= sizeof(release_stack))
        {
            buf = release_stack;
        }
        else
        {
            release_heap.resize(probes_.size());
            buf = release_heap.data();
        }
        for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
        {
            const JobClockProbe &probe = probes_[ordinal];
            const bool for_sched = !probe.is_isr && firing_rule_->uses_release_clocks_on_core(probe.core);
            const bool for_obs =
                obs && (config_.response_dominance_task == NO_TASK || ordinal == config_.response_dominance_task);
            buf[ordinal] = (for_sched || for_obs) ? 1 : 0;
        }
        release_mask = std::span<const char>(buf, probes_.size());
    }

    char laxity_stack[64];
    std::vector<char> laxity_heap;
    std::span<const char> laxity_mask;
    if (want_laxity && !probes_.empty())
    {
        char *buf = nullptr;
        if (probes_.size() <= sizeof(laxity_stack))
        {
            buf = laxity_stack;
        }
        else
        {
            laxity_heap.resize(probes_.size());
            buf = laxity_heap.data();
        }
        for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
        {
            const JobClockProbe &probe = probes_[ordinal];
            buf[ordinal] = (!probe.is_isr && firing_rule_->uses_laxity_clocks_on_core(probe.core)) ? 1 : 0;
        }
        laxity_mask = std::span<const char>(buf, probes_.size());
    }

    build_clock_layout(state, net_.num_transitions(), probes_, !config_.project_suspension_clocks, want_release,
                       want_laxity, config_.response_dominance_task, config_.suspension_observer_transitions,
                       state.observer_phase, release_mask, laxity_mask);
}

std::vector<std::size_t> StateClassExplorer::compute_frozen_clocks(const StateClass &state) const
{
    const std::size_t n = state.clock_vars.size();
    if (n <= 1)
    {
        return {};
    }
    bool has_laxity = false;
    for (std::size_t i = 1; i < n; ++i)
    {
        if (state.clock_vars[i].kind == ClockKind::Laxity)
        {
            has_laxity = true;
            break;
        }
    }
    std::vector<char> executing_task;
    if (has_laxity)
    {
        const std::vector<int> &exec_task = execution_task_of_transition();
        executing_task.assign(probes_.size(), 0);
        for (const std::size_t t : state.priority_enabled)
        {
            if (t < exec_task.size() && exec_task[t] >= 0)
            {
                executing_task[static_cast<std::size_t>(exec_task[t])] = 1;
            }
        }
    }

    std::vector<std::size_t> frozen;
    for (std::size_t i = 1; i < n; ++i)
    {
        const ClockVar &var = state.clock_vars[i];
        if (var.kind == ClockKind::Execution)
        {
            if (!contains(state.priority_enabled, var.transition))
            {
                frozen.push_back(i);
            }
        }
        else if (var.kind == ClockKind::Laxity)
        {
            if (var.task < executing_task.size() && executing_task[var.task] != 0)
            {
                frozen.push_back(i);
            }
        }
    }
    return frozen;
}

bool StateClassExplorer::has_stopwatch_transitions() const noexcept
{
    for (std::size_t t = 0; t < net_.num_transitions(); ++t)
    {
        if (net_.transition(TransitionId{t}).suspendable ||
            (firing_rule_ && firing_rule_->preserves_clock_when_suspended(net_, t)))
        {
            return true;
        }
    }
    return false;
}

DBM StateClassExplorer::build_initial_zone(const StateClass &state) const
{
    const std::size_t n = state.clock_vars.size();
    if (n == 0)
    {
        return DBM(0);
    }
    const std::vector<std::size_t> frozen = compute_frozen_clocks(state);
    bool has_laxity = false;
    for (std::size_t i = 1; i < n; ++i)
    {
        if (state.clock_vars[i].kind == ClockKind::Laxity)
        {
            has_laxity = true;
            break;
        }
    }
    if (!has_laxity)
    {
        return all_clock_zeros(n, frozen);
    }

    std::vector<int> chi(n, 0);
    for (std::size_t index = 1; index < n; ++index)
    {
        const ClockVar &var = state.clock_vars[index];
        chi[index] = (var.kind == ClockKind::Laxity) ? laxity_reset_value(var.task) : 0;
    }
    std::vector<int> raw(n * n, 0);
    for (std::size_t i = 0; i < n; ++i)
    {
        for (std::size_t j = 0; j < n; ++j)
        {
            raw[i * n + j] = detail::add_bound_exact(chi[i], -chi[j]);
        }
    }
    return DBM::from_raw(n, raw.data(), frozen, /*canonical=*/true);
}

StateClass StateClassExplorer::compute_initial_class()
{
    std::vector<StateClass> initials = compute_initial_classes();
    if (initials.size() != 1)
    {
        throw std::runtime_error("initial marking has multiple admissible active sets; use compute_initial_classes()");
    }
    return std::move(initials.front());
}

std::vector<StateClass> StateClassExplorer::compute_initial_classes()
{
    StateClass base;
    base.marking = net_.initial_marking();
    base.elapsed_time = 0.0;

    const TransitionSet struct_enabled = structural_enabled(net_, base.marking);
    const bool policy_uses_job_clocks = firing_rule_->uses_job_clocks();
    StateClass prepared = base;
    prepared.struct_enabled = struct_enabled;
    prepared.priority_enabled = struct_enabled;
    if (policy_uses_job_clocks)
    {
        build_layout(prepared);
        prepared.zone = build_initial_zone(prepared);
    }

    const PolicyContext context{net_, policy_uses_job_clocks ? &prepared : &base, nullptr, probes_};
    const std::vector<PolicyBranch> branches = firing_rule_->branches(struct_enabled, net_, context);

    std::vector<StateClass> out;
    out.reserve(branches.size());
    for (const PolicyBranch &branch : branches)
    {
        StateClass state = base;
        recompute_sets(state, branch.active);
        build_layout(state);
        state.zone = build_initial_zone(state);
        if (!apply_branch_constraints(state, branch.constraints))
        {
            continue;
        }
        out.push_back(std::move(state));
    }
    return out;
}

StateClass StateClassExplorer::time_elapse(const StateClass &state) const
{
    StateClass out = state;
    const std::size_t n = out.zone.size();
    if (n == 0)
    {
        return out;
    }

    bool has_laxity = false;
    for (std::size_t i = 1; i < n && i < out.clock_vars.size(); ++i)
    {
        if (out.clock_vars[i].kind == ClockKind::Laxity)
        {
            has_laxity = true;
            break;
        }
    }
    std::vector<bool> executing_task;
    if (has_laxity)
    {
        const std::vector<int> &exec_task = execution_task_of_transition();
        executing_task.assign(probes_.size(), false);
        for (const std::size_t t : out.priority_enabled)
        {
            if (t < exec_task.size() && exec_task[t] >= 0)
            {
                executing_task[static_cast<std::size_t>(exec_task[t])] = true;
            }
        }
    }

    std::vector<bool> running(n, false);
    std::vector<std::size_t> frozen;
    for (std::size_t i = 1; i < n && i < out.clock_vars.size(); ++i)
    {
        const ClockVar &var = out.clock_vars[i];
        if (var.kind == ClockKind::Suspension || var.kind == ClockKind::Release)
        {
            running[i] = true;
        }
        else if (var.kind == ClockKind::Laxity)
        {
            running[i] = var.task >= executing_task.size() || !executing_task[var.task];
        }
        else if (var.kind == ClockKind::Execution && contains(out.priority_enabled, var.transition))
        {
            running[i] = true;
        }
        if (!running[i])
        {
            frozen.push_back(i);
        }
    }

    if (config_.response_dominance_task != NO_TASK)
    {
        for (std::size_t i = 1; i < n; ++i)
        {
            if (running[i])
            {
                continue;
            }
            const int upper = out.zone.get_constraint(i, 0);
            if (upper == INF_TIME || out.zone.get_constraint(0, i) != -upper)
            {
                throw UnsupportedClassError("--response-dominance encountered a non-point frozen clock",
                                            "option:response-dominance");
            }
        }
    }

    // Relaxing D[i, j] = INF_TIME for running i and non-running j preserves canonical
    // form on a canonical DBM, so subsequent finite upper bounds can be enforced via
    // incremental O(N^2) tighten() instead of O(N^3) Floyd-Warshall minimize().
    if (!out.zone.is_canonical())
    {
        out.zone.minimize();
        if (!out.zone.is_canonical())
        {
            return out;
        }
    }
    std::vector<int> relaxed = out.zone.raw_matrix();
    for (std::size_t i = 1; i < n; ++i)
    {
        if (!running[i])
        {
            continue;
        }
        const std::size_t row = i * n;
        for (std::size_t j = 0; j < n; ++j)
        {
            if (j != i && !running[j])
            {
                relaxed[row + j] = INF_TIME;
            }
        }
    }
    out.zone = DBM::from_raw(n, relaxed.data(), frozen, /*canonical=*/true);

    bool consistent = true;
    for (const std::size_t t : out.priority_enabled)
    {
        if (!out.has_exec_clock(t))
        {
            continue;
        }
        const int upper = effective_latest(t);
        if (upper == INF_TIME)
        {
            continue;
        }
        const std::size_t idx = static_cast<std::size_t>(out.exec_index(t));
        if (!out.zone.tighten(idx, 0, upper))
        {
            consistent = false;
            break;
        }
    }

    if (consistent && observation_active())
    {
        std::vector<int> abs_mat = out.zone.raw_matrix();
        bool abstracted = false;
        for (std::size_t ordinal = 0; ordinal < out.release_clock_of_task.size(); ++ordinal)
        {
            const int idx = out.release_index(ordinal);
            if (idx <= 0)
            {
                continue;
            }
            // Only disable observation saturation on non-ISR tasks whose core
            // actually uses Release clocks for scheduling (EDF/FIFO), allowing
            // fixed-priority cores in heterogeneous platforms to saturate normally.
            if (ordinal < probes_.size() && !probes_[ordinal].is_isr &&
                firing_rule_->uses_release_clocks_on_core(probes_[ordinal].core))
            {
                continue;
            }
            const int cap = observation_cap(ordinal);
            if (cap == INF_TIME)
            {
                continue;
            }
            const std::size_t cidx = static_cast<std::size_t>(idx);
            const int sup = abs_mat[cidx * n];
            if (sup != INF_TIME && sup < cap)
            {
                continue;
            }
            // Sound over-approximation: relax upper bound to INF and decouple cidx
            // without tightening its lower bound above existing values in [0, cap).
            const int kept_neg_low = std::max(-cap, abs_mat[cidx]);
            abs_mat[cidx * n] = INF_TIME;
            abs_mat[cidx] = kept_neg_low;
            for (std::size_t j = 1; j < n; ++j)
            {
                if (j == cidx)
                {
                    continue;
                }
                abs_mat[cidx * n + j] = INF_TIME;
                abs_mat[j * n + cidx] = detail::add_bound_exact(abs_mat[j * n], kept_neg_low);
            }
            abstracted = true;
        }
        if (abstracted)
        {
            out.zone = DBM::from_raw(n, abs_mat.data(), frozen, /*canonical=*/true);
        }
    }
    return out;
}

bool StateClassExplorer::is_firable(const StateClass &elapsed, std::size_t t) const
{
    if (!contains(elapsed.priority_enabled, t) || !elapsed.has_exec_clock(t) || elapsed.zone.is_empty())
    {
        return false;
    }
    const std::size_t idx = static_cast<std::size_t>(elapsed.exec_index(t));
    int max_h = elapsed.zone.get_constraint(idx, 0);
    if (!elapsed.zone.is_canonical())
    {
        DBM copy = elapsed.zone;
        if (!copy.minimize_and_check())
        {
            return false;
        }
        max_h = copy.get_constraint(idx, 0);
    }
    if (max_h == INF_TIME)
    {
        return true;
    }
    return max_h >= effective_earliest(t);
}

void StateClassExplorer::build_successor_zone(StateClass &successor, const DBM &fired, const StateClass &source,
                                              std::size_t fired_transition) const
{
    const std::size_t n = successor.clock_vars.size();
    if (n == 0)
    {
        successor.zone = DBM(0);
        return;
    }

    const auto completes_task = [&](std::size_t task_ordinal) -> bool {
        if (task_ordinal >= probes_.size())
        {
            return false;
        }
        const auto &probe = probes_[task_ordinal];
        if (!probe.completion_transitions.empty())
        {
            return std::any_of(probe.completion_transitions.begin(), probe.completion_transitions.end(),
                               [&](TransitionId cid) { return cid.is_valid() && cid.index() == fired_transition; });
        }
        if (probe.exit_place.is_valid() && probe.exit_place.index() < successor.marking.size() &&
            probe.exit_place.index() < source.marking.size())
        {
            return successor.marking[probe.exit_place.index()] > source.marking[probe.exit_place.index()];
        }
        return false;
    };

    // Single-clock-per-task limitation (D_i > P_i job overlap):
    // `StateClass` tracks at most one Release/Laxity clock per task ordinal, so
    // `completes_task(var.task)` resets that single clock to 0 (or chi_0) on job
    // completion even if a second overlapping job is already queued. Under
    // EDF/FIFO/LLF, `on_transition_fired` rejects overlapping releases; under
    // completion observation, `record_task_overlap` disables stop-on-miss for
    // overlapped tasks. Exact arbitrary-deadline (D_i > P_i) job-clock support
    // requires a bounded per-task FIFO queue of job clocks in `ClockVar`.
    std::vector<int> source_index(n, -1);
    std::vector<int> reset_val(n, 0);
    source_index[0] = 0;
    for (std::size_t i = 1; i < n; ++i)
    {
        const ClockVar &var = successor.clock_vars[i];
        const std::size_t t = var.transition;
        if (var.kind == ClockKind::Release)
        {
            if (!completes_task(var.task))
            {
                source_index[i] = source.release_index(var.task);
            }
        }
        else if (var.kind == ClockKind::Laxity)
        {
            if (!completes_task(var.task))
            {
                source_index[i] = source.laxity_index(var.task);
            }
            if (source_index[i] < 0)
            {
                reset_val[i] = laxity_reset_value(var.task);
            }
        }
        else if (var.kind == ClockKind::Execution)
        {
            if (source.has_exec_clock(t) &&
                net_.is_persistently_enabled(source.marking, TransitionId{fired_transition}, TransitionId{t}))
            {
                const bool suspended_now = !contains(successor.priority_enabled, t);
                const bool preempted_restart = suspended_now && firing_rule_->resets_on_preemption(net_, t) &&
                                               net_.transition(TransitionId{t}).suspendable;
                // A non-suspendable (T_NS) transition that loses priority_enabled (e.g.
                // on kControlCore or evicted from locked_keep) must reset its execution
                // clock to 0 rather than silently freezing it.
                const bool non_suspendable_evicted =
                    suspended_now && !firing_rule_->preserves_clock_when_suspended(net_, t);
                if (!preempted_restart && !non_suspendable_evicted)
                {
                    source_index[i] = source.exec_index(t);
                }
            }
        }
        else
        {
            if (source.has_susp_clock(t) &&
                net_.is_persistently_enabled(source.marking, TransitionId{fired_transition}, TransitionId{t}))
            {
                source_index[i] = source.susp_index(t);
            }
        }
    }

    // Projection of canonical `fired` onto kept clocks plus constant-initialized
    // clocks `x_i = reset_val[i]` yields an exact canonical DBM directly in O(N^2).
    const std::size_t src_dim = fired.size();
    const int *src_mat = fired.raw_matrix().data();
    std::vector<int> mat(n * n, INF_TIME);
    for (std::size_t i = 0; i < n; ++i)
    {
        const std::size_t row = i * n;
        if (source_index[i] >= 0)
        {
            const std::size_t si = static_cast<std::size_t>(source_index[i]);
            const int si0 = src_mat[si * src_dim];
            for (std::size_t j = 0; j < n; ++j)
            {
                if (source_index[j] >= 0)
                {
                    mat[row + j] = src_mat[si * src_dim + static_cast<std::size_t>(source_index[j])];
                }
                else
                {
                    mat[row + j] = detail::add_bound_exact(si0, -reset_val[j]);
                }
            }
        }
        else
        {
            const int ci = reset_val[i];
            for (std::size_t j = 0; j < n; ++j)
            {
                if (source_index[j] >= 0)
                {
                    const int s0j = src_mat[static_cast<std::size_t>(source_index[j])];
                    mat[row + j] = detail::add_bound_exact(ci, s0j);
                }
                else
                {
                    mat[row + j] = detail::add_bound_exact(ci, -reset_val[j]);
                }
            }
        }
        mat[row + i] = 0;
    }

    successor.zone = DBM::from_raw(n, mat.data(), compute_frozen_clocks(successor), /*canonical=*/true);
}

void StateClassExplorer::force_completed_transitions(StateClass &state) const
{
    // Urgent zero-delay completion for suspended stopwatch transitions whose
    // execution clock is pinned to the exact completion point `h == latest > 0`.
    //
    // Limitation / future extension (facet splitting under zone merging):
    // When a zone has `min_h < latest == max_h` (e.g. non-point interval or
    // merged zone), only the boundary facet `h == latest` is completed while the
    // interior `h < latest` stays suspended. Splitting `h == latest` vs `h < latest`
    // requires strict `<` DBM bounds; with closed DBMs, checking exact point
    // equality `min_h == max_h == latest` avoids unsoundly forcing uncompleted
    // interior valuations to fire while handling simultaneous arrival/completion
    // boundaries cleanly.
    const auto remove_clock_at = [&](std::size_t cidx) {
        state.zone.remove_clock(cidx);
        state.clock_vars.erase(state.clock_vars.begin() + static_cast<std::ptrdiff_t>(cidx));
        state.exec_clock_of_transition.assign(net_.num_transitions(), -1);
        state.susp_clock_of_transition.assign(net_.num_transitions(), -1);
        if (!state.release_clock_of_task.empty())
        {
            state.release_clock_of_task.assign(probes_.size(), -1);
        }
        if (!state.laxity_clock_of_task.empty())
        {
            state.laxity_clock_of_task.assign(probes_.size(), -1);
        }
        for (std::size_t ci = 1; ci < state.clock_vars.size(); ++ci)
        {
            const ClockVar &cv = state.clock_vars[ci];
            if (cv.kind == ClockKind::Execution)
            {
                state.exec_clock_of_transition[cv.transition] = static_cast<int>(ci);
            }
            else if (cv.kind == ClockKind::Suspension)
            {
                state.susp_clock_of_transition[cv.transition] = static_cast<int>(ci);
            }
            else if (cv.kind == ClockKind::Release && cv.task < state.release_clock_of_task.size())
            {
                state.release_clock_of_task[cv.task] = static_cast<int>(ci);
            }
            else if (cv.kind == ClockKind::Laxity && cv.task < state.laxity_clock_of_task.size())
            {
                state.laxity_clock_of_task[cv.task] = static_cast<int>(ci);
            }
        }
    };

    bool moved_any = false;
    for (const std::size_t candidate : state.struct_enabled)
    {
        if (!firing_rule_->preserves_clock_when_suspended(net_, candidate) ||
            contains(state.priority_enabled, candidate) || contains(state.recovery_pending, candidate))
        {
            continue;
        }
        const int index = state.exec_index(candidate);
        if (index <= 0)
        {
            continue;
        }
        const int cap = effective_latest(candidate);
        if (cap <= 0 || cap == INF_TIME)
        {
            continue;
        }
        const std::size_t idx = static_cast<std::size_t>(index);
        if (state.zone.get_constraint(idx, 0) != cap || state.zone.get_constraint(0, idx) != -cap)
        {
            continue;
        }
        state.priority_enabled.push_back(candidate);
        std::sort(state.priority_enabled.begin(), state.priority_enabled.end());
        std::erase(state.suspended, candidate);
        moved_any = true;

        // Drop any orphaned suspension clock for `candidate` to keep layout & zone consistent.
        const int susp_idx = state.susp_index(candidate);
        if (susp_idx > 0)
        {
            remove_clock_at(static_cast<std::size_t>(susp_idx));
        }
    }
    if (moved_any && state.observer_phase == 2 && !config_.suspension_observer_transitions.empty())
    {
        bool flipped_to_active = false;
        for (const std::size_t obs_t : config_.suspension_observer_transitions)
        {
            if (contains(state.priority_enabled, obs_t))
            {
                state.observer_phase = 1;
                flipped_to_active = true;
                break;
            }
        }
        // Under `project_suspension_clocks`, `build_clock_layout` only retains observer
        // suspension clocks in phase 2; remove all remaining observer suspension clocks
        // when transitioning 2 -> 1 so layout & zone remain canonical.
        if (flipped_to_active && config_.project_suspension_clocks)
        {
            for (const std::size_t obs_t : config_.suspension_observer_transitions)
            {
                const int sidx = state.susp_index(obs_t);
                if (sidx > 0)
                {
                    remove_clock_at(static_cast<std::size_t>(sidx));
                }
            }
        }
    }
    if (moved_any && state.zone.size() > 0)
    {
        // Unfreeze execution clocks of moved transitions (and refresh any executing
        // laxity clocks) so `zone.frozen_clocks()` stays synchronized with `state`.
        state.zone = DBM::from_raw(state.zone.size(), state.zone.raw_matrix().data(), compute_frozen_clocks(state),
                                   state.zone.is_canonical());
    }
}

std::vector<StateClass> StateClassExplorer::fire_all(const StateClass &elapsed, std::size_t t) const
{
    std::vector<StateClass> result;
    if (!is_firable(elapsed, t))
    {
        return result;
    }

    DBM fired = elapsed.zone;
    const std::size_t idx = static_cast<std::size_t>(elapsed.exec_index(t));
    const int lower = effective_earliest(t);
    if (!fired.tighten(0, idx, -lower))
    {
        return result;
    }
    if (!firing_rule_->allow_fire(elapsed, fired, t, net_))
    {
        return result;
    }

    overflow_scratch_.clear();
    const petri::Marking marking = net_.fire(elapsed.marking, TransitionId{t}, &overflow_scratch_);
    if (!overflow_scratch_.empty())
    {
        if (overflow_flags_.size() < net_.num_places())
        {
            overflow_flags_.resize(net_.num_places(), 0);
        }
        for (const PlaceId pid : overflow_scratch_)
        {
            if (pid.is_valid() && pid.index() < overflow_flags_.size())
            {
                overflow_flags_[pid.index()] = 1;
            }
        }
    }
    const TransitionSet struct_enabled = structural_enabled(net_, marking);

    const auto persists_across_fire = [&](std::size_t u) -> bool {
        return contains(struct_enabled, u) &&
               net_.is_persistently_enabled(elapsed.marking, TransitionId{t}, TransitionId{u});
    };

    const std::optional<std::size_t> finished_recovery_target = net_.transition(TransitionId{t}).recovery_for;

    TransitionSet base_recovery_pending;
    if (!elapsed.recovery_pending.empty())
    {
        for (const std::size_t u : elapsed.recovery_pending)
        {
            if ((!finished_recovery_target.has_value() || *finished_recovery_target != u) && persists_across_fire(u))
            {
                base_recovery_pending.push_back(u);
            }
        }
    }

    // Partition preemptable CRPD-recoverable transitions into:
    //   - `just_preempted_definite`: strictly positive progress (`min h_u > 0`) across the
    //     entire zone, or a target whose recovery transition `r_u` just completed and would
    //     immediately be re-preempted while still carrying `0 < h_u < latest(u)`.
    //   - `just_preempted_mixed`: mixed zone (`0 == min h_u < max h_u`) containing both
    //     zero-progress (`h_u == 0`, no recovery) and positive-progress (`h_u > 0`, recovery
    //     required) valuations; split per branch below.
    TransitionSet just_preempted_definite;
    TransitionSet just_preempted_mixed;
    for (const std::size_t u : elapsed.priority_enabled)
    {
        if (!persists_across_fire(u) || !net_.recovery_transition_of(u).has_value() || !elapsed.has_exec_clock(u))
        {
            continue;
        }
        const std::size_t uidx = static_cast<std::size_t>(elapsed.exec_index(u));
        const int u_max = fired.get_constraint(uidx, 0);
        const int u_min = safe_negate_lower(fired.get_constraint(0, uidx));
        const int cap = effective_latest(u);
        const bool at_exact_completion = (cap != INF_TIME && u_max == cap && u_min == cap);
        if (at_exact_completion)
        {
            continue;
        }
        if (u_min > 0)
        {
            just_preempted_definite.push_back(u);
        }
        else if (u_max > 0)
        {
            just_preempted_mixed.push_back(u);
        }
    }
    // Simultaneous `r_u` completion + immediate re-preemption: if `r_u` just finished
    // restoring `u`'s cache state (`finished_recovery_target == u`) while `u` persists
    // with `0 < h_u < latest(u)`, and a branch does NOT schedule `u`, re-arm recovery.
    if (finished_recovery_target.has_value())
    {
        const std::size_t u = *finished_recovery_target;
        if (persists_across_fire(u) && net_.recovery_transition_of(u).has_value() && elapsed.has_exec_clock(u) &&
            !contains(just_preempted_definite, u))
        {
            const std::size_t uidx = static_cast<std::size_t>(elapsed.exec_index(u));
            const int u_max = fired.get_constraint(uidx, 0);
            const int u_min = safe_negate_lower(fired.get_constraint(0, uidx));
            const int cap = effective_latest(u);
            const bool at_exact_completion = (cap != INF_TIME && u_max == cap && u_min == cap);
            if (u_max > 0 && !at_exact_completion)
            {
                just_preempted_definite.push_back(u);
            }
        }
    }

    // Count active transitions per real core in `elapsed` so urgent transitions added
    // solely by `force_completed_transitions` (pushing active count above core capacity
    // with `h == latest > 0`) are excluded from `continuing_running` core-lock / Tier-1
    // stickiness.
    std::vector<std::pair<int, std::size_t>> core_active_counts;
    for (const std::size_t u : elapsed.priority_enabled)
    {
        const int c = net_.transition(TransitionId{u}).core;
        if (c < 0)
        {
            continue;
        }
        auto it = std::find_if(core_active_counts.begin(), core_active_counts.end(),
                               [&](const auto &kv) { return kv.first == c; });
        if (it == core_active_counts.end())
        {
            core_active_counts.emplace_back(c, 1);
        }
        else
        {
            ++it->second;
        }
    }
    const auto is_urgent_over_capacity = [&](std::size_t u) -> bool {
        const auto &tr = net_.transition(TransitionId{u});
        if (tr.core < 0 || tr.recovery_for.has_value())
        {
            return false;
        }
        const int cap_slots = net_.parallelism_of_core(tr.core);
        if (cap_slots <= 0)
        {
            return false;
        }
        const auto it = std::find_if(core_active_counts.begin(), core_active_counts.end(),
                                     [&](const auto &kv) { return kv.first == tr.core; });
        if (it == core_active_counts.end() || it->second <= static_cast<std::size_t>(cap_slots))
        {
            return false;
        }
        const int latest = effective_latest(u);
        if (latest <= 0 || latest == INF_TIME || !elapsed.has_exec_clock(u))
        {
            return false;
        }
        const std::size_t uidx = static_cast<std::size_t>(elapsed.exec_index(u));
        return elapsed.zone.get_constraint(uidx, 0) == latest && elapsed.zone.get_constraint(0, uidx) == -latest;
    };

    TransitionSet continuing_running;
    continuing_running.reserve(elapsed.priority_enabled.size() + elapsed.interrupted_running.size());
    for (const std::size_t u : elapsed.priority_enabled)
    {
        if (persists_across_fire(u))
        {
            if (!is_urgent_over_capacity(u))
            {
                continuing_running.push_back(u);
            }
        }
        else if (const std::optional<std::size_t> rec_target = net_.transition(TransitionId{u}).recovery_for;
                 rec_target.has_value() && persists_across_fire(*rec_target))
        {
            // Keep FIFO running stickiness for a recovery transition still in progress
            // and for the target transition immediately resuming once recovery completes.
            continuing_running.push_back(*rec_target);
        }
    }
    for (const std::size_t u : elapsed.interrupted_running)
    {
        if (persists_across_fire(u))
        {
            continuing_running.push_back(u);
        }
        else if (const std::optional<std::size_t> rec_target = net_.transition(TransitionId{u}).recovery_for;
                 rec_target.has_value() && persists_across_fire(*rec_target))
        {
            continuing_running.push_back(*rec_target);
        }
    }
    std::sort(continuing_running.begin(), continuing_running.end());
    continuing_running.erase(std::unique(continuing_running.begin(), continuing_running.end()),
                             continuing_running.end());

    StateClass prepared;
    prepared.marking = marking;
    if (firing_rule_->uses_job_clocks() || !probes_.empty())
    {
        recompute_sets(prepared, struct_enabled, struct_enabled);
        if (firing_rule_->uses_job_clocks())
        {
            build_layout(prepared);
            build_successor_zone(prepared, fired, elapsed, t);
        }
    }
    const PolicyContext context{net_, &prepared, &continuing_running, probes_, &elapsed, t};
    const std::vector<PolicyBranch> branches = firing_rule_->branches(struct_enabled, net_, context);

    const int h_lower = safe_negate_lower(elapsed.zone.get_constraint(0, idx));
    const int min_step_dwell = std::max(0, lower - std::max(0, h_lower));

    auto insert_sorted = [](TransitionSet &set, std::size_t val) {
        auto it = std::lower_bound(set.begin(), set.end(), val);
        if (it == set.end() || *it != val)
        {
            set.insert(it, val);
        }
    };
    auto erase_sorted = [](TransitionSet &set, std::size_t val) {
        auto it = std::lower_bound(set.begin(), set.end(), val);
        if (it != set.end() && *it == val)
        {
            set.erase(it);
        }
    };

    const auto emit_successor = [&](const PolicyBranch &branch, const DBM &fired_split,
                                    const TransitionSet &positive_mixed_recovery) {
        StateClass successor;
        successor.marking = marking;
        recompute_sets(successor, struct_enabled, branch.active);
        for (const std::size_t u : continuing_running)
        {
            if (!contains(branch.active, u) && firing_rule_->is_non_preemptive_transition(net_, u) &&
                firing_rule_->preserves_clock_when_suspended(net_, u))
            {
                successor.interrupted_running.push_back(u);
            }
        }

        // CRPD recovery scheduling via post-branch substitution:
        // `firing_rule_->branches()` schedules `u` itself using `u`'s exact core,
        // priority (including PIP/PCP inheritance), and job-clock ordering. Any
        // transition `u` in `recovery_pending` then substitutes its recovery
        // transition `r_u` into `priority_enabled` (moving `u` into `suspended`),
        // so `r_u` seamlessly inherits `u`'s scheduling priority and core slot.
        if (!base_recovery_pending.empty() || !just_preempted_definite.empty() || !positive_mixed_recovery.empty())
        {
            TransitionSet pending = base_recovery_pending;
            for (const std::size_t u : just_preempted_definite)
            {
                if (!contains(branch.active, u))
                {
                    pending.push_back(u);
                }
            }
            for (const std::size_t u : positive_mixed_recovery)
            {
                pending.push_back(u);
            }
            std::sort(pending.begin(), pending.end());
            pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
            successor.recovery_pending = pending;

            for (const std::size_t u : successor.recovery_pending)
            {
                const std::optional<std::size_t> rec_opt = net_.recovery_transition_of(u);
                if (!rec_opt.has_value())
                {
                    continue;
                }
                const std::size_t r_u = *rec_opt;
                insert_sorted(successor.struct_enabled, r_u);
                if (contains(successor.priority_enabled, u))
                {
                    erase_sorted(successor.priority_enabled, u);
                    insert_sorted(successor.priority_enabled, r_u);
                    insert_sorted(successor.suspended, u);
                }
                else
                {
                    insert_sorted(successor.suspended, r_u);
                }
            }
        }

        if (!config_.suspension_observer_transitions.empty())
        {
            const auto contains_any = [&](const TransitionSet &set) {
                for (const std::size_t obs_t : config_.suspension_observer_transitions)
                {
                    if (contains(set, obs_t))
                    {
                        return true;
                    }
                }
                return false;
            };
            const bool fired_obs =
                std::find(config_.suspension_observer_transitions.begin(), config_.suspension_observer_transitions.end(),
                          t) != config_.suspension_observer_transitions.end();
            const bool any_obs_persists =
                std::any_of(config_.suspension_observer_transitions.begin(),
                            config_.suspension_observer_transitions.end(),
                            [&](std::size_t obs_t) { return persists_across_fire(obs_t); });
            if (!fired_obs && any_obs_persists && contains_any(successor.struct_enabled))
            {
                bool pos_service = elapsed.observer_phase >= 1;
                if (!pos_service)
                {
                    for (const std::size_t obs_t : config_.suspension_observer_transitions)
                    {
                        if (persists_across_fire(obs_t) && contains(elapsed.priority_enabled, obs_t) &&
                            elapsed.has_exec_clock(obs_t) &&
                            fired_split.get_constraint(static_cast<std::size_t>(elapsed.exec_index(obs_t)), 0) > 0)
                        {
                            pos_service = true;
                            break;
                        }
                    }
                }
                if (!pos_service)
                {
                    successor.observer_phase = 0;
                }
                else if (contains_any(successor.priority_enabled))
                {
                    successor.observer_phase = 1;
                }
                else if (contains_any(successor.suspended))
                {
                    successor.observer_phase = 2;
                }
            }
        }
        build_layout(successor);
        build_successor_zone(successor, fired_split, elapsed, t);
        if (!apply_branch_constraints(successor, branch.constraints))
        {
            return;
        }
        successor.elapsed_time = elapsed.elapsed_time + min_step_dwell;
        force_completed_transitions(successor);
        result.push_back(std::move(successor));
    };

    result.reserve(branches.size());
    for (const PolicyBranch &branch : branches)
    {
        TransitionSet branch_mixed;
        for (const std::size_t u : just_preempted_mixed)
        {
            if (!contains(branch.active, u) && !contains(base_recovery_pending, u))
            {
                branch_mixed.push_back(u);
            }
        }
        if (branch_mixed.empty())
        {
            emit_successor(branch, fired, {});
            continue;
        }

        // Mixed-zone CRPD split: for each simultaneously preempted recoverable
        // transition with `0 == min h_u < max h_u`, emit both the zero-progress
        // regime (`h_u <= 0`, no recovery) and the positive-progress regime
        // (`recovery_pending` armed; closed DBM keeps `[0, max h_u]` conservatively
        // because strict `0 < h_u` requires strict DBM inequality bits).
        constexpr std::size_t kMaxFullSplitBits = 4;
        if (branch_mixed.size() <= kMaxFullSplitBits)
        {
            const std::size_t total_masks = std::size_t{1} << branch_mixed.size();
            for (std::size_t mask = 0; mask < total_masks; ++mask)
            {
                DBM fired_split = fired;
                TransitionSet pos_recovery;
                bool feasible = true;
                for (std::size_t bit = 0; bit < branch_mixed.size(); ++bit)
                {
                    const std::size_t u = branch_mixed[bit];
                    if ((mask & (std::size_t{1} << bit)) != 0)
                    {
                        pos_recovery.push_back(u);
                    }
                    else
                    {
                        const std::size_t uidx = static_cast<std::size_t>(elapsed.exec_index(u));
                        if (!fired_split.tighten(uidx, 0, 0))
                        {
                            feasible = false;
                            break;
                        }
                    }
                }
                if (feasible)
                {
                    emit_successor(branch, fired_split, pos_recovery);
                }
            }
        }
        else
        {
            // Guard against exponential fan-out when >4 cores simultaneously undergo
            // mixed-zone preemption: cover all-zero (exact zero-recovery BCRT) and
            // all-positive (sound recovery WCRT).
            DBM fired_zero = fired;
            bool zero_feasible = true;
            for (const std::size_t u : branch_mixed)
            {
                const std::size_t uidx = static_cast<std::size_t>(elapsed.exec_index(u));
                if (!fired_zero.tighten(uidx, 0, 0))
                {
                    zero_feasible = false;
                    break;
                }
            }
            if (zero_feasible)
            {
                emit_successor(branch, fired_zero, {});
            }
            emit_successor(branch, fired, branch_mixed);
        }
    }
    return result;
}

bool StateClassExplorer::fire(const StateClass &elapsed, std::size_t t, StateClass &successor) const
{
    std::vector<StateClass> successors = fire_all(elapsed, t);
    if (successors.empty())
    {
        return false;
    }
    if (successors.size() != 1)
    {
        throw std::runtime_error("firing has multiple admissible target active sets; use fire_all()");
    }
    successor = std::move(successors.front());
    return true;
}

std::size_t StateClassExplorer::hash_state_with_layout(std::uint32_t layout_id, const DBM &zone) const noexcept
{
    std::size_t seed =
        ankerl::unordered_dense::detail::wyhash::hash(zone.raw_matrix().data(), zone.raw_matrix().size() * sizeof(int));
    hash_combine(seed, layout_id);
    hash_combine(seed, zone.size());
    for (const std::size_t frozen : zone.frozen_clocks())
    {
        hash_combine(seed, frozen);
    }
    return seed;
}

void StateClassExplorer::canonicalize_state(StateClass &state) const
{
    if (canonicalizer_)
    {
        state = canonicalizer_(std::move(state));
        if (state.zone.size() > 0 && !state.zone.is_canonical())
        {
            state.zone.minimize();
        }
    }
}

void StateClassExplorer::record_task_overlap(std::span<const int> marking)
{
    if (!config_.stop_on_miss)
    {
        return;
    }
    if (task_overlapped_.size() != probes_.size())
    {
        task_overlapped_.assign(probes_.size(), 0);
    }
    for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
    {
        if (task_overlapped_[ordinal] != 0)
        {
            continue;
        }
        const JobClockProbe &probe = probes_[ordinal];
        int in_flight = 0;
        if (probe.entry_places.size() > 1)
        {
            // Conjunctive AND-join barrier (matches `MetricsAnalyzer::count_task_in_flight`):
            // ready jobs equal `min_{ep in entry_places} M(ep)` plus admitted tokens.
            int entry_jobs = std::numeric_limits<int>::max();
            for (const PlaceId ep : probe.entry_places)
            {
                entry_jobs = std::min(
                    entry_jobs, (ep.is_valid() && ep.index() < marking.size()) ? marking[ep.index()] : 0);
            }
            if (entry_jobs == std::numeric_limits<int>::max())
            {
                entry_jobs = 0;
            }
            int admitted_sum = 0;
            for (const PlaceId ap : probe.admitted_places)
            {
                if (ap.is_valid() && ap.index() < marking.size())
                {
                    admitted_sum += marking[ap.index()];
                }
            }
            in_flight = entry_jobs + admitted_sum;
        }
        else
        {
            for (const PlaceId p : probe.in_flight_places)
            {
                if (p.is_valid() && p.index() < marking.size())
                {
                    in_flight += marking[p.index()];
                }
            }
        }
        if (in_flight > 1)
        {
            task_overlapped_[ordinal] = 1;
        }
    }
}

bool StateClassExplorer::response_focus_reachable(const StateClass &state) const
{
    if (config_.response_dominance_task == NO_TASK || response_upstream_places_.empty())
    {
        return true;
    }
    const std::size_t limit = std::min(state.marking.size(), response_upstream_places_.size());
    for (std::size_t p = 0; p < limit; ++p)
    {
        if (response_upstream_places_[p] != 0 && state.marking[p] > 0)
        {
            return true;
        }
    }
    return false;
}

bool StateClassExplorer::check_stop_on_miss_edge(SCVertex source_vertex, const StateClass &source,
                                                 std::size_t transition, std::span<const int> target_marking,
                                                 int observed_response) const
{
    if (!config_.stop_on_miss || config_.canonicalization != CanonicalizationMode::Equality ||
        config_.reduction != ReductionMode::None || config_.extrapolation || static_cast<bool>(canonicalizer_))
    {
        return false;
    }
    // DBM `observed_response` is exact only when no stopwatch zone over-approximation
    // can occur (either `--response-dominance` enforces point-only frozen clocks, or
    // no transition can freeze a clock). Otherwise fall through to concrete replay so
    // stopwatch DBM over-approximation never triggers a false early stop-on-miss.
    const bool exact_dbm_observation = (config_.response_dominance_task != NO_TASK) ||
                                       (!has_stopwatch_transitions() && !firing_rule_->uses_laxity_clocks());
    if (observation_active() && exact_dbm_observation)
    {
        for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
        {
            const JobClockProbe &probe = probes_[ordinal];
            if (probe.deadline <= 0)
            {
                continue;
            }
            bool completes = false;
            if (!probe.completion_transitions.empty())
            {
                for (const TransitionId tid : probe.completion_transitions)
                {
                    if (tid.index() == transition)
                    {
                        completes = true;
                        break;
                    }
                }
            }
            else if (probe.exit_place.is_valid() && probe.exit_place.index() < target_marking.size() &&
                     probe.exit_place.index() < source.marking.size())
            {
                completes = target_marking[probe.exit_place.index()] > source.marking[probe.exit_place.index()];
            }
            if (!completes)
            {
                continue;
            }
            if (ordinal < task_overlapped_.size() && task_overlapped_[ordinal] != 0)
            {
                continue;
            }
            const int cap = observation_cap(ordinal);
            if (observed_response < 0)
            {
                continue;
            }
            if (observed_response == INF_TIME)
            {
                if (cap != INF_TIME)
                {
                    return true;
                }
                continue;
            }
            if (observed_response > probe.deadline || (cap != INF_TIME && observed_response >= cap))
            {
                return true;
            }
        }
        return false;
    }

    if (firing_rule_->uses_job_clocks())
    {
        // Greedy fixed-priority replay does not enforce EDF/FIFO/LLF branch constraints.
        return false;
    }

    for (std::size_t ordinal = 0; ordinal < probes_.size(); ++ordinal)
    {
        const JobClockProbe &probe = probes_[ordinal];
        if (probe.deadline <= 0)
        {
            continue;
        }
        const auto step_completes_probe = [&](std::size_t fired_t, std::span<const int> prev_m,
                                              std::span<const int> next_m) -> bool {
            if (!probe.completion_transitions.empty())
            {
                for (const TransitionId tid : probe.completion_transitions)
                {
                    if (tid.index() == fired_t)
                    {
                        return true;
                    }
                }
                return false;
            }
            return probe.exit_place.is_valid() && probe.exit_place.index() < next_m.size() &&
                   probe.exit_place.index() < prev_m.size() &&
                   next_m[probe.exit_place.index()] > prev_m[probe.exit_place.index()];
        };

        if (!step_completes_probe(transition, source.marking, target_marking))
        {
            continue;
        }
        if (ordinal < task_overlapped_.size() && task_overlapped_[ordinal] != 0)
        {
            continue;
        }
        // Walk BFS parent chain back to root and simulate greedy max-delay schedule
        // to obtain a certified feasible lower bound on response time.
        std::vector<SCVertex> chain_vertices;
        std::vector<std::size_t> chain_transitions;
        chain_transitions.push_back(transition);
        SCVertex cur = source_vertex;
        while (cur < bfs_parent_vertex_.size() && bfs_parent_vertex_[cur] != cur)
        {
            chain_vertices.push_back(cur);
            chain_transitions.push_back(bfs_parent_transition_[cur]);
            cur = bfs_parent_vertex_[cur];
        }
        chain_vertices.push_back(cur);
        std::reverse(chain_vertices.begin(), chain_vertices.end());
        std::reverse(chain_transitions.begin(), chain_transitions.end());

        const std::size_t nt = net_.num_transitions();
        std::vector<long long> clocks(nt, 0);
        std::vector<long long> release_start;
        const auto is_probe_ready = [&](std::span<const int> m) {
            if (!probe.entry_places.empty())
            {
                for (const PlaceId ep : probe.entry_places)
                {
                    if (!ep.is_valid() || ep.index() >= m.size() || m[ep.index()] <= 0)
                    {
                        return false;
                    }
                }
                return true;
            }
            return probe.entry_place.is_valid() && probe.entry_place.index() < m.size() &&
                   m[probe.entry_place.index()] > 0;
        };

        long long elapsed_total = 0;
        if (is_probe_ready(graph_.discrete(chain_vertices.front()).marking))
        {
            release_start.push_back(0);
        }
        bool feasible = true;
        for (std::size_t step = 0; step < chain_transitions.size(); ++step)
        {
            const SCVertex v = chain_vertices[step];
            const std::size_t fired_t = chain_transitions[step];
            const auto &disc = graph_.discrete(v);
            long long max_delta = INF_TIME;
            for (const std::size_t act : disc.priority_enabled)
            {
                const int up = effective_latest(act);
                if (up != INF_TIME)
                {
                    const long long rem = static_cast<long long>(up) - clocks[act];
                    if (rem < 0)
                    {
                        feasible = false;
                        break;
                    }
                    max_delta = (max_delta == INF_TIME) ? rem : std::min(max_delta, rem);
                }
            }
            if (!feasible)
            {
                break;
            }
            const long long min_delta =
                std::max<long long>(0, static_cast<long long>(effective_earliest(fired_t)) - clocks[fired_t]);
            if (max_delta != INF_TIME && min_delta > max_delta)
            {
                feasible = false;
                break;
            }
            const long long delta = (max_delta == INF_TIME) ? min_delta : max_delta;
            elapsed_total += delta;
            for (const std::size_t act : disc.priority_enabled)
            {
                clocks[act] += delta;
            }
            clocks[fired_t] = 0;

            const bool is_last_step = (step + 1 >= chain_vertices.size());
            const std::span<const int> next_m =
                is_last_step ? target_marking : std::span<const int>(graph_.discrete(chain_vertices[step + 1]).marking);
            if (!is_last_step)
            {
                const auto &next_disc = graph_.discrete(chain_vertices[step + 1]);
                for (std::size_t u = 0; u < nt; ++u)
                {
                    if (u != fired_t && (!contains(next_disc.struct_enabled, u) ||
                                         !net_.is_persistently_enabled(disc.marking, TransitionId{fired_t},
                                                                       TransitionId{u})))
                    {
                        clocks[u] = 0;
                    }
                    else if (!contains(next_disc.priority_enabled, u) &&
                             ((firing_rule_->resets_on_preemption(net_, u) &&
                               net_.transition(TransitionId{u}).suspendable) ||
                              !firing_rule_->preserves_clock_when_suspended(net_, u)))
                    {
                        clocks[u] = 0;
                    }
                }
                if (step_completes_probe(fired_t, disc.marking, next_m) && !release_start.empty())
                {
                    release_start.erase(release_start.begin());
                }
                if (!is_probe_ready(disc.marking) && is_probe_ready(next_m))
                {
                    release_start.push_back(elapsed_total);
                }
            }
        }
        if (feasible && !release_start.empty())
        {
            const long long resp = elapsed_total - release_start.front();
            if (resp > probe.deadline)
            {
                return true;
            }
        }
    }
    return false;
}

bool StateClassExplorer::has_work_remaining(SCVertex v) const
{
    const auto &marking = graph_.discrete(v).marking;
    for (const JobClockProbe &probe : probes_)
    {
        if (probe_in_flight(probe, marking))
        {
            return true;
        }
    }
    return false;
}

bool StateClassExplorer::find_match(const StateClass &state, std::uint32_t layout_id, std::size_t zone_hash,
                                    SCVertex &match) const
{
    const std::size_t dim = state.zone.size();
    const auto &raw = state.zone.raw_matrix();
    const int *cand_ptr = raw.data();
    const std::size_t total = raw.size();
    const auto &cand_frozen = state.zone.frozen_clocks();

    if (config_.reduction == ReductionMode::UpperBound || config_.canonicalization != CanonicalizationMode::Equality)
    {
        const auto it = vertices_by_layout_.find(layout_id);
        if (it == vertices_by_layout_.end())
        {
            return false;
        }
        for (const SCVertex candidate : it->second)
        {
            if (graph_.zone_dim(candidate) != dim)
            {
                continue;
            }
            const auto *ef = graph_.frozen_clocks(candidate);
            if (ef == nullptr ? !cand_frozen.empty() : *ef != cand_frozen)
            {
                continue;
            }
            if (total == 0 || detail::zone_included_in(cand_ptr, graph_.zone_data(candidate), total))
            {
                match = candidate;
                return true;
            }
        }
        return false;
    }

    const auto it = vertices_by_hash_.find(zone_hash);
    if (it == vertices_by_hash_.end())
    {
        return false;
    }
    const std::size_t byte_len = total * sizeof(int);
    for (const SCVertex candidate : it->second)
    {
        if (graph_.layout_id(candidate) != layout_id || graph_.zone_dim(candidate) != dim)
        {
            continue;
        }
        if (byte_len > 0 && std::memcmp(cand_ptr, graph_.zone_data(candidate), byte_len) != 0)
        {
            continue;
        }
        const auto *ef = graph_.frozen_clocks(candidate);
        if (ef == nullptr ? !cand_frozen.empty() : *ef != cand_frozen)
        {
            continue;
        }
        match = candidate;
        return true;
    }
    return false;
}

SCVertex StateClassExplorer::add_state(StateClass state, std::optional<std::uint32_t> known_layout_id,
                                       std::optional<std::size_t> known_zone_hash)
{
    state.id = next_id_++;
    record_task_overlap(state.marking);
    const std::uint32_t lid = known_layout_id.value_or(graph_.layouts().intern(state));

    if (config_.reduction == ReductionMode::UpperBound || config_.canonicalization != CanonicalizationMode::Equality)
    {
        const SCVertex v = graph_.add_compact_vertex(state.id, lid, state.zone);
        vertices_by_layout_[lid].push_back(v);
        return v;
    }
    const std::size_t hash = known_zone_hash.value_or(hash_state_with_layout(lid, state.zone));
    const SCVertex v = graph_.add_compact_vertex(state.id, lid, state.zone);
    vertices_by_hash_[hash].push_back(v);
    if (config_.response_dominance_task != NO_TASK &&
        graph_.discrete(v).release_index(config_.response_dominance_task) > 0)
    {
        vertices_by_layout_[lid].push_back(v);
    }
    return v;
}

bool StateClassExplorer::response_dominated(const StateClass &state, std::uint32_t layout_id) const
{
    if (config_.response_dominance_task == NO_TASK)
    {
        return false;
    }
    const int age = state.release_index(config_.response_dominance_task);
    if (age <= 0)
    {
        return false;
    }
    const auto bucket = vertices_by_layout_.find(layout_id);
    if (bucket == vertices_by_layout_.end())
    {
        return false;
    }
    const std::size_t dim = state.zone.size();
    const auto &raw = state.zone.raw_matrix();
    const std::size_t relaxed_col = static_cast<std::size_t>(age);
    if (relaxed_col >= dim)
    {
        return false;
    }

    for (const SCVertex v : bucket->second)
    {
        if (graph_.zone_dim(v) != dim)
        {
            continue;
        }
        const int *existing = graph_.zone_data(v);
        bool dominated = true;
        for (std::size_t i = 0; i < dim && dominated; ++i)
        {
            const std::size_t row = i * dim;
            for (std::size_t j = 0; j < dim; ++j)
            {
                if (j == relaxed_col || existing[row + j] == INF_TIME)
                {
                    continue;
                }
                if (raw[row + j] > existing[row + j])
                {
                    dominated = false;
                    break;
                }
            }
        }
        if (dominated)
        {
            return true;
        }
    }
    return false;
}

StateClassExplorer::ExpandResult StateClassExplorer::expand_vertex(SCVertex u, std::size_t max_states)
{
    ExpandResult out;
    auto &records = out.records;

    struct EntryBounds
    {
        bool has_clock = false;
        int low = 0;
        int high = 0;
    };

    std::vector<std::size_t> enabled;
    std::vector<EntryBounds> entry_bounds;
    StateClass elapsed;
    {
        const StateClass current = graph_.vertex(u);
        if (!response_focus_reachable(current))
        {
            out.pruned_by_dominance = true;
            return out;
        }
        elapsed = time_elapse(current);
        enabled.assign(current.priority_enabled.begin(), current.priority_enabled.end());
        entry_bounds.resize(enabled.size());
        for (std::size_t k = 0; k < enabled.size(); ++k)
        {
            const int hcidx = current.exec_index(enabled[k]);
            if (hcidx > 0)
            {
                const std::size_t cidx = static_cast<std::size_t>(hcidx);
                entry_bounds[k] = {true, safe_negate_lower(current.zone.get_constraint(0, cidx)),
                                   current.zone.get_constraint(cidx, 0)};
            }
        }
    }

    // Exact maximum feasible dwell time in state `u` across all active transitions:
    //   delta_max = min_{act in E_pri, latest(act) < inf} (latest(act) - entry_low(act)).
    int state_max_dwell = INF_TIME;
    for (std::size_t j = 0; j < enabled.size(); ++j)
    {
        const int u_up = effective_latest(enabled[j]);
        if (u_up == INF_TIME || !entry_bounds[j].has_clock ||
            entry_bounds[j].low == std::numeric_limits<int>::min())
        {
            continue;
        }
        const long long diff = static_cast<long long>(u_up) - static_cast<long long>(entry_bounds[j].low);
        const int bound = diff >= INF_TIME ? INF_TIME : static_cast<int>(std::max<long long>(0, diff));
        if (bound < state_max_dwell)
        {
            state_max_dwell = bound;
        }
    }

    for (std::size_t k = 0; k < enabled.size(); ++k)
    {
        const std::size_t t = enabled[k];
        if (!is_firable(elapsed, t))
        {
            continue;
        }

        const std::size_t hidx = static_cast<std::size_t>(elapsed.exec_index(t));
        const int h_low = safe_negate_lower(elapsed.zone.get_constraint(0, hidx));
        const int h_high = elapsed.zone.get_constraint(hidx, 0);
        const int up = effective_latest(t);
        const int fire_min = std::max({0, effective_earliest(t), h_low});
        int fire_max = h_high;
        if (up != INF_TIME && (fire_max == INF_TIME || up < fire_max))
        {
            fire_max = up;
        }

        int dwell_min = fire_min;
        int dwell_max = fire_max;
        if (entry_bounds[k].has_clock)
        {
            const int entry_low = entry_bounds[k].low;
            const int entry_high = entry_bounds[k].high;
            dwell_min = (entry_high == INF_TIME) ? 0 : std::max(0, fire_min - entry_high);
            if (fire_max == INF_TIME || entry_low == std::numeric_limits<int>::min())
            {
                dwell_max = INF_TIME;
            }
            else
            {
                const long long diff = static_cast<long long>(fire_max) - static_cast<long long>(entry_low);
                dwell_max = diff >= INF_TIME ? INF_TIME : static_cast<int>(std::max<long long>(0, diff));
            }
        }
        if (state_max_dwell != INF_TIME && (dwell_max == INF_TIME || state_max_dwell < dwell_max))
        {
            dwell_max = std::max(dwell_min, state_max_dwell);
        }
        FiringEdge edge(static_cast<int>(t), fire_min, fire_max);
        edge.dwell_min = dwell_min;
        edge.dwell_max = dwell_max;

        std::vector<StateClass> successors = fire_all(elapsed, t);
        if (!successors.empty())
        {
            firing_rule_->on_transition_fired(elapsed, t, net_);
        }
        if (observation_active() && !successors.empty())
        {
            edge.observed_response = observe_completion(elapsed, t, successors.front().marking);
        }
        for (StateClass &successor : successors)
        {
            if (config_.extrapolation)
            {
                successor.zone.extrapolate(extrapolation_k_);
            }
            canonicalize_state(successor);

            const std::uint32_t lid = graph_.layouts().intern(successor);
            const std::size_t zhash = (config_.canonicalization == CanonicalizationMode::Equality &&
                                       config_.reduction != ReductionMode::UpperBound)
                                          ? hash_state_with_layout(lid, successor.zone)
                                          : 0;

            SCVertex v = 0;
            if (find_match(successor, lid, zhash, v))
            {
                stats_.dedup_hits++;
                if (config_.reduction == ReductionMode::UpperBound)
                {
                    stats_.zone_merges++;
                    if (merge_targets_.insert(v).second)
                    {
                        stats_.merged_states++;
                    }
                }
                graph_.add_edge(u, v, edge);
                stats_.total_transitions++;
                records.push_back({v, edge, false});
                if (check_stop_on_miss_edge(u, elapsed, t, graph_.discrete(v).marking, edge.observed_response))
                {
                    stats_.stopped_on_miss = true;
                    stats_.truncated = true;
                    return out;
                }
                continue;
            }

            if (response_dominated(successor, lid))
            {
                ++stats_.response_dominated;
                out.pruned_by_dominance = true;
                continue;
            }

            if (stats_.total_states >= max_states)
            {
                stats_.truncated = true;
                continue;
            }

            v = add_state(std::move(successor), lid, zhash);
            if (bfs_parent_vertex_.size() <= v)
            {
                bfs_parent_vertex_.resize(v + 1, v);
                bfs_parent_transition_.resize(v + 1, NO_TRANSITION);
            }
            bfs_parent_vertex_[v] = u;
            bfs_parent_transition_[v] = t;
            stats_.total_states++;
            graph_.add_edge(u, v, edge);
            stats_.total_transitions++;
            records.push_back({v, edge, true});
            if (check_stop_on_miss_edge(u, elapsed, t, graph_.discrete(v).marking, edge.observed_response))
            {
                stats_.stopped_on_miss = true;
                stats_.truncated = true;
                return out;
            }
        }
    }
    return out;
}

std::size_t StateClassExplorer::build(std::size_t max_states)
{
    const std::size_t effective_max_states = std::min(max_states, config_.max_states);
    if (config_.response_dominance_task != NO_TASK &&
        (!observation_active() || config_.saturate_observation || firing_rule_->uses_job_clocks() ||
         firing_rule_->preemption_mode() != PreemptionMode::Resume ||
         config_.canonicalization != CanonicalizationMode::Equality || config_.reduction != ReductionMode::None ||
         config_.time_horizon.has_value() || config_.extrapolation || static_cast<bool>(canonicalizer_)))
    {
        throw UnsupportedClassError("--response-dominance requires unsaturated observation and exact scheduling zones",
                                    "option:response-dominance");
    }
    if (job_clock_layout())
    {
        if (config_.extrapolation)
        {
            throw UnsupportedClassError("k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states",
                                        "option:extrapolation");
        }
        if (static_cast<bool>(canonicalizer_))
        {
            throw UnsupportedClassError(
                "task-symmetry reduction is not implemented for job-clock (EDF/FIFO/LLF) states", "option:symmetry");
        }
    }

    graph_.clear();
    vertices_by_layout_.clear();
    vertices_by_hash_.clear();
    merge_targets_.clear();
    task_overlapped_.clear();
    overflow_scratch_.clear();
    overflow_flags_.assign(net_.num_places(), 0);
    bfs_parent_vertex_.clear();
    bfs_parent_transition_.clear();
    stats_ = Statistics{};
    next_id_ = 0;
    initial_vertex_ = 0;
    initial_vertices_.clear();
    reset_dbm_instrumentation();
    build_start_ = std::chrono::steady_clock::now();
    budget_check_counter_ = 0;

    std::vector<StateClass> initial_states = compute_initial_classes();
    if (initial_states.empty())
    {
        return 0;
    }

    initial_vertices_.reserve(initial_states.size());
    for (StateClass &initial : initial_states)
    {
        if (config_.extrapolation)
        {
            initial.zone.extrapolate(extrapolation_k_);
        }
        canonicalize_state(initial);
        if (static_cast<bool>(canonicalizer_))
        {
            const std::uint32_t lid = graph_.layouts().intern(initial);
            const std::size_t zhash = (config_.canonicalization == CanonicalizationMode::Equality &&
                                       config_.reduction != ReductionMode::UpperBound)
                                          ? hash_state_with_layout(lid, initial.zone)
                                          : 0;
            SCVertex existing = 0;
            if (find_match(initial, lid, zhash, existing))
            {
                stats_.dedup_hits++;
                continue;
            }
            if (stats_.total_states >= effective_max_states)
            {
                stats_.truncated = true;
                break;
            }
            const SCVertex v = add_state(std::move(initial), lid, zhash);
            if (bfs_parent_vertex_.size() <= v)
            {
                bfs_parent_vertex_.resize(v + 1, v);
                bfs_parent_transition_.resize(v + 1, NO_TRANSITION);
            }
            bfs_parent_vertex_[v] = v;
            initial_vertices_.push_back(v);
            stats_.total_states++;
            continue;
        }
        if (stats_.total_states >= effective_max_states)
        {
            stats_.truncated = true;
            break;
        }
        const SCVertex v = add_state(std::move(initial));
        if (bfs_parent_vertex_.size() <= v)
        {
            bfs_parent_vertex_.resize(v + 1, v);
            bfs_parent_transition_.resize(v + 1, NO_TRANSITION);
        }
        bfs_parent_vertex_[v] = v;
        initial_vertices_.push_back(v);
        stats_.total_states++;
    }
    if (!initial_vertices_.empty())
    {
        initial_vertex_ = initial_vertices_.front();
    }

    const bool exact_deadlock_certifiable =
        config_.stop_on_miss && config_.canonicalization == CanonicalizationMode::Equality &&
        config_.reduction == ReductionMode::None && !config_.extrapolation && !static_cast<bool>(canonicalizer_);

    if (!config_.time_horizon.has_value())
    {
        std::vector<SCVertex> frontier = initial_vertices_;
        while (!frontier.empty())
        {
            std::vector<SCVertex> next_frontier;
            for (const SCVertex u : frontier)
            {
                if (resource_budget_exhausted())
                {
                    break;
                }
                const ExpandResult expanded = expand_vertex(u, effective_max_states);
                if (exact_deadlock_certifiable && !stats_.stopped_on_miss && !stats_.truncated &&
                    !expanded.pruned_by_dominance && graph_.out_edges(u).empty() && has_work_remaining(u))
                {
                    stats_.certified_deadlock_vertex = u;
                    stats_.stopped_on_miss = true;
                    stats_.truncated = true;
                    break;
                }
                for (const ExpansionRecord &record : expanded.records)
                {
                    if (record.is_new)
                    {
                        next_frontier.push_back(record.target);
                    }
                }
                if (stats_.stopped_on_miss || stats_.truncated)
                {
                    break;
                }
            }
            if (stats_.stopped_on_miss || stats_.truncated)
            {
                break;
            }
            frontier = std::move(next_frontier);
        }
    }
    else
    {
        struct QueueEntry
        {
            long long time = 0;
            SCVertex vertex = 0;
        };
        struct LaterFirst
        {
            bool operator()(const QueueEntry &left, const QueueEntry &right) const noexcept
            {
                return left.time > right.time;
            }
        };
        const int horizon = *config_.time_horizon;
        std::priority_queue<QueueEntry, std::vector<QueueEntry>, LaterFirst> queue;
        const std::size_t initial_count = graph_.num_vertices();
        std::vector<long long> min_time(initial_count, 0);
        std::vector<char> settled(initial_count, 0);
        for (const SCVertex v : initial_vertices_)
        {
            queue.push({0, v});
        }
        while (!queue.empty())
        {
            const QueueEntry entry = queue.top();
            queue.pop();
            const std::size_t u_index = entry.vertex;
            if (settled[u_index] != 0 || entry.time != min_time[u_index])
            {
                continue;
            }
            settled[u_index] = 1;
            if (entry.time > static_cast<long long>(horizon))
            {
                stats_.horizon_pruned_states++;
                stats_.horizon_truncated = true;
                continue;
            }
            if (resource_budget_exhausted())
            {
                break;
            }
            const ExpandResult expanded = expand_vertex(entry.vertex, effective_max_states);
            if (exact_deadlock_certifiable && !stats_.stopped_on_miss && !stats_.truncated &&
                !expanded.pruned_by_dominance && graph_.out_edges(entry.vertex).empty() &&
                has_work_remaining(entry.vertex))
            {
                stats_.certified_deadlock_vertex = entry.vertex;
                stats_.stopped_on_miss = true;
                stats_.truncated = true;
                break;
            }
            for (const ExpansionRecord &record : expanded.records)
            {
                const std::size_t target_index = record.target;
                if (min_time.size() <= target_index)
                {
                    min_time.resize(target_index + 1, 0);
                    settled.resize(target_index + 1, 0);
                }
                const long long candidate = entry.time + static_cast<long long>(record.edge.dwell_min);
                if (record.is_new || candidate < min_time[target_index])
                {
                    min_time[target_index] = candidate;
                    queue.push({candidate, record.target});
                }
            }
            if (stats_.stopped_on_miss || stats_.truncated)
            {
                break;
            }
        }
    }

    for (std::size_t p = 0; p < overflow_flags_.size(); ++p)
    {
        if (overflow_flags_[p] != 0)
        {
            stats_.overflowed_places.push_back(PlaceId{p});
        }
    }

    const std::string horizon_label =
        config_.time_horizon.has_value() ? std::to_string(*config_.time_horizon) : std::string("off");
    spdlog::info("[SCG] build complete: states={}, transitions={}, dedup_hits={}, zone_merges={}, "
                 "merged_states={}, truncated={}, horizon={}, horizon_pruned={}, dbm_minimize_calls={}",
                 stats_.total_states, stats_.total_transitions, stats_.dedup_hits, stats_.zone_merges,
                 stats_.merged_states, stats_.truncated ? "true" : "false", horizon_label, stats_.horizon_pruned_states,
                 get_dbm_instrumentation().minimize_calls);

    return stats_.total_states;
}

} // namespace ptpn::engine
