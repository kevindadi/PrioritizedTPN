#include "app/analysis.h"

#include <algorithm>
#include <iostream>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "analysis/metrics/metrics.h"
#include "analysis/metrics/metrics_json.h"
#include "analysis/reachability/ptpn_analysis.h"
#include "analysis/reductions/cone_projection.h"
#include "app/lowering.h"
#include "app/logging.h"
#include "common/diagnostics.h"
#include "common/unsupported_class.h"
#include "export/export_dot.h"
#include "export/export_ptpn.h"
#include "export/scg_dot.h"
#include "model/petri.h"
#include "model/tdg.h"
#include "model/types.h"

namespace app {

namespace {

struct ConeAnalysisResult {
  state_class::MetricsReport report;
  long long duration_ms = 0;
  size_t tasks = 0;
};

long long lcm_ll(long long a, long long b) {
  if (a == 0 || b == 0) {
    return 0;
  }
  const long long divisor = std::gcd(a, b);
  return a / divisor * b;
}

state_class::CanonicalizationMode parse_canonicalization(const std::string& mode) {
  if (mode == "max-lower") {
    return state_class::CanonicalizationMode::MAX_LOWER_BOUND;
  }
  if (mode == "intersection") {
    return state_class::CanonicalizationMode::INTERSECTION;
  }
  return state_class::CanonicalizationMode::EQUALITY;
}

state_class::ReductionMode parse_reduction(const std::string& mode) {
  if (mode == "upper-bound") {
    return state_class::ReductionMode::UPPER_BOUND;
  }
  return state_class::ReductionMode::NONE;
}

// Per-task cone decomposition: for every task, project the net onto its cone,
// build the state-class graph of that sub-net and keep only the focus task's
// TaskMetrics. The merged report answers the same per-task questions as the
// full-graph analysis with a much smaller state space when tasks are loosely
// coupled.
//
// Whole-net deadlock discovery and graph-wide lock statistics cannot be
// reconstructed from independent cones. Cone mode leaves deadlock_states empty
// and derives schedulability from the per-task verdicts; use full-graph mode
// when whole-net deadlock detection is required.
bool analyze_task_cones(const petri::PTPN& ptpn, const PipelineOptions& opts,
                        state_class::CanonicalizationMode canonicalization,
                        ConeAnalysisResult& result) {
  if (ptpn.task_info().empty()) {
    return false;
  }

  const auto cone_start = detail::PipelineClock::now();
  state_class::MetricsReport merged;
  merged.exact = true;
  merged.bounded = true;
  merged.wcrt_lb_valid = true;
  merged.deadlock_analysis_certified = true;

  std::vector<std::string> task_names;
  task_names.reserve(ptpn.task_info().size());
  for (const auto& [name, info] : ptpn.task_info()) {
    (void)info;
    task_names.push_back(name);
  }
  std::sort(task_names.begin(), task_names.end());

  std::vector<state_class::TaskMetrics> task_metrics;
  task_metrics.reserve(task_names.size());

  for (const std::string& task_name : task_names) {
    petri::PTPN cone;
    try {
      cone = petri::project_cone(ptpn, task_name);
    } catch (const std::exception& error) {
      spdlog::warn("[CONE] Cannot project task '{}': {}", task_name, error.what());
      return false;
    }

    state_class::StateClassReachabilityGraph graph(cone);
    graph.set_canonicalization_mode(canonicalization);
    if (opts.extrapolation) {
      graph.set_extrapolation(true);
    }
    // Mirror the full-graph analysis: the exact completion observation is
    // available for the cone graph too (it shares the policy and tie mode).
    if (canonicalization == state_class::CanonicalizationMode::EQUALITY &&
        !opts.extrapolation && opts.tie_mode != "arbitrary" && !opts.no_exact_wcrt) {
      graph.set_completion_observation(true);
    }
    graph.build(opts.max_states);
    const auto& stats = graph.get_statistics();
    const bool cone_exact = canonicalization == state_class::CanonicalizationMode::EQUALITY &&
                            !opts.extrapolation && !stats.truncated;
    merged.exact = merged.exact && cone_exact;
    merged.truncated = merged.truncated || stats.truncated;
    merged.states += stats.total_states;
    merged.transitions += stats.total_transitions;

    state_class::MetricsAnalyzer analyzer(graph.get_graph(), cone, graph.get_initial_vertices(),
                                          cone_exact,
                                          /*wcrt_lb_valid=*/true);
    analyzer.set_completion_observation(graph.observation_active());
    analyzer.set_graph_truncated(stats.truncated);
    state_class::MetricsReport cone_report = analyzer.analyze();
    merged.bounded = merged.bounded && cone_report.bounded;
    merged.overflow_places.insert(merged.overflow_places.end(), cone_report.overflow_places.begin(),
                                  cone_report.overflow_places.end());
    merged.has_steady_cycle = merged.has_steady_cycle || cone_report.has_steady_cycle;
    merged.recurrent_scc_size = std::max(merged.recurrent_scc_size, cone_report.recurrent_scc_size);

    const auto metric_it = std::find_if(
        cone_report.tasks.begin(), cone_report.tasks.end(),
        [&](const state_class::TaskMetrics& metrics) { return metrics.name == task_name; });
    if (metric_it == cone_report.tasks.end()) {
      spdlog::warn("[CONE] Cone for task '{}' produced no task metrics", task_name);
      return false;
    }
    task_metrics.push_back(*metric_it);

    spdlog::debug("[CONE] {}: places={}, transitions={}, states={}, truncated={}", task_name,
                  cone.num_places(), cone.num_transitions(), stats.total_states,
                  stats.truncated ? "true" : "false");
  }

  merged.tasks = std::move(task_metrics);

  long long hyperperiod = 0;
  for (const auto& [name, info] : ptpn.task_info()) {
    (void)name;
    if (info.period > 0) {
      hyperperiod = hyperperiod == 0 ? info.period : lcm_ll(hyperperiod, info.period);
    }
  }
  merged.hyperperiod = hyperperiod;
  for (auto& metrics : merged.tasks) {
    metrics.jobs_per_hyperperiod = (metrics.period > 0 && hyperperiod > 0)
                                       ? static_cast<int>(hyperperiod / metrics.period)
                                       : 0;
  }

  std::set<int> cores;
  for (const auto& [name, info] : ptpn.task_info()) {
    (void)name;
    if (info.core >= 0) {
      cores.insert(info.core);
    }
  }
  for (int core : cores) {
    state_class::CoreMetrics metrics;
    metrics.core = core;
    for (const auto& [name, info] : ptpn.task_info()) {
      (void)name;
      if (info.core != core || info.period <= 0) {
        continue;
      }
      metrics.util_min += static_cast<double>(info.bcet) / info.period;
      metrics.util_max += static_cast<double>(info.wcet) / info.period;
    }
    merged.cores.push_back(metrics);
  }

  // Whole-net deadlock discovery is intentionally not approximated from the
  // cones; schedulability keeps the per-task part.
  merged.deadlock_states.clear();
  bool cone_unschedulable = false;
  bool cone_unknown = merged.truncated;
  for (const auto& metrics : merged.tasks) {
    if (metrics.local_deadlock || (metrics.has_deadline && metrics.deadline_missed)) {
      cone_unschedulable = true;
      continue;
    }
    if (metrics.has_deadline && metrics.verdict == state_class::DeadlineVerdict::Unknown) {
      cone_unknown = true;
    }
  }
  merged.schedulability = cone_unschedulable
                              ? state_class::Schedulability::Unschedulable
                              : (cone_unknown ? state_class::Schedulability::Unknown
                                              : state_class::Schedulability::Schedulable);
  merged.schedulable = merged.schedulability == state_class::Schedulability::Schedulable;
  merged.wcrt_exact = true;
  for (const auto& metrics : merged.tasks) {
    if (metrics.observed && !metrics.wcrt_exact) {
      merged.wcrt_exact = false;
      break;
    }
  }

  result.report = std::move(merged);
  result.duration_ms = detail::elapsed_ms(cone_start);
  result.tasks = task_names.size();
  return true;
}

// Two-stage screening:
//   Stage 1 runs fast whole-net UPPER_BOUND zone merging to certify safe tasks
//   (wcrt <= deadline) and discover whole-net deadlocks.
//   Stage 2 runs exact per-task cone projection (EQUALITY + completion
//   observation) only for tasks whose Stage 1 verdict was not `Meets`.
bool analyze_two_stage_screen(const petri::PTPN& ptpn, const PipelineOptions& opts,
                              state_class::CanonicalizationMode canonicalization,
                              ConeAnalysisResult& result) {
  if (ptpn.task_info().empty()) {
    return false;
  }

  const auto screen_start = detail::PipelineClock::now();

  state_class::StateClassReachabilityGraph stage1_graph(ptpn);
  stage1_graph.set_canonicalization_mode(canonicalization);
  stage1_graph.set_suspension_clock_projection(!opts.keep_suspension_clocks);
  stage1_graph.set_reduction_mode(state_class::ReductionMode::UPPER_BOUND);
  if (opts.extrapolation) {
    stage1_graph.set_extrapolation(true);
  }
  {
    state_class::StateClassReachabilityGraph::ResourceBudget budget;
    budget.timeout_seconds = opts.timeout_seconds;
    budget.max_memory_mb = opts.max_memory_mb;
    stage1_graph.set_resource_budget(std::move(budget));
  }
  stage1_graph.build(opts.max_states);
  const auto& stage1_stats = stage1_graph.get_statistics();

  state_class::MetricsAnalyzer stage1_analyzer(stage1_graph.get_graph(), ptpn,
                                               stage1_graph.get_initial_vertices(),
                                               /*exact=*/false,
                                               /*wcrt_lb_valid=*/false);
  stage1_analyzer.set_completion_observation(false);
  stage1_analyzer.set_graph_truncated(stage1_stats.truncated);
  state_class::MetricsReport merged = stage1_analyzer.analyze();

  size_t cone_tasks_refined = 0;
  bool all_observed_exact = !stage1_stats.truncated && !opts.extrapolation;

  for (state_class::TaskMetrics& tm : merged.tasks) {
    const bool needs_exact_refinement =
        stage1_stats.truncated || (tm.has_deadline && tm.verdict != state_class::DeadlineVerdict::Meets);
    if (!needs_exact_refinement) {
      continue;
    }

    petri::PTPN cone;
    try {
      cone = petri::project_cone(ptpn, tm.name);
    } catch (const std::exception& error) {
      spdlog::warn("[SCREEN] Cannot project undecided task '{}': {}", tm.name, error.what());
      return false;
    }

    state_class::StateClassReachabilityGraph cone_graph(cone);
    cone_graph.set_canonicalization_mode(canonicalization);
    cone_graph.set_suspension_clock_projection(!opts.keep_suspension_clocks);
    if (opts.extrapolation) {
      cone_graph.set_extrapolation(true);
    }
    if (canonicalization == state_class::CanonicalizationMode::EQUALITY &&
        !opts.extrapolation && opts.tie_mode != "arbitrary" && !opts.no_exact_wcrt) {
      cone_graph.set_completion_observation(true);
    }
    cone_graph.build(opts.max_states);
    const auto& cone_stats = cone_graph.get_statistics();
    const bool cone_exact = canonicalization == state_class::CanonicalizationMode::EQUALITY &&
                            !opts.extrapolation && !cone_stats.truncated;

    merged.truncated = merged.truncated || cone_stats.truncated;
    merged.states += cone_stats.total_states;
    merged.transitions += cone_stats.total_transitions;

    state_class::MetricsAnalyzer cone_analyzer(cone_graph.get_graph(), cone,
                                               cone_graph.get_initial_vertices(), cone_exact,
                                               /*wcrt_lb_valid=*/true);
    cone_analyzer.set_completion_observation(cone_graph.observation_active());
    cone_analyzer.set_graph_truncated(cone_stats.truncated);
    state_class::MetricsReport cone_report = cone_analyzer.analyze();
    merged.bounded = merged.bounded && cone_report.bounded;
    merged.overflow_places.insert(merged.overflow_places.end(), cone_report.overflow_places.begin(),
                                  cone_report.overflow_places.end());
    merged.has_steady_cycle = merged.has_steady_cycle || cone_report.has_steady_cycle;
    merged.recurrent_scc_size = std::max(merged.recurrent_scc_size, cone_report.recurrent_scc_size);

    const auto metric_it = std::find_if(
        cone_report.tasks.begin(), cone_report.tasks.end(),
        [&](const state_class::TaskMetrics& metrics) { return metrics.name == tm.name; });
    if (metric_it == cone_report.tasks.end()) {
      spdlog::warn("[SCREEN] Cone for task '{}' produced no task metrics", tm.name);
      return false;
    }
    tm = *metric_it;
    if (merged.hyperperiod > 0 && tm.period > 0) {
      tm.jobs_per_hyperperiod = static_cast<int>(merged.hyperperiod / tm.period);
    }
    if (!tm.wcrt_exact) {
      all_observed_exact = false;
    }
    ++cone_tasks_refined;
  }

  merged.deadlock_analysis_certified = !stage1_stats.truncated;
  bool unschedulable = !merged.deadlock_states.empty();
  bool unknown = merged.truncated;
  for (const auto& metrics : merged.tasks) {
    if (metrics.local_deadlock || (metrics.has_deadline && metrics.deadline_missed)) {
      unschedulable = true;
      continue;
    }
    if (metrics.has_deadline && metrics.verdict == state_class::DeadlineVerdict::Unknown) {
      unknown = true;
    }
  }
  merged.schedulability = unschedulable
                              ? state_class::Schedulability::Unschedulable
                              : (unknown ? state_class::Schedulability::Unknown
                                         : state_class::Schedulability::Schedulable);
  merged.schedulable = merged.schedulability == state_class::Schedulability::Schedulable;
  merged.exact = !merged.truncated && cone_tasks_refined == merged.tasks.size() &&
                 canonicalization == state_class::CanonicalizationMode::EQUALITY &&
                 !opts.extrapolation;
  merged.wcrt_exact = all_observed_exact && cone_tasks_refined > 0;
  merged.wcrt_lb_valid = cone_tasks_refined == merged.tasks.size();

  spdlog::info(
      "[SCREEN] Stage 1 states={}, refined_tasks={}/{}, schedulability={}",
      stage1_stats.total_states, cone_tasks_refined, merged.tasks.size(),
      state_class::schedulability_to_string(merged.schedulability));

  result.report = std::move(merged);
  result.duration_ms = detail::elapsed_ms(screen_start);
  result.tasks = result.report.tasks.size();
  return true;
}

int emit_reduced_report_and_finish(const ConeAnalysisResult& res, const char* label,
                                   const std::string& input_label, const PipelineOptions& opts,
                                   std::chrono::high_resolution_clock::time_point pipeline_start,
                                   size_t initial_memory, ptpn::Diagnostics* diagnostics) {
  const state_class::MetricsReport& report = res.report;
  record_analysis_diagnostics(diagnostics, report, report.truncated,
                              /*horizon_truncated=*/false, opts.max_states);
  detail::log_step_timing(
      label, res.duration_ms,
      "tasks=" + std::to_string(res.tasks) + ", states=" +
          std::to_string(report.states) + ", edges=" + std::to_string(report.transitions));
  if (!opts.exports.metrics_json.empty()) {
    if (!state_class::save_metrics_json(report, opts.exports.metrics_json)) {
      spdlog::warn("[OUTPUT] Failed to export metrics");
      if (diagnostics != nullptr) {
        diagnostics->add("E-INT-002",
                         "failed to write metrics JSON: " + opts.exports.metrics_json,
                         "output:" + opts.exports.metrics_json, std::nullopt,
                         "check that the output path is writable");
      }
      return 1;
    }
    spdlog::info("[OUTPUT] Metrics exported to: {}", opts.exports.metrics_json);
    spdlog::info("[METRICS] schedulable={}, bounded={}, deadlocks={}",
                 report.schedulable ? "true" : "false", report.bounded ? "true" : "false",
                 report.deadlock_states.size());
  }
  const auto end_time = detail::PipelineClock::now();
  const auto total_duration =
      std::chrono::duration_cast<std::chrono::milliseconds>(end_time - pipeline_start);
  const size_t total_memory = ptpn::get_memory_usage_mb() - initial_memory;
  detail::log_step_timing(input_label + " pipeline (total)", total_duration.count(),
                          std::to_string(total_memory) + " MB");
  return 0;
}

}  // namespace

bool should_run_analysis(const PipelineOptions& opts) {
  if (!opts.exports.scg_dot.empty() || !opts.exports.metrics_json.empty() || opts.certify_periodic) {
    return true;
  }
  return !opts.skip_analysis;
}

int run_ptpn_postprocess(const petri::PTPN& ptpn, const std::string& input_label,
                         const PipelineOptions& opts,
                         std::chrono::high_resolution_clock::time_point pipeline_start,
                         size_t initial_memory, ptpn::Diagnostics* diagnostics) try {
  if (opts.certify_periodic && (opts.skip_analysis || opts.reduction_mode != "none" ||
                               opts.canonicalization_mode != "equality" || opts.extrapolation ||
                               opts.time_horizon.has_value() || !opts.priority_wcrt_task.empty() ||
                               !opts.response_dominance_task.empty())) {
    throw ::ptpn::UnsupportedClassError("--certify-periodic requires unreduced whole-model exploration",
                                       "option:certify-periodic");
  }
  if (opts.debug_mode) {
    std::cout << ptpn.to_string();
  }

  const auto export_model = petri::exporting::build_export_model(ptpn);

  if (!opts.exports.ptpn_dot.empty()) {
    if (petri::exporting::save_to_dot(export_model, opts.exports.ptpn_dot)) {
      spdlog::info("[OUTPUT] PTPN DOT exported to: {}", opts.exports.ptpn_dot);
    } else {
      spdlog::warn("[OUTPUT] Failed to export PTPN DOT");
      if (diagnostics != nullptr) {
        diagnostics->add("E-INT-002", "failed to write PTPN DOT export: " + opts.exports.ptpn_dot,
                         "output:" + opts.exports.ptpn_dot, std::nullopt,
                         "check that the output path is writable");
      }
      return 1;
    }
  }

  if (opts.reduction_mode == "screen" && should_run_analysis(opts)) {
    if (!opts.exports.scg_dot.empty()) {
      spdlog::warn(
          "[SCREEN] --export-scg requires a single state-class graph; falling back "
          "to full-graph analysis");
    } else {
      if (opts.time_horizon.has_value()) {
        spdlog::warn("[SCREEN] --horizon is ignored in screen mode");
      }
      const auto canonicalization = parse_canonicalization(opts.canonicalization_mode);
      ConeAnalysisResult screen_result;
      if (analyze_two_stage_screen(ptpn, opts, canonicalization, screen_result)) {
        return emit_reduced_report_and_finish(screen_result, "Screen analysis", input_label, opts,
                                              pipeline_start, initial_memory, diagnostics);
      }
      spdlog::warn("[SCREEN] Two-stage screening unavailable; falling back to full-graph analysis");
    }
  }

  if (opts.reduction_mode == "cone" && should_run_analysis(opts)) {
    if (!opts.exports.scg_dot.empty()) {
      spdlog::warn(
          "[CONE] --export-scg requires a single state-class graph; falling back "
          "to full-graph analysis");
    } else {
      if (opts.time_horizon.has_value()) {
        spdlog::warn("[CONE] --horizon is ignored in cone mode");
      }
      const auto canonicalization = parse_canonicalization(opts.canonicalization_mode);
      ConeAnalysisResult cone_result;
      if (analyze_task_cones(ptpn, opts, canonicalization, cone_result)) {
        return emit_reduced_report_and_finish(cone_result, "Cone analysis", input_label, opts,
                                              pipeline_start, initial_memory, diagnostics);
      }
      spdlog::warn("[CONE] Cone analysis unavailable; falling back to full-graph analysis");
    }
  }

  if (should_run_analysis(opts)) {
    const auto canonicalization = parse_canonicalization(opts.canonicalization_mode);
    const auto reduction = parse_reduction(opts.reduction_mode);
    const bool upper_bound_merging = reduction == state_class::ReductionMode::UPPER_BOUND;
    state_class::StateClassReachabilityGraph reachability_graph(ptpn);
    reachability_graph.set_canonicalization_mode(canonicalization);
    reachability_graph.set_suspension_clock_projection(!opts.keep_suspension_clocks);
    reachability_graph.set_reduction_mode(reduction);
    spdlog::info("[SCG] Canonicalization mode: {}", opts.canonicalization_mode);
    if (upper_bound_merging) {
      spdlog::info(
          "[SCG] Reduction: upper-bound zone merging (sound over-approximation; "
          "WCRT is an upper bound, wcrt_lb unavailable)");
      if (canonicalization != state_class::CanonicalizationMode::EQUALITY) {
        spdlog::warn("[SCG] Reduction 'upper-bound' takes precedence over canonicalization '{}'",
                     opts.canonicalization_mode);
      }
    } else if (canonicalization != state_class::CanonicalizationMode::EQUALITY) {
      spdlog::warn(
          "[SCG] Canonicalization '{}' uses the zone-inclusion implementation; "
          "max-lower and intersection are currently aliases",
          opts.canonicalization_mode);
    }
    if (opts.tie_mode == "arbitrary") {
      spdlog::info(
          "[SCG] Priority semantics: tie mode=arbitrary (enumerate all "
          "equal-priority choices, including preemption by a peer)");
    } else {
      spdlog::info(
          "[SCG] Priority semantics: tie mode=fifo (a running transition is not "
          "preempted by an equal-priority peer)");
    }
    spdlog::info("[SCG] Suspension clock projection: {}",
                 opts.keep_suspension_clocks ? "off (keeping w_t)" : "on (dropping w_t)");
    if (opts.reduction_mode == "symmetry") {
      reachability_graph.set_symmetry_reduction(true);
      if (reachability_graph.symmetry_applied()) {
        spdlog::info(
            "[SCG] Reduction: symmetry quotient (verified task permutations, "
            "group order {})",
            reachability_graph.symmetry_group_order());
      } else {
        spdlog::info(
            "[SCG] Reduction: symmetry requested, but no verified task "
            "permutation applies; graph is not reduced");
      }
    } else if (!upper_bound_merging) {
      spdlog::info("[SCG] Reduction: none");
    }
    if (opts.extrapolation) {
      reachability_graph.set_extrapolation(true);
      spdlog::info("[SCG] k-extrapolation enabled (k={})",
                   reachability_graph.extrapolation_bound());
    }
    if (opts.time_horizon.has_value()) {
      reachability_graph.set_time_horizon(opts.time_horizon.value());
      spdlog::info(
          "[SCG] WCRT time horizon enabled (H={}): classes whose accumulated "
          "lower-bound dwell exceeds H are recorded but not expanded",
          opts.time_horizon.value());
      if (canonicalization != state_class::CanonicalizationMode::EQUALITY) {
        spdlog::warn(
            "[SCG] Time horizon is combined with canonicalization '{}'; WCRT "
            "values are not certified even when the horizon itself is large "
            "enough (use --canonicalization equality)",
            opts.canonicalization_mode);
      }
    }
    // Exact completion observation: metrics read the WCRT from the release
    // clocks at job completion instead of the per-edge dwell DP. It needs an
    // exact graph, so any relaxation (extrapolation, zone merging, non-equality
    // canonicalization), the symmetry quotient, or the worst-case tie-break
    // mode (whose tie enumeration multiplies the observation-clock states)
    // disables it and the values stay bounds.
    const bool response_dominance = !opts.response_dominance_task.empty();
    const std::string& response_task = response_dominance ? opts.response_dominance_task
                                                          : opts.priority_wcrt_task;
    const bool focused_response = !response_task.empty();
    const bool need_metrics = !opts.exports.metrics_json.empty() || diagnostics != nullptr ||
                              focused_response || opts.certify_periodic;
    const bool observation_exact_graph =
        canonicalization == state_class::CanonicalizationMode::EQUALITY &&
        !opts.extrapolation && !upper_bound_merging && opts.reduction_mode != "symmetry" &&
        opts.tie_mode != "arbitrary" && !opts.no_exact_wcrt;
    if (need_metrics && observation_exact_graph) {
      reachability_graph.set_completion_observation(true, /*saturate=*/!focused_response);
    } else if (need_metrics && opts.tie_mode == "arbitrary") {
      spdlog::info(
          "[SCG] Completion observation disabled: --tie arbitrary keeps the "
          "dwell-DP bounds so the worst-case tie enumeration stays tractable");
    } else if (need_metrics && opts.no_exact_wcrt) {
      spdlog::info(
          "[SCG] Completion observation disabled: --no-exact-wcrt keeps the "
          "dwell-DP bounds (WCRT values are bounds, verdicts conservative)");
    }
    if (response_dominance) {
      reachability_graph.set_response_dominance(response_task);
    }
    if (opts.stop_on_miss) {
      reachability_graph.set_stop_on_miss(true);
    }
    const auto scg_start = detail::PipelineClock::now();
    // Resource budget: both limits are optional and produce partial results
    // (E-PERF-003/004) instead of an unbounded run.
    {
      state_class::StateClassReachabilityGraph::ResourceBudget budget;
      budget.timeout_seconds = opts.timeout_seconds;
      budget.max_memory_mb = opts.max_memory_mb;
      reachability_graph.set_resource_budget(std::move(budget));
    }
    const size_t state_count = reachability_graph.build(opts.max_states);
    const auto& reachability_stats = reachability_graph.get_statistics();
    detail::log_step_timing(
        "SCG build", detail::elapsed_ms(scg_start),
        "states=" + std::to_string(reachability_stats.total_states) +
            ", edges=" + std::to_string(reachability_stats.total_transitions) +
            ", dedup_hits=" + std::to_string(reachability_stats.dedup_hits) +
            ", zone_merges=" + std::to_string(reachability_stats.zone_merges) +
            ", merged_states=" + std::to_string(reachability_stats.merged_states) +
            (reachability_stats.horizon_truncated
                 ? ", horizon_pruned=" + std::to_string(reachability_stats.horizon_pruned_states)
                 : "") +
            (reachability_stats.truncated ? ", truncated" : ""));
    if (reachability_stats.horizon_truncated) {
      spdlog::warn(
          "[SCG] Time horizon pruned expansion of {} state classes; WCRT values "
          "are approximate unless H is a valid upper bound on the response time "
          "of interest, and deadlock/SCC results are NOT certified",
          reachability_stats.horizon_pruned_states);
    } else if (opts.time_horizon.has_value()) {
      spdlog::info("[SCG] No class exceeded the time horizon; graph is exhaustive");
    }
    if (reachability_stats.stopped_on_miss) {
      spdlog::info(
          "[SCG] Exploration stopped early by --stop-on-miss after proving a "
          "counterexample ({} states explored)",
          state_count);
    } else if (reachability_stats.truncated) {
      spdlog::warn(
          "[SCG] Reachability graph truncated at {} states; use --max-states "
          "to raise the bound",
          opts.max_states);
    } else {
      spdlog::info("[SCG] Reachability graph built with {} states", state_count);
    }
    if (reachability_stats.budget_exhausted) {
      spdlog::warn("[SCG] Exploration stopped by the {} budget; results are partial",
                   reachability_stats.budget_reason);
    }

    if (!opts.exports.scg_dot.empty()) {
      const auto scg_export_start = detail::PipelineClock::now();
      const scg_export::ScgFormatter formatter(ptpn, reachability_graph.get_graph());
      if (formatter.save_to_dot(opts.exports.scg_dot)) {
        detail::log_step_timing("SCG DOT export", detail::elapsed_ms(scg_export_start));
        spdlog::info("[OUTPUT] State class graph exported to: {}", opts.exports.scg_dot);
      } else {
        spdlog::warn("[OUTPUT] Failed to export state class graph");
        if (diagnostics != nullptr) {
          diagnostics->add("E-INT-002",
                           "failed to write state-class DOT export: " + opts.exports.scg_dot,
                           "output:" + opts.exports.scg_dot, std::nullopt,
                           "check that the output path is writable");
        }
        return 1;
      }
    }

    // Metrics feed both the optional JSON export and the diagnostics analysis
    // facts. They are computed when either consumer needs them.
    if (need_metrics) {
      // Metrics are exact only for the complete, un-abstracted graph. Zone
      // extrapolation preserves reachable markings but relaxes timing bounds,
      // upper-bound zone merging over-approximates the zone space, truncation
      // omits part of the state space, and a horizon cut makes WCRT sound only
      // under the caller's H >= WCRT assumption. Symmetry quotients keep all
      // reachable classes, but graph edges carry representative task labels;
      // timing values are pooled within verified groups and therefore reported
      // as bounds rather than certified exact.
      const bool horizon_truncated =
          opts.time_horizon.has_value() && reachability_stats.horizon_truncated;
      const bool symmetry_used = reachability_graph.symmetry_applied();
      const bool exact = canonicalization == state_class::CanonicalizationMode::EQUALITY &&
                         !opts.extrapolation && !upper_bound_merging &&
                         !reachability_stats.truncated && !horizon_truncated && !symmetry_used;
      const bool export_metrics = !opts.exports.metrics_json.empty();
      if (export_metrics && !exact) {
        spdlog::warn(
            "[METRICS] Metrics are approximate (canonicalization='{}', "
            "extrapolation={}, reduction='{}', truncated={}, "
            "horizon_truncated={}, symmetry={}); timing values are bounds, not "
            "exact values",
            opts.canonicalization_mode, opts.extrapolation, opts.reduction_mode,
            reachability_stats.truncated ? "true" : "false", horizon_truncated ? "true" : "false",
            symmetry_used ? "true" : "false");
      }
      if (export_metrics && upper_bound_merging) {
        spdlog::warn(
            "[METRICS] wcrt_lb is not certified on the merged graph and is "
            "reported as unavailable (null)");
      }
      const auto metrics_start = detail::PipelineClock::now();
      state_class::MetricsAnalyzer analyzer(reachability_graph.get_graph(), ptpn,
                                            reachability_graph.get_initial_vertices(), exact,
                                            /*wcrt_lb_valid=*/!upper_bound_merging);
      analyzer.set_completion_observation(reachability_graph.observation_active(),
                                          /*saturate=*/!focused_response);
      analyzer.set_graph_truncated(reachability_stats.truncated);
      analyzer.set_certified_deadlock_vertex(reachability_stats.certified_deadlock_vertex);
      analyzer.set_periodic_certification(opts.certify_periodic);
      state_class::HorizonInfo horizon_info;
      if (opts.time_horizon.has_value()) {
        horizon_info.enabled = true;
        horizon_info.bound = opts.time_horizon.value();
        horizon_info.truncated = reachability_stats.horizon_truncated;
        horizon_info.pruned_states = reachability_stats.horizon_pruned_states;
      }
      analyzer.set_horizon_info(horizon_info);
      analyzer.set_symmetry_task_groups(reachability_graph.symmetry_task_groups());
      state_class::MetricsReport report = analyzer.analyze();
      if (opts.certify_periodic) {
        if (report.tasks.empty()) {
          spdlog::info("[NONCOMPLETION] unknown: no task-chain metadata");
        }
        for (const auto& task : report.tasks) {
          spdlog::info("[NONCOMPLETION] {}: {}", task.name,
                       task.periodic_certificate ? "certified" : "unknown");
        }
      }
      if (focused_response) {
        const auto target = std::find_if(report.tasks.begin(), report.tasks.end(),
            [&](const auto& task) { return task.name == response_task; });
        if (target == report.tasks.end()) {
          throw std::logic_error("response target missing from analysis results");
        }
        auto response = *target;
        report.tasks = {std::move(response)};
        report.response_task = response_task;
        report.response_kind = response_dominance ? "response-dominance" : "priority-wcrt";
        report.response_dominated = reachability_stats.response_dominated;
        report.exact = false;
        report.wcrt_exact = report.tasks.front().wcrt_exact;
        report.deadlock_analysis_certified = false;
        report.deadlock_states.clear();
        report.schedulability = state_class::Schedulability::Unknown;
        if (diagnostics == nullptr && !export_metrics) {
          const auto& timing = report.tasks.front();
          spdlog::info("[WCRT] task={}, wcrt={}, exact={}, deadline_verdict={}", timing.name,
                       timing.observed ? timing.wcrt.to_string() : "unavailable", timing.wcrt_exact,
                       state_class::deadline_verdict_to_string(timing.verdict));
        }
      }
      record_analysis_diagnostics(
          diagnostics, report,
          /*max_states_truncated=*/reachability_stats.truncated &&
              !reachability_stats.budget_exhausted && !reachability_stats.stopped_on_miss,
          horizon_truncated, opts.max_states, reachability_stats.budget_reason);
      if (export_metrics) {
        if (state_class::save_metrics_json(report, opts.exports.metrics_json)) {
          detail::log_step_timing("Metrics analysis", detail::elapsed_ms(metrics_start));
          spdlog::info("[OUTPUT] Metrics exported to: {}", opts.exports.metrics_json);
          if (report.deadlock_analysis_certified) {
            spdlog::info("[METRICS] schedulable={}, bounded={}, deadlocks={}",
                         report.schedulable ? "true" : "false", report.bounded ? "true" : "false",
                         report.deadlock_states.size());
          } else if (!focused_response) {
            spdlog::warn(
                "[METRICS] deadlock/schedulability/SCC results are not certified "
                "(time horizon truncated the state space); schedulability=unknown");
          }
        } else {
          spdlog::warn("[OUTPUT] Failed to export metrics");
          if (diagnostics != nullptr) {
            diagnostics->add("E-INT-002",
                             "failed to write metrics JSON: " + opts.exports.metrics_json,
                             "output:" + opts.exports.metrics_json, std::nullopt,
                             "check that the output path is writable");
          }
          return 1;
        }
      }
    }
  } else {
    spdlog::info("[SCG] Reachability analysis skipped");
  }

  const auto end_time = detail::PipelineClock::now();
  const auto total_duration =
      std::chrono::duration_cast<std::chrono::milliseconds>(end_time - pipeline_start);
  const size_t total_memory = ptpn::get_memory_usage_mb() - initial_memory;
  detail::log_step_timing(input_label + " pipeline (total)", total_duration.count(),
                          std::to_string(total_memory) + " MB");
  return 0;
} catch (const ::ptpn::UnsupportedClassError& error) {
  // The analysis layer rejects models/options that pass lowering but are
  // outside a rule's supported class (for example an EDF/FIFO/LLF overlapping
  // release, or a job-clock extrapolation/symmetry combination). This is a
  // model/option limit, not an internal failure.
  spdlog::error("[ANALYSIS] Unsupported model or option: {}", error.what());
  if (diagnostics != nullptr) {
    const std::string subject =
        error.subject().value_or("policy:" + schedule_policy_to_string(ptpn.schedule_policy()));
    diagnostics->add("E-UNS-001", error.what(), subject, std::nullopt,
                     "simplify the model or choose a supported policy/option");
  }
  return 1;
}

// Shared post-load TDG pipeline: PTPN lowering, state-class analysis, metrics
// and the total timing line.
int run_tdg_analysis(const tdg::TDG& tdg, const PipelineOptions& opts,
                     const std::string& input_label,
                     std::chrono::high_resolution_clock::time_point pipeline_start,
                     size_t initial_memory, ptpn::Diagnostics* diagnostics) {
  std::optional<tdg::TDG> projection;
  if (!opts.priority_wcrt_task.empty() || !opts.response_dominance_task.empty()) {
    try {
      const std::string option = opts.response_dominance_task.empty() ? "priority-wcrt"
                                                                     : "response-dominance";
      if (opts.skip_analysis || opts.reduction_mode != "none" || opts.extrapolation ||
          opts.time_horizon.has_value() || opts.no_exact_wcrt || opts.tie_mode != "fifo" ||
          opts.canonicalization_mode != "equality") {
        throw ptpn::UnsupportedClassError(
            "--" + option + " requires exact equality exploration with FIFO ties",
            "option:" + option);
      }
      if (!opts.priority_wcrt_task.empty()) {
        projection = project_priority_wcrt(tdg, opts.priority_wcrt_task);
        spdlog::info("[WCRT] Target '{}': retained {} of {} tasks", opts.priority_wcrt_task,
                     projection->nodes_type.size(), tdg.nodes_type.size());
      }
    } catch (const ptpn::UnsupportedClassError& error) {
      spdlog::error("[WCRT] {}", error.what());
      if (diagnostics != nullptr) {
        diagnostics->add("E-UNS-001", error.what(), error.subject());
      }
      return 1;
    }
  }
  const bool needs_ptpn = should_run_analysis(opts) || !opts.exports.ptpn_dot.empty() ||
                          !opts.exports.scg_dot.empty() || !opts.exports.metrics_json.empty();

  if (!needs_ptpn) {
    if (!has_any_export(opts.exports)) {
      spdlog::warn("[MAIN] No exports requested and analysis disabled; nothing to do");
      return 0;
    }
    const auto end_time = detail::PipelineClock::now();
    detail::log_step_timing(input_label + " pipeline (total)", detail::elapsed_ms(pipeline_start),
                            std::to_string(ptpn::get_memory_usage_mb() - initial_memory) + " MB");
    return 0;
  }

  petri::PTPN ptpn;
  const auto lowering_start = detail::PipelineClock::now();
  if (build_ptpn_from_tdg(projection ? *projection : tdg, ptpn, diagnostics) != 0) {
    return 1;
  }
  ptpn.set_tie_mode(parse_tie_mode(opts.tie_mode));
  detail::log_step_timing("TDG2PN lowering", detail::elapsed_ms(lowering_start));

  return run_ptpn_postprocess(ptpn, input_label, opts, pipeline_start, initial_memory, diagnostics);
}


void record_analysis_diagnostics(ptpn::Diagnostics* diagnostics,
                                 const state_class::MetricsReport& report,
                                 bool max_states_truncated, bool horizon_truncated,
                                 size_t max_states, const std::string& budget_reason) {
  if (diagnostics == nullptr) {
    return;
  }

  const bool deadlock = report.deadlock_analysis_certified && !report.deadlock_states.empty();
  if (deadlock) {
    diagnostics->add("R-ANA-001",
                     "reachable deadlock: " + std::to_string(report.deadlock_states.size()) +
                         " illegitimate sink state(s)",
                     "system:deadlock", std::nullopt,
                     "fix the dependency/lock structure or choose a different policy");
  }

  std::vector<std::string> local_deadlocks;
  nlohmann::json deadline_misses = nlohmann::json::array();
  nlohmann::json task_results = nlohmann::json::array();
  for (const auto& task : report.tasks) {
    if (report.deadlock_analysis_certified && task.local_deadlock) {
      local_deadlocks.push_back(task.name);
      const std::string finding = report.periodic_certification
                                      ? " has a concrete periodic noncompletion witness"
                                      : " is in a periodic local deadlock";
      diagnostics->add("R-ANA-003", "task '" + task.name + "'" + finding,
                       "task:" + task.name, std::nullopt,
                       "change the task's period, priority, or core assignment so it can complete");
    }

    // Compact per-task result so consumers do not have to parse the metrics
    // JSON for the verdict and the WCRT.
    if (!task.observed) {
      if (!report.response_task.empty()) {
        task_results.push_back({{"task", task.name}, {"observed", false}, {"wcrt", nullptr},
                                {"wcrt_exact", false}});
        continue;
      }
      // A task that never executes in any reachable state is usually a missing
      // `start` binding or dependency edge. The hint is only meaningful when
      // the graph is complete: a truncated prefix can simply not have reached
      // the release yet.
      if (!report.deadlock_analysis_certified || report.truncated) {
        continue;
      }
      ptpn::Diagnostic orphan;
      orphan.code = "R-ANA-004";
      orphan.message = "task '" + task.name +
                       "' is never released in the reachable state space (no `start` binding "
                       "and no incoming dependency edge), so it never executes";
      orphan.subject = "task:" + task.name;
      orphan.severity = "hint";
      orphan.fix =
          "add a `start` binding or an incoming dependency edge, or remove the task";
      diagnostics->add(std::move(orphan));
      continue;
    }
    if (task.observed) {
      nlohmann::json entry;
      entry["task"] = task.name;
      entry["wcrt"] = task.wcrt.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.wcrt.value);
      if (report.wcrt_lb_valid && !task.wcrt_lb.infinite) {
        entry["wcrt_lb"] = task.wcrt_lb.value;
      }
      entry["wcrt_exact"] = task.wcrt_exact;
      if (task.wcrt_capped) {
        entry["wcrt_capped"] = true;
      }
      if (task.has_deadline) {
        entry["deadline"] = task.deadline;
        entry["verdict"] = state_class::deadline_verdict_to_string(task.verdict);
        entry["slack"] = task.slack.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.slack.value);
      }
      if (report.response_task.empty() && !task.worst_case_path.empty()) {
        entry["witness"] = task.worst_case_path;
      }
      task_results.push_back(std::move(entry));
    }

    // A proven miss: the certified lower bound exceeds the deadline, the
    // observed response reached the deadline cap, or the job provably never
    // completes.
    if (task.observed && task.has_deadline &&
        task.verdict == state_class::DeadlineVerdict::Misses) {
      nlohmann::json miss;
      miss["task"] = task.name;
      miss["deadline"] = task.deadline;
      if (!task.wcrt_lb.infinite) {
        miss["wcrt_lb"] = task.wcrt_lb.value;
      }
      if (task.wcrt_capped) {
        miss["wcrt_capped"] = true;
      }
      if (report.response_task.empty() && !task.worst_case_path.empty()) {
        miss["witness"] = task.worst_case_path;
      }
      deadline_misses.push_back(std::move(miss));

      const std::string evidence = task.periodic_certificate
          ? "a concrete periodic noncompletion witness"
          : (task.wcrt_lb.infinite ? "the job provably never completes"
                                  : "a certified worst-case response of at least " +
                                        std::to_string(task.wcrt_lb.value));
      diagnostics->add("R-ANA-002",
                       "task '" + task.name + "' misses its deadline " +
                           std::to_string(task.deadline) + ": " + evidence,
                       "task:" + task.name, std::nullopt,
                       "adjust priorities, cores, or periods so the task can meet its deadline");
    }
  }

  const bool counterexample = deadlock || !local_deadlocks.empty() || !deadline_misses.empty();
  const bool truncated =
      max_states_truncated || horizon_truncated || !budget_reason.empty();
  if (truncated) {
    const std::string fix =
        counterexample
            ? "a counterexample was already found; raising the limit cannot change the verdict; "
              "fix the model design"
            : "no counterexample found; raising the limit may help";
    if (max_states_truncated) {
      diagnostics->add("E-PERF-001",
                       "state-class graph truncated at the max-states bound (" +
                           std::to_string(max_states) + ")",
                       "system:max_states", std::nullopt, fix);
    }
    if (horizon_truncated) {
      diagnostics->add("E-PERF-002",
                       "state-class graph truncated by the time horizon; some expansions were "
                       "pruned",
                       "system:horizon", std::nullopt,
                       counterexample
                           ? "a counterexample was already found; raising the limit cannot change "
                             "the verdict; fix the model design"
                           : "no counterexample found; raising the limit may help, or "
                             "increase/disable --horizon");
    }
    if (budget_reason == "timeout") {
      diagnostics->add("E-PERF-003",
                       "state-class exploration stopped by the --timeout budget; the reported "
                       "values and verdicts are partial",
                       "system:timeout", std::nullopt, fix);
    } else if (budget_reason == "memory") {
      diagnostics->add("E-PERF-004",
                       "state-class exploration stopped by the --max-memory budget; the reported "
                       "values and verdicts are partial",
                       "system:max_memory", std::nullopt, fix);
    }
  }

  std::string counterexample_kind;
  if (deadlock) {
    counterexample_kind = "deadlock";
  } else if (!local_deadlocks.empty()) {
    counterexample_kind = "local-deadlock";
  } else if (!deadline_misses.empty()) {
    counterexample_kind = "deadline";
  }

  nlohmann::json analysis = nlohmann::json::object();
  if (report.periodic_certification) {
    analysis["periodic_noncompletion"] =
        nlohmann::json::parse(state_class::periodic_noncompletion_json(report));
  }
  if (!report.response_task.empty()) {
    analysis["scope"] = {{"kind", report.response_kind}, {"task", report.response_task}};
    if (report.response_kind == "response-dominance") {
      analysis["response_dominated"] = report.response_dominated;
    }
  }
  analysis["exact"] = report.exact;
  analysis["wcrt_exact"] = report.wcrt_exact;
  analysis["truncated"] = truncated;
  analysis["max_states"] = max_states;
  analysis["horizon_truncated"] = horizon_truncated;
  analysis["states"] = report.states;
  analysis["transitions"] = report.transitions;
  analysis["deadlock"] = report.response_task.empty() ? nlohmann::json(deadlock)
                                                       : nlohmann::json(nullptr);
  analysis["deadlock_states"] = report.response_task.empty()
                                    ? nlohmann::json(report.deadlock_states.size())
                                    : nlohmann::json(nullptr);
  const bool schedulability_known =
      report.deadlock_analysis_certified &&
      (!report.periodic_certification ||
       report.schedulability != state_class::Schedulability::Unknown);
  analysis["schedulable"] = schedulability_known ? nlohmann::json(report.schedulable)
                                                : nlohmann::json(nullptr);
  analysis["schedulability"] = state_class::schedulability_to_string(report.schedulability);
  analysis["local_deadlocks"] = report.response_task.empty() ? nlohmann::json(local_deadlocks)
                                                              : nlohmann::json(nullptr);
  analysis["deadline_misses"] = std::move(deadline_misses);
  analysis["tasks"] = std::move(task_results);
  analysis["counterexample"] =
      counterexample_kind.empty() ? nlohmann::json(nullptr) : nlohmann::json(counterexample_kind);
  diagnostics->set_result(nlohmann::json{{"analysis", std::move(analysis)}});
}

}  // namespace app
