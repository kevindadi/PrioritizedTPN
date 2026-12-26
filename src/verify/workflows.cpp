// Verification workflow orchestration (`run_analysis_workflow`,
// `run_net_workflow`, `record_analysis_diagnostics`).
//
// Soundness invariants maintained across reduction modes:
//   - Symmetry (`WorkflowReduction::Symmetry`): pins observer/suspension-target
//     tasks via `excluded_tasks`, disables unpermuted quotient Path-LP and
//     lower-bound certification (`exact_wcrt = false`, `lb_valid = false`) when
//     a nontrivial symmetry quotient is applied, and uses raw DBM dwell DP plus
//     symmetric-orbit pooling.
//   - Cone (`WorkflowReduction::Cone`): forwards `stop_on_miss` and matching-task
//     `suspension_observer_transitions`, deduplicates overflow places and
//     identical-cone deadlocks, and offsets per-cone deadlock vertex IDs so
//     distinct cones never collide.
//   - Screen (`WorkflowReduction::Screen`): Stage 1 (`UpperBound`) is an
//     over-approximation whose uncertified deadlocks and overflows are NEVER
//     retained directly; any Stage-1 deadlock or overflow forces exact Stage-2
//     cone refinement over the covering tasks, and `deadlock_analysis_certified`
//     is set only when all covering cones finish cleanly without truncation.
//   - Focused response (`--priority-wcrt` / `--response-dominance`): guarded
//     uniformly across both `run_analysis_workflow` and `run_net_workflow`.
//   - Diagnostics (`record_analysis_diagnostics`): every `Unschedulable` report
//     emits at least one `R-ANA-*` diagnostic (including non-deadline certified
//     non-completion tasks/chains via `R-ANA-002` and CLI-threshold suspension
//     violations via `R-ANA-006`).

#include "verify/workflows.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <set>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "lower/lower.h"
#include "passes/cone_projection.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/priority_projection.h"
#include "passes/probes.h"
#include "passes/symmetry.h"

namespace ptpn::verify
{

namespace
{

using Clock = std::chrono::steady_clock;

long long elapsed_ms(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

long long lcm_ll(long long a, long long b)
{
    if (a == 0 || b == 0)
    {
        return 0;
    }
    const long long divisor = std::gcd(a, b);
    return (a / divisor) * b;
}

void add_hyperperiod_and_cores(const petri::Net &net, const lower::LoweringTrace &trace, MetricsReport &report)
{
    long long hyperperiod = 0;
    std::set<int> cores;
    for (const auto &task : trace.tasks)
    {
        if (task.period > 0)
        {
            hyperperiod = hyperperiod == 0 ? task.period : lcm_ll(hyperperiod, task.period);
        }
        if (task.core >= 0)
        {
            cores.insert(task.core);
        }
    }
    report.hyperperiod = hyperperiod;
    for (auto &metrics : report.tasks)
    {
        metrics.jobs_per_hyperperiod =
            (metrics.period > 0 && hyperperiod > 0) ? static_cast<int>(hyperperiod / metrics.period) : 0;
    }
    for (int core : cores)
    {
        CoreMetrics cm;
        cm.core = core;
        cm.capacity = std::max(1, net.parallelism_of_core(core));
        cm.policy = tdg::to_string(trace.policy_for_core(core));
        if (const lower::CoreTraceInfo *ci = trace.core_info(core))
        {
            cm.core_type = ci->type;
            cm.speed = ci->speed;
            cm.capacity = ci->capacity;
            cm.policy = tdg::to_string(ci->policy);
        }
        for (const auto &task : trace.tasks)
        {
            if (task.core != core || task.period <= 0)
            {
                continue;
            }
            const bool is_sporadic =
                task.periodic_transition.has_value() && task.periodic_transition->is_valid() &&
                task.periodic_transition->index() < net.num_transitions() &&
                net.transition(*task.periodic_transition).time_interval.effective_latest() == kInfTime;
            if (!is_sporadic)
            {
                cm.util_min += static_cast<double>(task.bcet) / task.period;
            }
            cm.util_max += static_cast<double>(task.wcet) / task.period;
        }
        report.cores.push_back(std::move(cm));
    }
}

void merge_channel_metrics(std::vector<ChannelMetrics> &dst, const std::vector<ChannelMetrics> &src,
                           bool replace_existing = false)
{
    for (const ChannelMetrics &ch : src)
    {
        auto it = std::find_if(dst.begin(), dst.end(), [&](const ChannelMetrics &existing) {
            return existing.source == ch.source && existing.target == ch.target;
        });
        if (it == dst.end())
        {
            dst.push_back(ch);
        }
        else if (replace_existing)
        {
            *it = ch;
        }
        else
        {
            it->max_occupancy = std::max(it->max_occupancy, ch.max_occupancy);
            it->overflow = it->overflow || ch.overflow;
            it->overflow_certified = it->overflow_certified || ch.overflow_certified;
        }
    }
}

/// Resolves the report's effective CRPD recovery cost consistently across full,
/// cone, and screen modes. When the caller explicitly overrides `--recovery-cost`
/// (including `--recovery-cost 0`) or supplies a positive value, that override
/// takes precedence over TDG/trace `preemption_cost`.
int effective_report_recovery_cost(const lower::LoweringTrace *trace, const AnalysisOptions &options)
{
    if (options.recovery_cost_explicit || options.recovery_cost > 0)
    {
        return std::max(0, options.recovery_cost);
    }
    int max_cost = 0;
    if (trace != nullptr)
    {
        max_cost = std::max(max_cost, trace->default_preemption_cost);
        for (const auto &tt : trace->tasks)
        {
            max_cost = std::max(max_cost, tt.preemption_cost);
        }
    }
    return max_cost;
}

/// Validates focused-response option preconditions (`--priority-wcrt` and
/// `--response-dominance`) consistently for both TDG and raw-net workflows.
void validate_focused_response_options(const AnalysisOptions &options, petri::TieMode effective_tie)
{
    if (options.priority_wcrt_task.empty() && options.response_dominance_task.empty())
    {
        return;
    }
    if (!options.priority_wcrt_task.empty() && !options.response_dominance_task.empty() &&
        options.priority_wcrt_task != options.response_dominance_task)
    {
        throw UnsupportedClassError("--priority-wcrt and --response-dominance cannot target different tasks ('" +
                                        options.priority_wcrt_task + "' vs '" + options.response_dominance_task + "')",
                                    "option:response-dominance");
    }
    const std::string option = options.response_dominance_task.empty() ? "priority-wcrt" : "response-dominance";
    if (!options.run_analysis || options.reduction != WorkflowReduction::None || options.extrapolation ||
        options.time_horizon.has_value() || !options.completion_observation || effective_tie != petri::TieMode::Fifo ||
        options.canonicalization != engine::CanonicalizationMode::Equality)
    {
        throw UnsupportedClassError("--" + option + " requires exact equality exploration with FIFO ties",
                                    "option:" + option);
    }
}

/// Collects execution transition indices for `observer_task` within `trace`.
/// Throws `UnsupportedClassError` if `observer_task` is absent from `trace`.
std::vector<std::size_t> collect_suspension_observer_transitions(const lower::LoweringTrace &trace,
                                                                 std::string_view observer_task)
{
    std::vector<std::size_t> transitions;
    bool found = false;
    for (const auto &tt : trace.tasks)
    {
        if (tt.name == observer_task)
        {
            found = true;
            for (const TransitionId tid : tt.exec_transitions)
            {
                if (tid.is_valid())
                {
                    transitions.push_back(tid.index());
                }
            }
        }
    }
    if (!found)
    {
        throw UnsupportedClassError("suspension observer target '" + std::string(observer_task) +
                                        "' not found in analysis results",
                                    "task:" + std::string(observer_task));
    }
    return transitions;
}

/// Canonical task-set key identifying a projected cone so identical cones do
/// not double-count shared deadlock states.
std::vector<std::string> cone_task_key(const lower::LoweringTrace &cone_trace)
{
    std::vector<std::string> key;
    key.reserve(cone_trace.tasks.size());
    for (const auto &tt : cone_trace.tasks)
    {
        key.push_back(tt.name);
    }
    std::sort(key.begin(), key.end());
    key.erase(std::unique(key.begin(), key.end()), key.end());
    return key;
}

bool run_cone_mode(const lower::LoweredSystem &system, const AnalysisOptions &options, AnalysisWorkflowResult &out)
{
    if (system.trace.tasks.empty() || !system.trace.chains.empty())
    {
        return false;
    }

    const auto start = Clock::now();
    MetricsReport merged;
    merged.exact = true;
    merged.bounded = true;
    merged.wcrt_lb_valid = true;
    merged.deadlock_analysis_certified = true;

    std::vector<TaskMetrics> task_metrics;
    task_metrics.reserve(system.trace.tasks.size());
    bool any_horizon_truncated = false;
    bool any_max_states_truncated = false;
    std::string budget_reason;
    std::size_t total_horizon_pruned = 0;
    std::set<std::string> seen_overflow_places;
    std::set<std::vector<std::string>> seen_deadlock_cones;
    std::size_t cone_state_offset = 0;

    for (const auto &task_trace : system.trace.tasks)
    {
        lower::LoweredSystem cone;
        try
        {
            cone = passes::project_task_cone(system, task_trace.name);
        }
        catch (const std::exception &error)
        {
            spdlog::warn("[CONE] Cannot project task '{}': {}", task_trace.name, error.what());
            return false;
        }

        engine::ExplorationConfig cfg;
        cfg.canonicalization = options.canonicalization;
        cfg.extrapolation = options.extrapolation;
        cfg.project_suspension_clocks = options.project_suspension_clocks;
        cfg.completion_observation = false;
        cfg.stop_on_miss = options.stop_on_miss;
        cfg.time_horizon = options.time_horizon;
        cfg.max_states = options.max_states;
        cfg.budget = options.budget;
        if (!options.suspension_observer_task.empty() && task_trace.name == options.suspension_observer_task)
        {
            cfg.suspension_observer_transitions =
                collect_suspension_observer_transitions(cone.trace, options.suspension_observer_task);
        }

        engine::StateClassExplorer explorer(cone.net, cfg,
                                            passes::ext::make_scheduler_rule(cone.trace.policy, cone.net, &cone.trace),
                                            passes::build_job_probes(cone.net, cone.trace));
        explorer.build(options.max_states);

        const auto &stats = explorer.statistics();
        const bool cone_horizon_trunc = options.time_horizon.has_value() && stats.horizon_truncated;
        const bool cone_max_states_trunc = stats.truncated && !stats.budget_exhausted && !stats.stopped_on_miss;
        any_horizon_truncated = any_horizon_truncated || cone_horizon_trunc;
        any_max_states_truncated = any_max_states_truncated || cone_max_states_trunc;
        if (stats.budget_exhausted && budget_reason.empty())
        {
            budget_reason = stats.budget_reason;
        }
        total_horizon_pruned += stats.horizon_pruned_states;
        const bool cone_exact = options.canonicalization == engine::CanonicalizationMode::Equality &&
                                !options.extrapolation && !stats.truncated && !cone_horizon_trunc;
        merged.exact = merged.exact && cone_exact;
        merged.truncated = merged.truncated || stats.truncated;
        merged.states += stats.total_states;
        merged.transitions += stats.total_transitions;

        const bool cone_lb_valid =
            options.canonicalization == engine::CanonicalizationMode::Equality && !options.extrapolation;
        MetricsAnalyzer analyzer(explorer.graph(), cone.net, explorer.initial_vertices(), &cone.trace, cone_exact,
                                 cone_lb_valid);
        analyzer.set_completion_observation(explorer.observation_active());
        analyzer.set_exact_wcrt(options.completion_observation);
        analyzer.set_lp_query_budget(options.lp_query_budget);
        analyzer.set_graph_truncated(stats.truncated);
        analyzer.set_certified_deadlock_vertex(stats.certified_deadlock_vertex);
        analyzer.set_overflowed_places(stats.overflowed_places);
        analyzer.set_suspension_clocks_projected(options.project_suspension_clocks);
        analyzer.set_check_max_suspension(options.check_max_suspension);
        analyzer.set_suspension_threshold(options.max_suspension_threshold);
        analyzer.set_suspension_focus_task(options.max_suspension_task.empty() ? options.suspension_observer_task
                                                                               : options.max_suspension_task);
        analyzer.set_ablate_target_task(options.ablate_target_task);
        if (options.time_horizon.has_value())
        {
            HorizonInfo hi;
            hi.enabled = true;
            hi.bound = *options.time_horizon;
            hi.truncated = stats.horizon_truncated;
            hi.pruned_states = stats.horizon_pruned_states;
            analyzer.set_horizon_info(hi);
        }
        MetricsReport cone_report = analyzer.analyze();

        merged.bounded = merged.bounded && cone_report.bounded;
        for (const std::string &place_name : cone_report.overflow_places)
        {
            if (seen_overflow_places.insert(place_name).second)
            {
                merged.overflow_places.push_back(place_name);
            }
        }
        if (!cone_report.deadlock_states.empty() && seen_deadlock_cones.insert(cone_task_key(cone.trace)).second)
        {
            for (const std::size_t local_v : cone_report.deadlock_states)
            {
                merged.deadlock_states.push_back(cone_state_offset + local_v);
            }
        }
        cone_state_offset += std::max(stats.total_states, cone_report.states);
        merged.has_steady_cycle = merged.has_steady_cycle || cone_report.has_steady_cycle;
        merged.recurrent_scc_size = std::max(merged.recurrent_scc_size, cone_report.recurrent_scc_size);
        merge_channel_metrics(merged.channels, cone_report.channels);
        if (cone_report.target_ablation.evaluated && task_trace.name == options.ablate_target_task)
        {
            merged.target_ablation = cone_report.target_ablation;
        }

        const auto it = std::find_if(cone_report.tasks.begin(), cone_report.tasks.end(),
                                     [&](const TaskMetrics &tm) { return tm.name == task_trace.name; });
        if (it == cone_report.tasks.end())
        {
            spdlog::warn("[CONE] Cone for task '{}' produced no task metrics", task_trace.name);
            return false;
        }
        task_metrics.push_back(*it);
    }

    merged.tasks = std::move(task_metrics);
    merged.time_unit = system.trace.time_unit;
    merged.recovery_cost = effective_report_recovery_cost(&system.trace, options);
    add_hyperperiod_and_cores(system.net, system.trace, merged);

    merged.deadlock_analysis_certified = !merged.truncated && !any_horizon_truncated;
    bool unschedulable = !merged.deadlock_states.empty();
    bool unknown = !merged.deadlock_analysis_certified;
    for (const auto &ch : merged.channels)
    {
        if (ch.overflow)
        {
            if (ch.overflow_certified)
            {
                unschedulable = true;
            }
            else
            {
                unknown = true;
            }
        }
    }
    for (const auto &tm : merged.tasks)
    {
        if (tm.local_deadlock || tm.non_completion_certified || (tm.has_deadline && tm.deadline_missed) ||
            (tm.observed && tm.has_max_response_jitter && tm.jitter_verdict == DeadlineVerdict::Misses) ||
            (tm.observed && (tm.has_max_suspension_bound || tm.suspension.has_threshold) && tm.suspension.evaluated &&
             tm.suspension.verdict == SuspensionVerdict::Violated))
        {
            unschedulable = true;
            continue;
        }
        if ((tm.has_deadline && tm.verdict == DeadlineVerdict::Unknown) ||
            (tm.observed && tm.has_max_response_jitter && tm.jitter_verdict == DeadlineVerdict::Unknown) ||
            (tm.observed && (tm.has_max_suspension_bound || tm.suspension.has_threshold) && tm.suspension.evaluated &&
             tm.suspension.verdict == SuspensionVerdict::Undecided))
        {
            unknown = true;
        }
    }
    merged.schedulability = unschedulable ? Schedulability::Unschedulable
                                          : (unknown ? Schedulability::Unknown : Schedulability::Schedulable);
    merged.schedulable = merged.schedulability == Schedulability::Schedulable;
    merged.wcrt_exact = true;
    for (const auto &tm : merged.tasks)
    {
        if (tm.observed && !tm.wcrt_exact)
        {
            merged.wcrt_exact = false;
            break;
        }
    }

    if (options.time_horizon.has_value())
    {
        merged.horizon.enabled = true;
        merged.horizon.bound = *options.time_horizon;
        merged.horizon.truncated = any_horizon_truncated;
        merged.horizon.pruned_states = total_horizon_pruned;
    }

    out.report = std::move(merged);
    out.exact = out.report->exact;
    out.max_states_truncated = any_max_states_truncated;
    out.horizon_truncated = any_horizon_truncated;
    out.budget_reason = std::move(budget_reason);
    out.exploration_ms = elapsed_ms(start);
    return true;
}

bool run_screen_mode(const lower::LoweredSystem &system, const AnalysisOptions &options, AnalysisWorkflowResult &out)
{
    if (system.trace.tasks.empty() || !system.trace.chains.empty())
    {
        return false;
    }

    const auto start = Clock::now();
    engine::ExplorationConfig stage1_cfg;
    stage1_cfg.canonicalization = options.canonicalization;
    stage1_cfg.project_suspension_clocks = options.project_suspension_clocks;
    stage1_cfg.reduction = engine::ReductionMode::UpperBound;
    stage1_cfg.extrapolation = options.extrapolation;
    stage1_cfg.time_horizon = options.time_horizon;
    stage1_cfg.max_states = options.max_states;
    stage1_cfg.budget = options.budget;

    engine::StateClassExplorer stage1(system.net, stage1_cfg,
                                      passes::ext::make_scheduler_rule(system.trace.policy, system.net, &system.trace),
                                      passes::build_job_probes(system.net, system.trace));
    stage1.build(options.max_states);
    const auto &stage1_stats = stage1.statistics();
    const bool stage1_horizon_trunc = options.time_horizon.has_value() && stage1_stats.horizon_truncated;
    const bool stage1_max_states_trunc =
        stage1_stats.truncated && !stage1_stats.budget_exhausted && !stage1_stats.stopped_on_miss;
    std::size_t total_horizon_pruned = stage1_stats.horizon_pruned_states;

    MetricsAnalyzer stage1_analyzer(stage1.graph(), system.net, stage1.initial_vertices(), &system.trace,
                                    /*exact=*/false, /*wcrt_lb_valid=*/false);
    stage1_analyzer.set_completion_observation(false);
    stage1_analyzer.set_exact_wcrt(false);
    stage1_analyzer.set_graph_truncated(stage1_stats.truncated);
    stage1_analyzer.set_certified_deadlock_vertex(stage1_stats.certified_deadlock_vertex);
    stage1_analyzer.set_overflowed_places(stage1_stats.overflowed_places);
    stage1_analyzer.set_suspension_clocks_projected(options.project_suspension_clocks);
    if (options.time_horizon.has_value())
    {
        HorizonInfo hi;
        hi.enabled = true;
        hi.bound = *options.time_horizon;
        hi.truncated = stage1_stats.horizon_truncated;
        hi.pruned_states = stage1_stats.horizon_pruned_states;
        stage1_analyzer.set_horizon_info(hi);
    }
    MetricsReport merged = stage1_analyzer.analyze();

    // Stage 1 runs over-approximate UpperBound zone merging: any deadlock or
    // place/channel overflow observed in Stage 1 is UNCERTIFIED and may be
    // spurious. Record covering tasks for exact Stage-2 cone refinement, then
    // clear Stage-1 deadlocks/overflows so final verdicts come strictly from
    // exact Stage-2 cones.
    const bool stage1_had_deadlock = !merged.deadlock_states.empty();

    std::unordered_map<std::string, std::vector<std::string>> place_name_to_tasks;
    const auto bind_place_to_task = [&](PlaceId pid, const std::string &task_name) {
        if (pid.is_valid() && pid.index() < system.net.num_places())
        {
            place_name_to_tasks[system.net.place(pid).name].push_back(task_name);
        }
    };
    for (const auto &tt : system.trace.tasks)
    {
        for (const PlaceId p : tt.all_places)
        {
            bind_place_to_task(p, tt.name);
        }
        for (const PlaceId p : tt.release_places)
        {
            bind_place_to_task(p, tt.name);
        }
        if (tt.period_place.has_value())
        {
            bind_place_to_task(*tt.period_place, tt.name);
        }
        for (const std::string &lock : tt.locks)
        {
            if (const auto lit = system.trace.lock_places.find(lock); lit != system.trace.lock_places.end())
            {
                bind_place_to_task(lit->second, tt.name);
            }
        }
    }
    for (const auto &ch : system.trace.channels)
    {
        bind_place_to_task(ch.buffer_place, ch.source);
        bind_place_to_task(ch.buffer_place, ch.target);
        bind_place_to_task(ch.tx_place, ch.source);
        bind_place_to_task(ch.tx_place, ch.target);
    }

    std::set<std::string> stage1_overflow_tasks;
    bool stage1_unowned_overflow = !merged.bounded && merged.overflow_places.empty();
    for (const auto &ch : merged.channels)
    {
        if (ch.overflow)
        {
            stage1_overflow_tasks.insert(ch.source);
            stage1_overflow_tasks.insert(ch.target);
        }
    }
    for (const std::string &place_name : merged.overflow_places)
    {
        const auto pit = place_name_to_tasks.find(place_name);
        if (pit != place_name_to_tasks.end() && !pit->second.empty())
        {
            stage1_overflow_tasks.insert(pit->second.begin(), pit->second.end());
        }
        else
        {
            stage1_unowned_overflow = true;
        }
    }

    merged.deadlock_states.clear();
    merged.overflow_places.clear();
    merged.bounded = true;

    std::size_t cone_tasks_refined = 0;
    bool all_observed_exact = true;
    bool stage2_truncated = false;
    bool stage2_max_states_truncated = false;
    bool stage2_horizon_truncated = false;
    std::string stage2_budget_reason;
    bool covering_refinement_clean = true;
    std::set<std::pair<std::string, std::string>> refined_channels;
    std::set<std::string> seen_overflow_places;
    std::set<std::vector<std::string>> seen_deadlock_cones;
    std::size_t cone_state_offset = 0;

    for (TaskMetrics &tm : merged.tasks)
    {
        const bool covers_stage1_structural =
            stage1_had_deadlock || stage1_unowned_overflow || stage1_overflow_tasks.contains(tm.name);
        const bool needs_exact_refinement =
            stage1_stats.truncated || stage1_horizon_trunc || covers_stage1_structural || tm.local_deadlock ||
            tm.non_completion_certified || tm.wcrt.infinite || !tm.observed ||
            (tm.has_deadline && tm.verdict != DeadlineVerdict::Meets) ||
            (tm.has_max_response_jitter && tm.jitter_verdict != DeadlineVerdict::Meets) ||
            (tm.has_max_suspension_bound &&
             (!tm.suspension.evaluated || tm.suspension.verdict != SuspensionVerdict::Safe)) ||
            options.check_max_suspension ||
            (!options.suspension_observer_task.empty() && tm.name == options.suspension_observer_task) ||
            (!options.ablate_target_task.empty() && tm.name == options.ablate_target_task);
        if (!needs_exact_refinement)
        {
            continue;
        }

        lower::LoweredSystem cone;
        try
        {
            cone = passes::project_task_cone(system, tm.name);
        }
        catch (const std::exception &error)
        {
            spdlog::warn("[SCREEN] Cannot project undecided task '{}': {}", tm.name, error.what());
            return false;
        }

        engine::ExplorationConfig cone_cfg;
        cone_cfg.canonicalization = options.canonicalization;
        cone_cfg.project_suspension_clocks = options.project_suspension_clocks;
        cone_cfg.extrapolation = options.extrapolation;
        cone_cfg.completion_observation = false;
        cone_cfg.stop_on_miss = options.stop_on_miss;
        cone_cfg.time_horizon = options.time_horizon;
        cone_cfg.max_states = options.max_states;
        cone_cfg.budget = options.budget;
        if (!options.suspension_observer_task.empty() && tm.name == options.suspension_observer_task)
        {
            cone_cfg.suspension_observer_transitions =
                collect_suspension_observer_transitions(cone.trace, options.suspension_observer_task);
        }

        engine::StateClassExplorer cone_explorer(
            cone.net, cone_cfg, passes::ext::make_scheduler_rule(cone.trace.policy, cone.net, &cone.trace),
            passes::build_job_probes(cone.net, cone.trace));
        cone_explorer.build(options.max_states);
        const auto &cone_stats = cone_explorer.statistics();
        const bool cone_horizon_trunc = options.time_horizon.has_value() && cone_stats.horizon_truncated;
        const bool cone_max_states_trunc =
            cone_stats.truncated && !cone_stats.budget_exhausted && !cone_stats.stopped_on_miss;
        stage2_truncated = stage2_truncated || cone_stats.truncated;
        stage2_max_states_truncated = stage2_max_states_truncated || cone_max_states_trunc;
        stage2_horizon_truncated = stage2_horizon_truncated || cone_horizon_trunc;
        if (cone_stats.budget_exhausted && stage2_budget_reason.empty())
        {
            stage2_budget_reason = cone_stats.budget_reason;
        }
        total_horizon_pruned += cone_stats.horizon_pruned_states;
        const bool cone_exact = options.canonicalization == engine::CanonicalizationMode::Equality &&
                                !options.extrapolation && !cone_stats.truncated && !cone_horizon_trunc;
        if (covers_stage1_structural && !cone_exact)
        {
            covering_refinement_clean = false;
        }

        merged.states += cone_stats.total_states;
        merged.transitions += cone_stats.total_transitions;

        const bool cone_lb_valid =
            options.canonicalization == engine::CanonicalizationMode::Equality && !options.extrapolation;
        MetricsAnalyzer cone_analyzer(cone_explorer.graph(), cone.net, cone_explorer.initial_vertices(), &cone.trace,
                                      cone_exact, cone_lb_valid);
        cone_analyzer.set_completion_observation(cone_explorer.observation_active());
        cone_analyzer.set_exact_wcrt(options.completion_observation);
        cone_analyzer.set_lp_query_budget(options.lp_query_budget);
        cone_analyzer.set_graph_truncated(cone_stats.truncated);
        cone_analyzer.set_certified_deadlock_vertex(cone_stats.certified_deadlock_vertex);
        cone_analyzer.set_overflowed_places(cone_stats.overflowed_places);
        cone_analyzer.set_suspension_clocks_projected(options.project_suspension_clocks);
        cone_analyzer.set_check_max_suspension(options.check_max_suspension);
        cone_analyzer.set_suspension_threshold(options.max_suspension_threshold);
        cone_analyzer.set_suspension_focus_task(options.max_suspension_task.empty() ? options.suspension_observer_task
                                                                                    : options.max_suspension_task);
        cone_analyzer.set_ablate_target_task(options.ablate_target_task);
        if (options.time_horizon.has_value())
        {
            HorizonInfo hi;
            hi.enabled = true;
            hi.bound = *options.time_horizon;
            hi.truncated = cone_stats.horizon_truncated;
            hi.pruned_states = cone_stats.horizon_pruned_states;
            cone_analyzer.set_horizon_info(hi);
        }
        MetricsReport cone_report = cone_analyzer.analyze();

        merged.bounded = merged.bounded && cone_report.bounded;
        for (const std::string &place_name : cone_report.overflow_places)
        {
            if (seen_overflow_places.insert(place_name).second)
            {
                merged.overflow_places.push_back(place_name);
            }
        }
        if (!cone_report.deadlock_states.empty() && seen_deadlock_cones.insert(cone_task_key(cone.trace)).second)
        {
            for (const std::size_t local_v : cone_report.deadlock_states)
            {
                merged.deadlock_states.push_back(cone_state_offset + local_v);
            }
        }
        cone_state_offset += std::max(cone_stats.total_states, cone_report.states);
        merged.has_steady_cycle = merged.has_steady_cycle || cone_report.has_steady_cycle;
        merged.recurrent_scc_size = std::max(merged.recurrent_scc_size, cone_report.recurrent_scc_size);
        for (const ChannelMetrics &ch : cone_report.channels)
        {
            const bool first_exact = refined_channels.insert({ch.source, ch.target}).second;
            merge_channel_metrics(merged.channels, std::vector<ChannelMetrics>{ch}, first_exact);
        }
        if (cone_report.target_ablation.evaluated && tm.name == options.ablate_target_task)
        {
            merged.target_ablation = cone_report.target_ablation;
        }

        const auto it = std::find_if(cone_report.tasks.begin(), cone_report.tasks.end(),
                                     [&](const TaskMetrics &m) { return m.name == tm.name; });
        if (it == cone_report.tasks.end())
        {
            spdlog::warn("[SCREEN] Cone for task '{}' produced no task metrics", tm.name);
            return false;
        }
        tm = *it;
        if (merged.hyperperiod > 0 && tm.period > 0)
        {
            tm.jobs_per_hyperperiod = static_cast<int>(merged.hyperperiod / tm.period);
        }
        if (tm.observed && !tm.wcrt_exact)
        {
            all_observed_exact = false;
        }
        ++cone_tasks_refined;
    }

    const bool all_tasks_refined = (cone_tasks_refined == merged.tasks.size());
    const bool effective_truncated =
        all_tasks_refined ? stage2_truncated : (stage1_stats.truncated || stage2_truncated);
    const bool effective_max_states_truncated =
        all_tasks_refined ? stage2_max_states_truncated : (stage1_max_states_trunc || stage2_max_states_truncated);
    const bool effective_horizon_truncated =
        all_tasks_refined ? stage2_horizon_truncated : (stage1_horizon_trunc || stage2_horizon_truncated);
    const std::string effective_budget_reason =
        all_tasks_refined ? stage2_budget_reason
                          : (!stage2_budget_reason.empty() ? stage2_budget_reason : stage1_stats.budget_reason);

    merged.time_unit = system.trace.time_unit;
    merged.recovery_cost = effective_report_recovery_cost(&system.trace, options);
    merged.truncated = effective_truncated;
    merged.deadlock_analysis_certified =
        !effective_truncated && !effective_horizon_truncated && covering_refinement_clean;
    bool unschedulable = !merged.deadlock_states.empty();
    bool unknown = !merged.deadlock_analysis_certified;
    for (const auto &ch : merged.channels)
    {
        if (ch.overflow)
        {
            if (ch.overflow_certified)
            {
                unschedulable = true;
            }
            else
            {
                unknown = true;
            }
        }
    }
    for (const auto &tm : merged.tasks)
    {
        if (tm.local_deadlock || tm.non_completion_certified || (tm.has_deadline && tm.deadline_missed) ||
            (tm.observed && tm.has_max_response_jitter && tm.jitter_verdict == DeadlineVerdict::Misses) ||
            (tm.observed && (tm.has_max_suspension_bound || tm.suspension.has_threshold) && tm.suspension.evaluated &&
             tm.suspension.verdict == SuspensionVerdict::Violated))
        {
            unschedulable = true;
            continue;
        }
        if ((tm.has_deadline && tm.verdict == DeadlineVerdict::Unknown) ||
            (tm.observed && tm.has_max_response_jitter && tm.jitter_verdict == DeadlineVerdict::Unknown) ||
            (tm.observed && (tm.has_max_suspension_bound || tm.suspension.has_threshold) && tm.suspension.evaluated &&
             tm.suspension.verdict == SuspensionVerdict::Undecided))
        {
            unknown = true;
        }
    }
    merged.schedulability = unschedulable ? Schedulability::Unschedulable
                                          : (unknown ? Schedulability::Unknown : Schedulability::Schedulable);
    merged.schedulable = merged.schedulability == Schedulability::Schedulable;
    merged.exact = !effective_truncated && !effective_horizon_truncated && all_tasks_refined &&
                   options.canonicalization == engine::CanonicalizationMode::Equality && !options.extrapolation;
    merged.wcrt_exact =
        all_observed_exact && all_tasks_refined && !effective_truncated && !effective_horizon_truncated;
    merged.wcrt_lb_valid = all_tasks_refined && options.canonicalization == engine::CanonicalizationMode::Equality &&
                           !options.extrapolation;
    if (options.time_horizon.has_value())
    {
        merged.horizon.enabled = true;
        merged.horizon.bound = *options.time_horizon;
        merged.horizon.truncated = effective_horizon_truncated;
        merged.horizon.pruned_states = total_horizon_pruned;
    }

    out.report = std::move(merged);
    out.exact = out.report->exact;
    out.max_states_truncated = effective_max_states_truncated;
    out.horizon_truncated = effective_horizon_truncated;
    out.budget_reason = effective_budget_reason;
    out.exploration_ms = elapsed_ms(start);
    return true;
}

Result<AnalysisWorkflowResult> run_lowered_workflow(lower::LoweredSystem system, const AnalysisOptions &options,
                                                    Diagnostics *diagnostics, long long lowering_ms)
{
    AnalysisWorkflowResult result;
    result.system = std::move(system);
    result.lowering_ms = lowering_ms;
    result.max_states = options.max_states;

    petri::Net &net = result.system.net;
    const lower::LoweringTrace &trace = result.system.trace;
    const bool has_trace =
        !trace.tasks.empty() || !trace.node_spans.empty() || !trace.cpu_places.empty() || !trace.lock_places.empty();
    const lower::LoweringTrace *trace_ptr = has_trace ? &trace : nullptr;

    if (options.recovery_cost > 0 && has_trace)
    {
        for (const auto &tt : trace.tasks)
        {
            for (const TransitionId tid : tt.exec_transitions)
            {
                if (!tid.is_valid() || tid.index() >= net.num_transitions())
                {
                    continue;
                }
                if (net.recovery_transition_of(tid.index()).has_value())
                {
                    continue;
                }
                const auto &tr = net.transition(tid);
                const int latest = tr.time_interval.effective_latest();
                if ((tr.suspendable || trace.has_interrupts()) && (latest == kInfTime || latest > 0))
                {
                    net.add_recovery_transition(tr.name + "_recover", tid.index(), options.recovery_cost, tr.priority,
                                                tr.core);
                }
            }
        }
    }

    try
    {
        const bool response_dominance = !options.response_dominance_task.empty();
        const std::string &response_task =
            response_dominance ? options.response_dominance_task : options.priority_wcrt_task;
        const bool focused_response = !response_task.empty();

        if (focused_response)
        {
            validate_focused_response_options(options, net.tie_mode());
        }

        if (options.certify_periodic && (!options.run_analysis || options.reduction != WorkflowReduction::None ||
                                         options.canonicalization != engine::CanonicalizationMode::Equality ||
                                         options.extrapolation || options.time_horizon.has_value() || focused_response))
        {
            throw UnsupportedClassError("--certify-periodic requires unreduced whole-model exploration",
                                        "option:certify-periodic");
        }

        if (!options.run_analysis)
        {
            return Result<AnalysisWorkflowResult>::success(std::move(result));
        }

        // Open time endpoints `(a, b)`, `[a, b)`, `(a, b]` are contracted to closed
        // integer bounds `[a + 1, b - 1]` in the closed DBM domain (`interval.h`),
        // which strictly under-approximates dense-time R>=0 semantics and would render
        // WCRT upper bounds and `DeadlineVerdict::Meets` unsound. Fail closed until
        // strict `<` bound bits are added to `engine::DBM`.
        if (net.has_open_intervals())
        {
            throw UnsupportedClassError(
                "open time intervals (left_open/right_open) are not supported for exact dense-time analysis "
                "under closed integer DBMs",
                "net:open_interval");
        }

        if (!options.suspension_observer_task.empty())
        {
            if (!has_trace)
            {
                throw UnsupportedClassError("--suspension-observer requires a lowered TDG trace",
                                            "option:suspension-observer");
            }
            (void)collect_suspension_observer_transitions(trace, options.suspension_observer_task);
        }

        if (options.reduction == WorkflowReduction::Screen && !options.build_scg_graph && has_trace)
        {
            if (run_screen_mode(result.system, options, result))
            {
                if (result.report.has_value())
                {
                    record_analysis_diagnostics(diagnostics, *result.report, result.max_states_truncated,
                                                result.horizon_truncated, options.max_states, result.budget_reason);
                }
                return Result<AnalysisWorkflowResult>::success(std::move(result));
            }
            spdlog::warn("[SCREEN] Two-stage screening unavailable; falling back to full-graph analysis");
        }

        if (options.reduction == WorkflowReduction::Cone && !options.build_scg_graph && has_trace)
        {
            if (run_cone_mode(result.system, options, result))
            {
                if (result.report.has_value())
                {
                    record_analysis_diagnostics(diagnostics, *result.report, result.max_states_truncated,
                                                result.horizon_truncated, options.max_states, result.budget_reason);
                }
                return Result<AnalysisWorkflowResult>::success(std::move(result));
            }
            spdlog::warn("[CONE] Cone analysis unavailable; falling back to full-graph analysis");
        }

        const bool upper_bound_merging = options.reduction == WorkflowReduction::UpperBound;
        const bool symmetry_requested = options.reduction == WorkflowReduction::Symmetry;

        std::unique_ptr<passes::TaskSymmetry> symmetry;
        engine::StateCanonicalizerFn canonicalizer;
        if (symmetry_requested && has_trace)
        {
            std::unordered_set<std::string> excluded_tasks;
            if (!options.suspension_observer_task.empty())
            {
                excluded_tasks.insert(options.suspension_observer_task);
            }
            if (!options.max_suspension_task.empty())
            {
                excluded_tasks.insert(options.max_suspension_task);
            }
            symmetry = std::make_unique<passes::TaskSymmetry>(net, trace, std::move(excluded_tasks));
            if (symmetry->has_nontrivial_group())
            {
                canonicalizer = symmetry->as_canonicalizer();
                result.symmetry_applied = true;
                result.symmetry_group_order = symmetry->group_order();
                spdlog::info("[SCG] Reduction: symmetry quotient (verified task permutations, group order {})",
                             result.symmetry_group_order);
            }
            else
            {
                spdlog::info("[SCG] Reduction: symmetry requested, but no verified task permutation applies; "
                             "graph is not reduced");
            }
        }

        const bool need_metrics =
            options.compute_metrics || diagnostics != nullptr || focused_response || options.certify_periodic;
        const bool observation_exact_graph = options.canonicalization == engine::CanonicalizationMode::Equality &&
                                             !options.extrapolation && !upper_bound_merging && !symmetry_requested &&
                                             net.tie_mode() != petri::TieMode::Arbitrary &&
                                             options.completion_observation;

        engine::ExplorationConfig cfg;
        cfg.canonicalization = options.canonicalization;
        cfg.reduction = upper_bound_merging ? engine::ReductionMode::UpperBound : engine::ReductionMode::None;
        cfg.extrapolation = options.extrapolation;
        cfg.project_suspension_clocks = options.project_suspension_clocks;
        if (!options.suspension_observer_task.empty())
        {
            cfg.suspension_observer_transitions =
                collect_suspension_observer_transitions(trace, options.suspension_observer_task);
        }
        cfg.time_horizon = options.time_horizon;
        cfg.completion_observation = need_metrics && observation_exact_graph && has_trace && response_dominance;
        cfg.saturate_observation = !focused_response;
        cfg.stop_on_miss = options.stop_on_miss;
        cfg.max_states = options.max_states;
        cfg.budget = options.budget;

        auto rule = has_trace ? passes::ext::make_scheduler_rule(trace.policy, net, &trace)
                              : std::make_unique<engine::DefaultPtpnRule>();
        auto probes = has_trace ? passes::build_job_probes(net, trace) : std::vector<engine::JobClockProbe>{};

        engine::StateClassExplorer explorer(net, cfg, std::move(rule), std::move(probes), std::move(canonicalizer));
        if (response_dominance)
        {
            explorer.set_response_dominance_by_name(response_task);
        }

        const auto scg_start = Clock::now();
        explorer.build(options.max_states);
        const auto scg_end = Clock::now();
        result.scg_build_ms = std::chrono::duration<double, std::milli>(scg_end - scg_start).count();
        result.exploration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(scg_end - scg_start).count();
        result.scg_built = true;

        const auto &stats = explorer.statistics();
        const bool horizon_truncated = options.time_horizon.has_value() && stats.horizon_truncated;
        const bool max_states_truncated = stats.truncated && !stats.budget_exhausted && !stats.stopped_on_miss;
        result.horizon_truncated = horizon_truncated;
        result.max_states_truncated = max_states_truncated;
        result.budget_reason = stats.budget_reason;
        result.exact = options.canonicalization == engine::CanonicalizationMode::Equality && !options.extrapolation &&
                       !upper_bound_merging && !stats.truncated && !horizon_truncated && !result.symmetry_applied;

        if (need_metrics)
        {
            const auto metrics_start = Clock::now();
            // Soundness on unlabeled symmetry-quotient edges:
            // Quotient edges u --t--> pi(v) do not yet record the canonicalizing
            // permutation `FiringEdge::sym_perm_id`. Evaluating unpermuted Path-LP
            // across quotient edges is unsound in BOTH directions: it can reject
            // valid quotient paths as LP-infeasible (invalidating upper bounds) and
            // synthesize cross-task lower bounds (producing false deadline misses).
            //
            // Until Wave 2 adds permutation-labeled quotient edges and lifts Path-LP
            // and window predicates along composed permutations Pi_k = pi_k o ... o pi_1,
            // disable Path-LP (`exact_wcrt = false`) and lower-bound certification
            // (`lb_valid = false`) whenever `result.symmetry_applied == true`, falling
            // back to permutation-invariant raw DBM dwell DP plus orbit pooling.
            const bool lb_valid = !upper_bound_merging && !options.extrapolation && !result.symmetry_applied &&
                                  options.canonicalization == engine::CanonicalizationMode::Equality;
            MetricsAnalyzer analyzer(explorer.graph(), net, explorer.initial_vertices(), trace_ptr, result.exact,
                                     lb_valid);
            analyzer.set_completion_observation(explorer.observation_active(),
                                                /*saturate=*/!focused_response);
            analyzer.set_exact_wcrt(options.completion_observation && !result.symmetry_applied);
            analyzer.set_graph_truncated(stats.truncated);
            analyzer.set_certified_deadlock_vertex(stats.certified_deadlock_vertex);
            analyzer.set_periodic_certification(options.certify_periodic);
            analyzer.set_lp_query_budget(options.lp_query_budget);
            analyzer.set_suspension_clocks_projected(options.project_suspension_clocks);
            analyzer.set_check_max_suspension(options.check_max_suspension);
            analyzer.set_suspension_threshold(options.max_suspension_threshold);
            analyzer.set_suspension_focus_task(options.max_suspension_task.empty() ? options.suspension_observer_task
                                                                                   : options.max_suspension_task);
            analyzer.set_ablate_target_task(options.ablate_target_task);
            analyzer.set_overflowed_places(stats.overflowed_places);
            if (options.time_horizon.has_value())
            {
                HorizonInfo hi;
                hi.enabled = true;
                hi.bound = *options.time_horizon;
                hi.truncated = stats.horizon_truncated;
                hi.pruned_states = stats.horizon_pruned_states;
                analyzer.set_horizon_info(hi);
            }
            if (symmetry)
            {
                analyzer.set_symmetry_task_groups(symmetry->task_groups());
            }

            MetricsReport report = analyzer.analyze();
            report.recovery_cost = effective_report_recovery_cost(trace_ptr, options);
            if (focused_response)
            {
                const auto target = std::find_if(report.tasks.begin(), report.tasks.end(),
                                                 [&](const TaskMetrics &t) { return t.name == response_task; });
                if (target == report.tasks.end())
                {
                    throw UnsupportedClassError("response target '" + response_task + "' not found in analysis results",
                                                "task:" + response_task);
                }
                TaskMetrics response = *target;
                report.tasks = {std::move(response)};
                report.response_task = response_task;
                report.response_kind = response_dominance ? "response-dominance" : "priority-wcrt";
                report.response_dominated = stats.response_dominated;
                report.exact = false;
                report.wcrt_exact = report.tasks.front().wcrt_exact;
                report.deadlock_analysis_certified = false;
                report.deadlock_states.clear();
                report.schedulability = Schedulability::Unknown;
                report.schedulable = false;
            }

            result.metrics_ms = elapsed_ms(metrics_start);
            report.lowering_ms = static_cast<double>(result.lowering_ms);
            report.exploration_ms = static_cast<double>(result.exploration_ms);
            report.metrics_ms = static_cast<double>(result.metrics_ms);
            report.scg_build_ms = result.scg_build_ms;
            result.report = std::move(report);
            record_analysis_diagnostics(diagnostics, *result.report, max_states_truncated, horizon_truncated,
                                        options.max_states, stats.budget_reason);
        }

        if (options.build_scg_graph)
        {
            result.graph = std::move(explorer.graph());
        }
        return Result<AnalysisWorkflowResult>::success(std::move(result));
    }
    catch (const UnsupportedClassError &error)
    {
        spdlog::error("[ANALYSIS] Unsupported model or option: {}", error.what());
        if (diagnostics != nullptr)
        {
            const std::string subject = error.subject().value_or("policy:" + to_string(trace.policy));
            diagnostics->add("E-UNS-001", error.what(), subject, std::nullopt,
                             "simplify the model or choose a supported policy/option");
        }
        return Result<AnalysisWorkflowResult>::failure(error.what());
    }
}

} // namespace

Result<AnalysisWorkflowResult> run_analysis_workflow(const tdg::Graph &graph, const AnalysisOptions &options,
                                                     Diagnostics *diagnostics)
{
    petri::TieMode effective_tie = options.tie_mode;
    if (!options.tie_mode_explicit && graph.platform.tie_mode.has_value())
    {
        effective_tie = (*graph.platform.tie_mode == tdg::TdgTieMode::Arbitrary) ? petri::TieMode::Arbitrary
                                                                                 : petri::TieMode::Fifo;
    }

    std::optional<tdg::Graph> projection;
    if (!options.priority_wcrt_task.empty() || !options.response_dominance_task.empty())
    {
        try
        {
            validate_focused_response_options(options, effective_tie);
            if (!options.priority_wcrt_task.empty())
            {
                projection = passes::project_priority_wcrt(graph, options.priority_wcrt_task);
            }
        }
        catch (const UnsupportedClassError &error)
        {
            spdlog::error("[WCRT] {}", error.what());
            if (diagnostics != nullptr)
            {
                diagnostics->add("E-UNS-001", error.what(), error.subject());
            }
            return Result<AnalysisWorkflowResult>::failure(error.what());
        }
    }

    const auto lower_start = Clock::now();
    lower::LowerOptions lower_opts;
    lower_opts.tie_mode = options.tie_mode;
    lower_opts.tie_mode_explicit = options.tie_mode_explicit;
    std::optional<tdg::Graph> overridden_graph;
    if (options.recovery_cost_explicit && options.recovery_cost == 0)
    {
        // Explicit `--recovery-cost 0` clears TDG/JSON preemption costs before
        // lowering so zero recovery transitions are generated and trace metadata
        // stays consistent across full, cone, and screen modes.
        overridden_graph = projection ? *projection : graph;
        overridden_graph->platform.preemption_cost = 0;
        for (tdg::CoreSpec &cs : overridden_graph->platform.cores)
        {
            cs.preemption_cost.reset();
        }
        for (tdg::Node &node : overridden_graph->nodes_mut())
        {
            if (tdg::TaskSpec *task = tdg::as_task(node))
            {
                task->preemption_cost.reset();
            }
        }
        lower_opts.recovery_cost_override = 0;
    }
    else if (options.recovery_cost_explicit || options.recovery_cost > 0)
    {
        lower_opts.recovery_cost_override = options.recovery_cost;
    }
    const tdg::Graph &lower_input = overridden_graph ? *overridden_graph : (projection ? *projection : graph);
    auto lowered = lower::try_lower_tdg(lower_input, lower_opts, diagnostics);
    if (!lowered)
    {
        return Result<AnalysisWorkflowResult>::failure(lowered.error());
    }
    return run_lowered_workflow(std::move(lowered).take(), options, diagnostics, elapsed_ms(lower_start));
}

Result<AnalysisWorkflowResult> run_net_workflow(const petri::Net &net, const lower::LoweringTrace *trace,
                                                const AnalysisOptions &options, Diagnostics *diagnostics)
{
    lower::LoweredSystem system;
    system.net = net;
    if (options.tie_mode_explicit)
    {
        system.net.set_tie_mode(options.tie_mode);
    }
    if (trace != nullptr)
    {
        system.trace = *trace;
    }

    if (!options.priority_wcrt_task.empty() || !options.response_dominance_task.empty())
    {
        try
        {
            if (!options.priority_wcrt_task.empty())
            {
                throw UnsupportedClassError("--priority-wcrt requires a TDG model for priority-prefix projection",
                                            "option:priority-wcrt");
            }
            if (trace == nullptr)
            {
                throw UnsupportedClassError("--response-dominance requires a lowered TDG trace",
                                            "option:response-dominance");
            }
            validate_focused_response_options(options, system.net.tie_mode());
        }
        catch (const UnsupportedClassError &error)
        {
            spdlog::error("[WCRT] {}", error.what());
            if (diagnostics != nullptr)
            {
                diagnostics->add("E-UNS-001", error.what(), error.subject());
            }
            return Result<AnalysisWorkflowResult>::failure(error.what());
        }
    }
    return run_lowered_workflow(std::move(system), options, diagnostics, 0);
}

void record_analysis_diagnostics(Diagnostics *diagnostics, const MetricsReport &report, bool max_states_truncated,
                                 bool horizon_truncated, std::size_t max_states, const std::string &budget_reason)
{
    if (diagnostics == nullptr)
    {
        return;
    }

    const bool deadlock = !report.deadlock_states.empty();
    if (deadlock)
    {
        diagnostics->add(
            "R-ANA-001",
            "reachable deadlock: " + std::to_string(report.deadlock_states.size()) + " illegitimate sink state(s)",
            "system:deadlock", std::nullopt, "fix the dependency/lock structure or choose a different policy");
    }

    bool any_local_deadlock = false;
    bool any_deadline_miss = false;
    bool any_jitter_violation = false;
    bool any_suspension_violation = false;
    for (const auto &task : report.tasks)
    {
        if (report.deadlock_analysis_certified && task.local_deadlock)
        {
            any_local_deadlock = true;
            const std::string finding = report.periodic_certification ? " has a concrete periodic noncompletion witness"
                                                                      : " is in a periodic local deadlock";
            diagnostics->add("R-ANA-003", "task '" + task.name + "'" + finding, "task:" + task.name, std::nullopt,
                             "change the task's period, priority, or core assignment so it can complete");
        }

        if (!task.observed)
        {
            if (!report.response_task.empty() || !report.deadlock_analysis_certified || report.truncated)
            {
                continue;
            }
            Diagnostic orphan;
            orphan.code = "R-ANA-004";
            orphan.message = "task '" + task.name +
                             "' is never released in the reachable state space (no `start` binding "
                             "and no incoming dependency edge), so it never executes";
            orphan.subject = "task:" + task.name;
            orphan.severity = "hint";
            orphan.fix = "add a `start` binding or an incoming dependency edge, or remove the task";
            diagnostics->add(std::move(orphan));
            continue;
        }

        if (task.observed && task.has_deadline && task.verdict == DeadlineVerdict::Misses)
        {
            any_deadline_miss = true;
            const std::string evidence = task.periodic_certificate
                                             ? "a concrete periodic noncompletion witness"
                                             : (task.wcrt_lb.infinite ? "the job provably never completes"
                                                                      : "a certified worst-case response of at least " +
                                                                            std::to_string(task.wcrt_lb.value));
            diagnostics->add("R-ANA-002",
                             "task '" + task.name + "' misses its deadline " + std::to_string(task.deadline) + ": " +
                                 evidence,
                             "task:" + task.name, std::nullopt,
                             "adjust priorities, cores, or periods so the task can meet its deadline");
        }
        else if (task.non_completion_certified)
        {
            any_deadline_miss = true;
            diagnostics->add("R-ANA-002",
                             "task '" + task.name + "' provably never completes (certified non-completion)",
                             "task:" + task.name, std::nullopt,
                             "adjust priorities, cores, or periods so the task can complete");
        }
        if (task.observed && task.has_max_response_jitter && task.jitter_verdict == DeadlineVerdict::Misses)
        {
            any_jitter_violation = true;
            const std::string jstr =
                task.jitter.infinite ? "unbounded" : std::to_string(task.jitter.value);
            diagnostics->add("R-ANA-005",
                             "task '" + task.name + "' exceeds max_response_jitter " +
                                 std::to_string(task.max_response_jitter) + " (jitter " + jstr + ")",
                             "task:" + task.name, std::nullopt,
                             "reduce interference/blocking variance or relax max_response_jitter");
        }
        if (task.observed && (task.has_max_suspension_bound || task.suspension.has_threshold) &&
            task.suspension.evaluated && task.suspension.verdict == SuspensionVerdict::Violated)
        {
            any_suspension_violation = true;
            diagnostics->add("R-ANA-006",
                             "task '" + task.name + "' exceeds max_suspension bound " +
                                 std::to_string(task.suspension.threshold),
                             "task:" + task.name, std::nullopt,
                             "raise task priority, shorten higher-priority bursts, or relax max_suspension");
        }
    }
    for (const auto &chain : report.chains)
    {
        if (chain.observed && chain.has_deadline && chain.verdict == DeadlineVerdict::Misses)
        {
            any_deadline_miss = true;
            const std::string evidence =
                chain.non_completion_certified
                    ? "the chain provably never completes"
                    : (chain.wcrt_lb.infinite
                           ? "the chain latency is provably unbounded"
                           : "a certified worst-case end-to-end latency of at least " +
                                 std::to_string(chain.wcrt_lb.value));
            diagnostics->add("R-ANA-002",
                             "chain '" + chain.id + "' misses its deadline " + std::to_string(chain.deadline) + ": " +
                                 evidence,
                             "chain:" + chain.id, std::nullopt,
                             "adjust priorities, cores, or periods so the chain can meet its deadline");
        }
        else if (chain.observed && chain.non_completion_certified)
        {
            any_deadline_miss = true;
            diagnostics->add("R-ANA-002",
                             "chain '" + chain.id + "' provably never completes (certified non-completion)",
                             "chain:" + chain.id, std::nullopt,
                             "adjust priorities, cores, or periods so the chain can complete");
        }
    }

    bool any_channel_overflow = false;
    for (const auto &ch : report.channels)
    {
        if (ch.overflow && ch.overflow_certified)
        {
            any_channel_overflow = true;
            diagnostics->add("R-ANA-007",
                             "channel '" + ch.source + " -> " + ch.target + "' overflowed its buffer_size (" +
                                 std::to_string(ch.buffer_size) + ")",
                             "channel:" + ch.source + "->" + ch.target, std::nullopt,
                             "increase buffer_size, slow the producer, or speed up the consumer");
        }
    }

    const bool counterexample = deadlock || any_local_deadlock || any_deadline_miss || any_jitter_violation ||
                                any_suspension_violation || any_channel_overflow;
    const bool truncated = max_states_truncated || horizon_truncated || !budget_reason.empty();
    if (truncated)
    {
        const std::string fix =
            counterexample ? "a counterexample was already found; raising the limit cannot change the verdict; "
                             "fix the model design"
                           : "no counterexample found; raising the limit may help";
        if (max_states_truncated)
        {
            diagnostics->add("E-PERF-001",
                             "state-class graph truncated at the max-states bound (" + std::to_string(max_states) + ")",
                             "system:max_states", std::nullopt, fix);
        }
        if (horizon_truncated)
        {
            diagnostics->add("E-PERF-002",
                             "state-class graph truncated by the time horizon; some expansions were "
                             "pruned",
                             "system:horizon", std::nullopt,
                             counterexample ? "a counterexample was already found; raising the limit cannot change "
                                              "the verdict; fix the model design"
                                            : "no counterexample found; raising the limit may help, or "
                                              "increase/disable --horizon");
        }
        if (budget_reason == "timeout")
        {
            diagnostics->add("E-PERF-003",
                             "state-class exploration stopped by the --timeout budget; the reported "
                             "values and verdicts are partial",
                             "system:timeout", std::nullopt, fix);
        }
        else if (budget_reason == "memory")
        {
            diagnostics->add("E-PERF-004",
                             "state-class exploration stopped by the --max-memory budget; the reported "
                             "values and verdicts are partial",
                             "system:max_memory", std::nullopt, fix);
        }
    }
}

} // namespace ptpn::verify
