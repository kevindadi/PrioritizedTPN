// ============================================================================
// Module: io/static_analysis_json.cpp
// Role:   Implementation of deterministic ordered-JSON serialization for all
//         PrioritizedTPN analysis reports, telemetry, metrics, allocation,
//         and diagnostics envelopes.
// Invariants:
//   - `classify_counterexample()` is the single source of truth shared by
//     `build_static_analysis_report_json()` and
//     `build_analysis_diagnostics_result_json()`, ensuring every
//     `Unschedulable` report has a non-null counterexample kind (`deadlock`,
//     `local-deadlock`, `deadline`, `starvation`, `jitter`, `suspension`, or
//     `channel-overflow`).
//   - `is_report_truncated()` / `is_workflow_truncated()` unify truncation
//     across max-states, horizon pruning, resource budgets, and stop-on-miss
//     so none of the four builders can contradict each other.
//   - `deadline_missed` is `null` whenever a declared deadline has verdict
//     `Unknown` (not only under periodic certification).
//   - Suspension violations check `task.suspension.has_threshold` so both
//     model-declared `max_suspension` and CLI `--max-suspension-threshold`
//     are reported uniformly.
// ============================================================================

#include "io/static_analysis_json.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "common/platform.h"
#include "model/tdg/policy.h"
#include "model/tdg/validate.h"

namespace ptpn::io
{

namespace
{

double normalize_double(double v) noexcept
{
    if (!std::isfinite(v))
    {
        return 0.0;
    }
    return v == 0.0 ? 0.0 : v;
}

OrderedJson finite_double_or_null(double v)
{
    if (!std::isfinite(v))
    {
        return nullptr;
    }
    return v == 0.0 ? 0.0 : v;
}

const char *strategy_name(verify::AllocationStrategy strategy) noexcept
{
    return strategy == verify::AllocationStrategy::Exhaustive ? "exhaustive" : "heuristic";
}

const char *objective_name(verify::AllocationObjective objective) noexcept
{
    switch (objective)
    {
    case verify::AllocationObjective::MaxUtilization:
        return "max-utilization";
    case verify::AllocationObjective::MaxLoad:
        return "max-load";
    case verify::AllocationObjective::MaxWcrt:
    default:
        return "max-wcrt";
    }
}

OrderedJson assignment_to_json(const std::vector<std::pair<std::string, int>> &assignment)
{
    OrderedJson array = OrderedJson::array();
    for (const auto &[task, core] : assignment)
    {
        array.push_back(OrderedJson{{"task", task}, {"core", core}});
    }
    return array;
}

OrderedJson candidate_to_json(const verify::CandidateSummary &candidate)
{
    OrderedJson j = OrderedJson::object();
    j["assignment"] = assignment_to_json(candidate.assignment);
    j["feasible"] = candidate.feasible;
    j["analysis_exact"] = candidate.analysis_exact;
    j["utilization_complete"] = candidate.utilization_complete;
    j["max_wcrt_infinite"] = candidate.max_wcrt_infinite;
    j["max_wcrt"] = candidate.max_wcrt_infinite ? OrderedJson(nullptr) : OrderedJson(candidate.max_wcrt);
    j["max_utilization"] = normalize_double(candidate.max_utilization);
    j["max_core_load"] = candidate.max_core_load;
    j["states"] = candidate.states;
    j["deadlock_states"] = candidate.deadlock_states;
    j["deadline_misses"] = candidate.deadline_misses;
    return j;
}

OrderedJson build_witness_trace_array(const std::vector<verify::WitnessStep> &trace)
{
    OrderedJson arr = OrderedJson::array();
    for (const verify::WitnessStep &step : trace)
    {
        arr.push_back(to_ordered_json(step));
    }
    return arr;
}

bool is_report_truncated(const verify::MetricsReport &report) noexcept
{
    return report.truncated || report.horizon.truncated;
}

bool is_workflow_truncated(const verify::AnalysisWorkflowResult &result) noexcept
{
    const bool report_trunc = result.report.has_value() && is_report_truncated(*result.report);
    return report_trunc || result.max_states_truncated || result.horizon_truncated || !result.budget_reason.empty();
}

OrderedJson deadline_missed_or_null(bool has_deadline, verify::DeadlineVerdict verdict, bool deadline_missed)
{
    if (has_deadline && verdict == verify::DeadlineVerdict::Unknown)
    {
        return nullptr;
    }
    return deadline_missed;
}

/// Classifies the highest-priority certified counterexample present in `report`.
/// Shared by both `build_static_analysis_report_json()` and
/// `build_analysis_diagnostics_result_json()` so `Unschedulable` never pairs
/// with a null counterexample and focused mode still reports focused violations.
std::string classify_counterexample(const verify::MetricsReport &report)
{
    // Report deadlock whenever any certified deadlock state is recorded, even
    // when `--stop-on-miss` halted exploration early (`deadlock_analysis_certified == false`).
    if (!report.deadlock_states.empty())
    {
        return "deadlock";
    }
    for (const auto &t : report.tasks)
    {
        if (t.local_deadlock)
        {
            return "local-deadlock";
        }
    }
    for (const auto &t : report.tasks)
    {
        if (t.has_deadline && t.verdict == verify::DeadlineVerdict::Misses)
        {
            return "deadline";
        }
    }
    for (const auto &c : report.chains)
    {
        if (c.observed && c.has_deadline && c.verdict == verify::DeadlineVerdict::Misses)
        {
            return "deadline";
        }
    }
    for (const auto &t : report.tasks)
    {
        if (t.non_completion_certified)
        {
            return "starvation";
        }
    }
    for (const auto &c : report.chains)
    {
        if (c.non_completion_certified)
        {
            return "starvation";
        }
    }
    for (const auto &t : report.tasks)
    {
        if (t.observed && t.has_max_response_jitter && t.jitter_verdict == verify::DeadlineVerdict::Misses)
        {
            return "jitter";
        }
    }
    for (const auto &t : report.tasks)
    {
        if (t.observed && t.suspension.evaluated && t.suspension.has_threshold &&
            t.suspension.verdict == verify::SuspensionVerdict::Violated)
        {
            return "suspension";
        }
    }
    for (const auto &ch : report.channels)
    {
        if (ch.overflow && ch.overflow_certified)
        {
            return "channel-overflow";
        }
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// Primitive & domain value serializers
// ---------------------------------------------------------------------------

OrderedJson to_ordered_json(const verify::TimeValue &value)
{
    return value.infinite ? OrderedJson(nullptr) : OrderedJson(value.value);
}

OrderedJson to_ordered_json(const verify::WitnessStep &step)
{
    return OrderedJson{
        {"transition", step.transition},
        {"duration", finite_double_or_null(step.duration)},
    };
}

OrderedJson to_ordered_json(const verify::NonCompletionStep &step)
{
    return OrderedJson{
        {"transition_id", step.transition_id},
        {"transition", step.transition},
        {"delay", finite_double_or_null(step.delay)},
    };
}

OrderedJson to_ordered_json(const verify::NonCompletionCertificate &cert)
{
    OrderedJson prefix = OrderedJson::array();
    for (const auto &s : cert.prefix)
    {
        prefix.push_back(to_ordered_json(s));
    }
    OrderedJson cycle = OrderedJson::array();
    for (const auto &s : cert.cycle)
    {
        cycle.push_back(to_ordered_json(s));
    }
    return OrderedJson{
        {"initial_state", cert.initial_state},
        {"cycle_duration", finite_double_or_null(cert.cycle_duration)},
        {"prefix", std::move(prefix)},
        {"cycle", std::move(cycle)},
    };
}

OrderedJson to_ordered_json(const verify::TaskMetrics::PeriodicStep &step)
{
    return OrderedJson{
        {"transition_id", step.transition_id},
        {"transition", step.transition},
        {"delay", step.delay},
        {"active_after", step.active_after},
    };
}

OrderedJson to_ordered_json(const verify::TaskMetrics::PeriodicCertificate &cert)
{
    OrderedJson prefix = OrderedJson::array();
    for (const auto &s : cert.prefix)
    {
        prefix.push_back(to_ordered_json(s));
    }
    OrderedJson cycle = OrderedJson::array();
    for (const auto &s : cert.cycle)
    {
        cycle.push_back(to_ordered_json(s));
    }
    return OrderedJson{
        {"cycle_duration", cert.cycle_duration},
        {"initial_active", cert.initial_active},
        {"prefix", std::move(prefix)},
        {"cycle", std::move(cycle)},
    };
}

OrderedJson to_ordered_json(const verify::SuspensionEpisodeWitness &witness)
{
    return OrderedJson{
        {"ongoing", witness.ongoing},
        {"permanent", witness.permanent},
        {"unbounded", witness.unbounded},
        {"duration", witness.unbounded ? OrderedJson("inf") : finite_double_or_null(witness.duration)},
        {"prior_service", finite_double_or_null(witness.prior_service)},
        {"attainment", witness.attainment},
        {"segment_transition", witness.segment_transition},
        {"steps", build_witness_trace_array(witness.steps)},
    };
}

OrderedJson to_ordered_json(const verify::SuspensionMetrics &susp, bool include_witness)
{
    OrderedJson j = OrderedJson::object();
    j["evaluated"] = susp.evaluated;
    j["has_threshold"] = susp.has_threshold;
    j["threshold"] = susp.has_threshold ? finite_double_or_null(susp.threshold) : OrderedJson(nullptr);
    j["max_continuous_ub"] = susp.max_continuous_ub_infinite
                                 ? OrderedJson("inf")
                                 : (susp.has_max_continuous_ub ? finite_double_or_null(susp.max_continuous_ub)
                                                               : OrderedJson(nullptr));
    j["max_continuous_lb"] =
        susp.has_max_continuous_lb ? finite_double_or_null(susp.max_continuous_lb) : OrderedJson(nullptr);
    j["attainment"] = susp.attainment;
    j["raw_clock_ub"] = susp.has_raw_clock_ub ? finite_double_or_null(susp.raw_clock_ub) : OrderedJson(nullptr);
    j["raw_vs_merged_discrepancy"] = susp.raw_vs_merged_discrepancy;
    j["ongoing_violation_found"] = susp.ongoing_violation_found;
    j["permanent_suspension_certified"] = susp.permanent_suspension_certified;
    j["lp_queries_used"] = susp.lp_queries_used;
    j["prefix_verified"] = susp.prefix_verified;
    j["verdict"] = verify::suspension_verdict_to_string(susp.verdict);
    j["verdict_reason"] = susp.verdict_reason;
    if (include_witness && susp.witness.has_value())
    {
        j["witness"] = to_ordered_json(*susp.witness);
    }
    return j;
}

OrderedJson to_ordered_json(const verify::WitnessDecompositionEvent &event)
{
    return OrderedJson{
        {"step_index", event.step_index},
        {"transition", event.transition},
        {"category", event.category},
        {"t_start", finite_double_or_null(event.t_start)},
        {"t_end", finite_double_or_null(event.t_end)},
        {"duration", finite_double_or_null(event.duration)},
    };
}

OrderedJson to_ordered_json(const verify::WitnessDecomposition &decomp, bool include_events)
{
    OrderedJson j = OrderedJson::object();
    j["available"] = decomp.available;
    j["completed"] = decomp.completed;
    j["recovery_cost_param"] = decomp.recovery_cost_param;
    j["total_response"] = finite_double_or_null(decomp.total_response);
    j["initial_queue"] = finite_double_or_null(decomp.initial_queue);
    j["service_time"] = finite_double_or_null(decomp.service_time);
    j["interruption_time"] = finite_double_or_null(decomp.interruption_time);
    j["recovery_time"] = finite_double_or_null(decomp.recovery_time);
    j["spin_wait"] = finite_double_or_null(decomp.spin_wait);
    j["lock_wait"] = finite_double_or_null(decomp.lock_wait);
    j["inter_segment_wait"] = finite_double_or_null(decomp.inter_segment_wait);
    j["other_wait"] = finite_double_or_null(decomp.other_wait);
    j["first_dispatch_time"] = finite_double_or_null(decomp.first_dispatch_time);
    j["first_dispatch_to_completion"] = finite_double_or_null(decomp.first_dispatch_to_completion);
    j["identity_residual"] = finite_double_or_null(decomp.identity_residual);
    j["true_resumptions"] = decomp.true_resumptions;
    j["recovery_firings"] = decomp.recovery_firings;
    j["preemption_episodes"] = decomp.preemption_episodes;
    if (include_events)
    {
        OrderedJson events = OrderedJson::array();
        for (const auto &ev : decomp.events)
        {
            events.push_back(to_ordered_json(ev));
        }
        j["events"] = std::move(events);
    }
    return j;
}

OrderedJson to_ordered_json(const verify::LockMetrics &lock)
{
    return OrderedJson{
        {"name", lock.name},
        {"worst_hold", to_ordered_json(lock.worst_hold)},
        {"total_hold", to_ordered_json(lock.total_hold)},
        {"total_wait", to_ordered_json(lock.total_wait)},
    };
}

OrderedJson to_ordered_json(const verify::CoreMetrics &core, bool always_include_core_meta)
{
    OrderedJson j = OrderedJson::object();
    j["core"] = core.core;
    if (always_include_core_meta)
    {
        j["core_type"] = core.core_type.empty() ? OrderedJson(nullptr) : OrderedJson(core.core_type);
        j["speed"] = normalize_double(core.speed);
        j["capacity"] = core.capacity;
        j["policy"] = core.policy.empty() ? OrderedJson(nullptr) : OrderedJson(core.policy);
    }
    else
    {
        const bool non_unit_speed = std::abs(core.speed - 1.0) > 1e-12;
        if (!core.core_type.empty())
        {
            j["core_type"] = core.core_type;
        }
        if (!core.core_type.empty() || non_unit_speed)
        {
            j["speed"] = normalize_double(core.speed);
        }
        if (core.capacity > 1 || !core.core_type.empty())
        {
            j["capacity"] = core.capacity;
        }
        if (!core.policy.empty())
        {
            j["policy"] = core.policy;
        }
    }
    j["util_min"] = normalize_double(core.util_min);
    j["util_max"] = normalize_double(core.util_max);
    j["graph_busy_fraction"] = normalize_double(core.graph_busy_fraction);
    return j;
}

OrderedJson to_ordered_json(const verify::ChannelMetrics &channel)
{
    OrderedJson j = OrderedJson::object();
    j["source"] = channel.source;
    j["target"] = channel.target;
    j["buffer_size"] = channel.buffer_size;
    j["initial_tokens"] = channel.initial_tokens;
    j["max_occupancy"] = channel.max_occupancy;
    j["overflow"] = channel.overflow;
    j["drop_on_full"] = channel.drop_on_full;
    if (channel.payload_bytes.has_value())
    {
        j["payload_bytes"] = *channel.payload_bytes;
    }
    return j;
}

OrderedJson to_ordered_json(const verify::HorizonInfo &horizon, bool deadlock_analysis_certified)
{
    return OrderedJson{
        {"bound", horizon.bound},
        {"truncated", horizon.truncated},
        {"pruned_states", horizon.pruned_states},
        {"deadlock_analysis_certified", deadlock_analysis_certified},
    };
}

OrderedJson to_ordered_json(const Diagnostic &diagnostic)
{
    OrderedJson entry = OrderedJson::object();
    entry["code"] = diagnostic.code;
    entry["category"] = diagnostic.category;
    entry["severity"] = diagnostic.severity;
    entry["message"] = diagnostic.message;
    if (diagnostic.subject.has_value())
    {
        entry["subject"] = *diagnostic.subject;
    }
    if (diagnostic.fix.has_value())
    {
        entry["fix"] = *diagnostic.fix;
    }
    if (diagnostic.location.has_value() && (!diagnostic.location->file.empty() || diagnostic.location->line > 0))
    {
        OrderedJson loc = OrderedJson::object();
        loc["file"] = diagnostic.location->file;
        if (diagnostic.location->line > 0)
        {
            loc["line"] = diagnostic.location->line;
        }
        if (diagnostic.location->column > 0)
        {
            loc["column"] = diagnostic.location->column;
        }
        if (diagnostic.location->span > 0)
        {
            loc["span"] = diagnostic.location->span;
        }
        entry["location"] = std::move(loc);
    }
    return entry;
}

OrderedJson to_ordered_json(const Diagnostics &diagnostics)
{
    std::size_t errors = 0;
    std::size_t warnings = 0;
    std::size_t hints = 0;
    OrderedJson entries = OrderedJson::array();
    for (const Diagnostic &d : diagnostics.entries())
    {
        if (d.severity == "error")
        {
            ++errors;
        }
        else if (d.severity == "warning")
        {
            ++warnings;
        }
        else if (d.severity == "hint")
        {
            ++hints;
        }
        entries.push_back(to_ordered_json(d));
    }
    return OrderedJson{
        {"ok", diagnostics.ok()},
        {"exit_code", diagnostics.exit_code()},
        {"truncated", diagnostics.truncated()},
        {"summary", OrderedJson{{"errors", errors}, {"warnings", warnings}, {"hints", hints}}},
        {"entries", std::move(entries)},
    };
}

// ---------------------------------------------------------------------------
// Dedicated Static Analysis JSON builders (schema: ptpn.static-analysis v1)
// ---------------------------------------------------------------------------

OrderedJson build_static_analysis_task_json(const verify::TaskMetrics &task, const verify::MetricsReport &report,
                                            const StaticAnalysisJsonOptions &options)
{
    OrderedJson j = OrderedJson::object();
    j["name"] = task.name;
    j["kind"] = task.is_isr ? "isr" : "task";
    j["core"] = task.core;
    j["priority"] = task.priority;
    if (task.is_isr)
    {
        j["isr"] = OrderedJson{
            {"irq_priority", task.irq_priority},
            {"maskable", task.maskable},
            {"nested", task.nested},
        };
    }
    j["wcet"] = task.wcet;
    j["bcet"] = task.bcet;
    j["period"] = task.period;
    j["deadline"] = task.has_deadline ? OrderedJson(task.deadline) : OrderedJson(nullptr);
    j["observed"] = task.observed;
    j["activations"] = task.activations;
    j["jobs_per_hyperperiod"] = task.jobs_per_hyperperiod;
    j["max_in_flight"] = task.max_in_flight;

    OrderedJson timing = OrderedJson::object();
    timing["bcrt"] = task.observed ? to_ordered_json(task.bcrt) : OrderedJson(nullptr);
    timing["wcrt"] = task.observed ? to_ordered_json(task.wcrt) : OrderedJson(nullptr);
    timing["wcrt_infinite"] = task.observed && task.wcrt.infinite;
    timing["wcrt_lb"] = (task.observed && report.wcrt_lb_valid) ? to_ordered_json(task.wcrt_lb) : OrderedJson(nullptr);
    timing["completed_wcrt_lb"] = (task.observed && report.wcrt_lb_valid && task.has_completed_wcrt_lb)
                                      ? to_ordered_json(task.completed_wcrt_lb)
                                      : OrderedJson(nullptr);
    timing["completed_wcrt_ub"] =
        (task.observed && task.has_completed_wcrt_ub) ? to_ordered_json(task.completed_wcrt_ub) : OrderedJson(nullptr);
    timing["jitter"] = task.observed ? to_ordered_json(task.jitter) : OrderedJson(nullptr);
    timing["slack"] = (task.observed && task.has_deadline) ? to_ordered_json(task.slack) : OrderedJson(nullptr);
    timing["wcrt_exact"] = task.wcrt_exact;
    timing["wcrt_interval_tight"] = report.wcrt_lb_valid && task.wcrt_interval_tight;
    timing["wcrt_capped"] = task.wcrt_capped;
    timing["evidence"] = task.wcrt_evidence.empty() ? OrderedJson(nullptr) : OrderedJson(task.wcrt_evidence);
    timing["undecided_reason"] =
        task.undecided_reason.empty() ? OrderedJson(nullptr) : OrderedJson(task.undecided_reason);
    j["timing"] = std::move(timing);

    OrderedJson verdict = OrderedJson::object();
    verdict["deadline"] =
        task.has_deadline ? OrderedJson(verify::deadline_verdict_to_string(task.verdict)) : OrderedJson(nullptr);
    verdict["deadline_missed"] = deadline_missed_or_null(task.has_deadline, task.verdict, task.deadline_missed);
    verdict["local_deadlock"] =
        task.local_deadlock ? OrderedJson(true)
                            : (report.periodic_certification ? OrderedJson(nullptr) : OrderedJson(false));
    verdict["local_deadlock_scc_size"] = task.local_deadlock_scc_size;
    verdict["non_completion_certified"] = task.non_completion_certified;
    j["verdict"] = std::move(verdict);

    if (task.has_max_response_jitter)
    {
        j["jitter_check"] = OrderedJson{
            {"bound", task.max_response_jitter},
            {"verdict", verify::deadline_verdict_to_string(task.jitter_verdict)},
            {"violated", task.jitter_verdict == verify::DeadlineVerdict::Unknown
                             ? OrderedJson(nullptr)
                             : OrderedJson(task.jitter_violated)},
        };
    }

    j["interference"] = OrderedJson{
        {"worst_interference", task.observed ? to_ordered_json(task.worst_interference) : OrderedJson(nullptr)},
        {"worst_blocking", task.observed ? to_ordered_json(task.worst_blocking) : OrderedJson(nullptr)},
        {"worst_initial_wait", task.observed ? to_ordered_json(task.worst_initial_wait) : OrderedJson(nullptr)},
        {"worst_spin_wait", task.observed ? to_ordered_json(task.worst_spin_wait) : OrderedJson(nullptr)},
        {"max_preemptions", task.observed ? OrderedJson(task.max_preemptions) : OrderedJson(nullptr)},
    };

    if (task.suspension.evaluated)
    {
        j["suspension"] = to_ordered_json(task.suspension, options.include_certificates);
    }
    if (task.wcrt_decomposition.available)
    {
        j["wcrt_decomposition"] = to_ordered_json(task.wcrt_decomposition, options.include_witness_traces);
    }

    OrderedJson witness = OrderedJson::object();
    if (options.include_witness_traces)
    {
        if (!task.worst_case_path.empty())
        {
            witness["worst_case_path"] = task.worst_case_path;
        }
        if (!task.worst_case_trace.empty())
        {
            witness["worst_case_trace"] = build_witness_trace_array(task.worst_case_trace);
        }
    }
    if (options.include_certificates)
    {
        if (task.non_completion_certificate.has_value())
        {
            witness["non_completion_certificate"] = to_ordered_json(*task.non_completion_certificate);
        }
        if (task.periodic_certificate.has_value())
        {
            witness["periodic_certificate"] = to_ordered_json(*task.periodic_certificate);
        }
    }
    if (!witness.empty())
    {
        j["witness"] = std::move(witness);
    }

    return j;
}

OrderedJson build_static_analysis_chain_json(const verify::ChainMetrics &chain, const verify::MetricsReport &report,
                                             const StaticAnalysisJsonOptions &options)
{
    OrderedJson j = OrderedJson::object();
    j["id"] = chain.id;
    j["semantics"] = tdg::to_string(chain.semantics);
    j["tasks"] = chain.tasks;
    j["observed"] = chain.observed;
    j["deadline"] = chain.has_deadline ? OrderedJson(chain.deadline) : OrderedJson(nullptr);

    OrderedJson timing = OrderedJson::object();
    timing["bcrt"] = chain.observed ? to_ordered_json(chain.bcrt) : OrderedJson(nullptr);
    timing["wcrt"] = chain.observed ? to_ordered_json(chain.wcrt) : OrderedJson(nullptr);
    timing["wcrt_infinite"] = chain.observed && chain.wcrt.infinite;
    timing["wcrt_lb"] =
        (chain.observed && report.wcrt_lb_valid) ? to_ordered_json(chain.wcrt_lb) : OrderedJson(nullptr);
    timing["completed_wcrt_lb"] = (chain.observed && report.wcrt_lb_valid && chain.has_completed_wcrt_lb)
                                      ? to_ordered_json(chain.completed_wcrt_lb)
                                      : OrderedJson(nullptr);
    timing["completed_wcrt_ub"] = (chain.observed && chain.has_completed_wcrt_ub)
                                      ? to_ordered_json(chain.completed_wcrt_ub)
                                      : OrderedJson(nullptr);
    timing["jitter"] = chain.observed ? to_ordered_json(chain.jitter) : OrderedJson(nullptr);
    timing["slack"] = (chain.observed && chain.has_deadline) ? to_ordered_json(chain.slack) : OrderedJson(nullptr);
    timing["wcrt_exact"] = chain.wcrt_exact;
    timing["wcrt_interval_tight"] = report.wcrt_lb_valid && chain.wcrt_interval_tight;
    timing["evidence"] = chain.wcrt_evidence.empty() ? OrderedJson(nullptr) : OrderedJson(chain.wcrt_evidence);
    timing["undecided_reason"] =
        chain.undecided_reason.empty() ? OrderedJson(nullptr) : OrderedJson(chain.undecided_reason);
    j["timing"] = std::move(timing);

    j["verdict"] = OrderedJson{
        {"deadline",
         chain.has_deadline ? OrderedJson(verify::deadline_verdict_to_string(chain.verdict)) : OrderedJson(nullptr)},
        {"deadline_missed", deadline_missed_or_null(chain.has_deadline, chain.verdict, chain.deadline_missed)},
        {"non_completion_certified", chain.non_completion_certified},
    };

    OrderedJson witness = OrderedJson::object();
    if (options.include_witness_traces)
    {
        if (!chain.worst_case_path.empty())
        {
            witness["worst_case_path"] = chain.worst_case_path;
        }
        if (!chain.worst_case_trace.empty())
        {
            witness["worst_case_trace"] = build_witness_trace_array(chain.worst_case_trace);
        }
    }
    if (options.include_certificates && chain.non_completion_certificate.has_value())
    {
        witness["non_completion_certificate"] = to_ordered_json(*chain.non_completion_certificate);
    }
    if (!witness.empty())
    {
        j["witness"] = std::move(witness);
    }

    return j;
}

OrderedJson build_static_analysis_report_json(const verify::MetricsReport &report, const Diagnostics *diagnostics,
                                              const StaticAnalysisJsonOptions &options)
{
    OrderedJson root = OrderedJson::object();
    root["schema"] = std::string(kStaticAnalysisSchema);
    root["version"] = kStaticAnalysisSchemaVersion;

    const bool focused = !report.response_task.empty();
    if (focused)
    {
        OrderedJson scope = OrderedJson::object();
        scope["kind"] = report.response_kind;
        scope["task"] = report.response_task;
        if (report.response_kind == "response-dominance")
        {
            scope["response_dominated"] = report.response_dominated;
        }
        root["scope"] = std::move(scope);
    }

    const std::string ce = classify_counterexample(report);
    OrderedJson summary = OrderedJson::object();
    summary["schedulable"] =
        (focused || report.schedulability == verify::Schedulability::Unknown) ? OrderedJson(nullptr)
                                                                              : OrderedJson(report.schedulable);
    summary["schedulability"] =
        focused ? OrderedJson("unknown") : OrderedJson(verify::schedulability_to_string(report.schedulability));
    summary["bounded"] = report.bounded;
    summary["exact"] = report.exact;
    summary["wcrt_exact"] = report.wcrt_exact;
    summary["wcrt_lb_valid"] = report.wcrt_lb_valid;
    summary["truncated"] = is_report_truncated(report);
    summary["deadlock_analysis_certified"] = report.deadlock_analysis_certified;
    summary["counterexample"] = ce.empty() ? OrderedJson(nullptr) : OrderedJson(ce);
    summary["time_unit"] = report.time_unit.empty() ? OrderedJson(nullptr) : OrderedJson(report.time_unit);
    summary["hyperperiod"] = report.hyperperiod;
    summary["recovery_cost"] = report.recovery_cost;
    summary["has_steady_cycle"] = report.has_steady_cycle;
    summary["recurrent_scc_size"] = report.recurrent_scc_size;
    summary["states"] = report.states;
    summary["transitions"] = report.transitions;
    summary["deadlock_states"] = report.deadlock_states;
    summary["overflow_places"] = report.overflow_places;
    if (report.horizon.enabled)
    {
        summary["horizon"] = to_ordered_json(report.horizon, report.deadlock_analysis_certified);
    }
    root["summary"] = std::move(summary);

    OrderedJson tasks = OrderedJson::array();
    for (const auto &t : report.tasks)
    {
        tasks.push_back(build_static_analysis_task_json(t, report, options));
    }
    root["tasks"] = std::move(tasks);

    OrderedJson chains = OrderedJson::array();
    for (const auto &c : report.chains)
    {
        chains.push_back(build_static_analysis_chain_json(c, report, options));
    }
    root["chains"] = std::move(chains);

    OrderedJson channels = OrderedJson::array();
    for (const auto &ch : report.channels)
    {
        OrderedJson cj = to_ordered_json(ch);
        if (!ch.payload_bytes.has_value())
        {
            cj["payload_bytes"] = nullptr;
        }
        channels.push_back(std::move(cj));
    }
    root["channels"] = std::move(channels);

    OrderedJson locks = OrderedJson::array();
    for (const auto &l : report.locks)
    {
        locks.push_back(to_ordered_json(l));
    }
    root["locks"] = std::move(locks);

    OrderedJson cores = OrderedJson::array();
    for (const auto &c : report.cores)
    {
        cores.push_back(to_ordered_json(c, /*always_include_core_meta=*/true));
    }
    root["cores"] = std::move(cores);

    if (options.include_diagnostics && diagnostics != nullptr)
    {
        root["diagnostics"] = to_ordered_json(*diagnostics);
    }

    return root;
}

OrderedJson build_static_analysis_report_json(const verify::AnalysisWorkflowResult &result,
                                              const Diagnostics *diagnostics, const StaticAnalysisJsonOptions &options)
{
    if (!result.report.has_value())
    {
        OrderedJson root = OrderedJson::object();
        root["schema"] = std::string(kStaticAnalysisSchema);
        root["version"] = kStaticAnalysisSchemaVersion;
        root["summary"] = OrderedJson{
            {"analyzed", false},
            {"schedulable", nullptr},
            {"schedulability", "unknown"},
            {"max_states", result.max_states},
            {"truncated", is_workflow_truncated(result)},
            {"max_states_truncated", result.max_states_truncated},
            {"horizon_truncated", result.horizon_truncated},
        };
        root["tasks"] = OrderedJson::array();
        root["chains"] = OrderedJson::array();
        root["channels"] = OrderedJson::array();
        root["locks"] = OrderedJson::array();
        root["cores"] = OrderedJson::array();
        if (options.include_diagnostics && diagnostics != nullptr)
        {
            root["diagnostics"] = to_ordered_json(*diagnostics);
        }
        return root;
    }

    OrderedJson root = build_static_analysis_report_json(*result.report, diagnostics, options);
    OrderedJson &summary = root["summary"];
    summary["truncated"] = is_workflow_truncated(result);
    summary["max_states"] = result.max_states;
    summary["max_states_truncated"] = result.max_states_truncated;
    summary["horizon_truncated"] = result.horizon_truncated || result.report->horizon.truncated;
    if (!result.budget_reason.empty())
    {
        summary["budget_reason"] = result.budget_reason;
    }
    if (result.symmetry_applied)
    {
        summary["symmetry"] = OrderedJson{
            {"applied", true},
            {"group_order", result.symmetry_group_order},
        };
    }
    return root;
}

std::string format_static_analysis_json(const verify::MetricsReport &report, const Diagnostics *diagnostics,
                                        const StaticAnalysisJsonOptions &options)
{
    return build_static_analysis_report_json(report, diagnostics, options).dump(options.indent) + "\n";
}

std::string format_static_analysis_json(const verify::AnalysisWorkflowResult &result, const Diagnostics *diagnostics,
                                        const StaticAnalysisJsonOptions &options)
{
    return build_static_analysis_report_json(result, diagnostics, options).dump(options.indent) + "\n";
}

bool write_static_analysis_json(const verify::MetricsReport &report, const std::string &path,
                                const Diagnostics *diagnostics, const StaticAnalysisJsonOptions &options)
{
    return write_text_file(path, format_static_analysis_json(report, diagnostics, options));
}

bool write_static_analysis_json(const verify::AnalysisWorkflowResult &result, const std::string &path,
                                const Diagnostics *diagnostics, const StaticAnalysisJsonOptions &options)
{
    return write_text_file(path, format_static_analysis_json(result, diagnostics, options));
}

// ---------------------------------------------------------------------------
// Compatible structured JSON builders for existing CLI/export schemas
// ---------------------------------------------------------------------------

OrderedJson build_periodic_noncompletion_json(const verify::MetricsReport &report)
{
    OrderedJson obj = OrderedJson::object();
    for (const verify::TaskMetrics &task : report.tasks)
    {
        OrderedJson entry = OrderedJson::object();
        if (const auto &cert = task.periodic_certificate)
        {
            entry["status"] = "certified";
            entry["cycle_duration"] = cert->cycle_duration;
            entry["initial_active"] = cert->initial_active;
            OrderedJson prefix = OrderedJson::array();
            for (const auto &s : cert->prefix)
            {
                prefix.push_back(to_ordered_json(s));
            }
            OrderedJson cycle = OrderedJson::array();
            for (const auto &s : cert->cycle)
            {
                cycle.push_back(to_ordered_json(s));
            }
            entry["prefix"] = std::move(prefix);
            entry["cycle"] = std::move(cycle);
        }
        else
        {
            entry["status"] = "unknown";
        }
        obj[task.name] = std::move(entry);
    }
    return obj;
}

OrderedJson build_metrics_json(const verify::MetricsReport &report)
{
    OrderedJson root = OrderedJson::object();
    if (!report.response_task.empty())
    {
        const verify::TaskMetrics &task = report.tasks.front();
        root["scope"] = OrderedJson{{"kind", report.response_kind}, {"task", report.response_task}};
        if (report.response_kind == "response-dominance")
        {
            root["response_dominated"] = report.response_dominated;
        }
        root["states"] = report.states;
        root["transitions"] = report.transitions;
        root["truncated"] = is_report_truncated(report);
        root["schedulable"] = nullptr;
        root["deadlock"] = nullptr;
        root["tasks"] = OrderedJson::array({OrderedJson{
            {"name", task.name},
            {"wcrt", task.observed ? to_ordered_json(task.wcrt) : OrderedJson(nullptr)},
            {"wcrt_infinite", task.observed && task.wcrt.infinite},
            {"wcrt_lb", (task.observed && report.wcrt_lb_valid) ? to_ordered_json(task.wcrt_lb) : OrderedJson(nullptr)},
            {"wcrt_exact", task.wcrt_exact},
            {"wcrt_capped", task.wcrt_capped},
            {"deadline", task.has_deadline ? OrderedJson(task.deadline) : OrderedJson(nullptr)},
            {"verdict", verify::deadline_verdict_to_string(task.verdict)},
        }});
        return root;
    }

    if (report.periodic_certification)
    {
        root["periodic_noncompletion"] = build_periodic_noncompletion_json(report);
    }
    root["exact"] = report.exact;
    root["wcrt_lb_valid"] = report.wcrt_lb_valid;
    root["wcrt_exact"] = report.wcrt_exact;
    root["truncated"] = is_report_truncated(report);
    root["states"] = report.states;
    root["transitions"] = report.transitions;
    root["peak_clock_dim"] = report.peak_clock_dim;
    root["peak_memory_kb"] = report.peak_memory_kb;
    root["lowering_ms"] = normalize_double(report.lowering_ms);
    root["exploration_ms"] = normalize_double(report.exploration_ms);
    root["metrics_ms"] = normalize_double(report.metrics_ms);
    root["suspension_clocks_projected"] = report.suspension_clocks_projected;
    root["peak_projected_suspension_dims"] = report.peak_projected_suspension_dims;
    root["peak_kept_suspension_dims"] = report.peak_kept_suspension_dims;
    root["states_with_projected_suspension"] = report.states_with_projected_suspension;
    root["recovery_cost"] = report.recovery_cost;
    if (!report.time_unit.empty())
    {
        root["time_unit"] = report.time_unit;
    }
    root["bounded"] = report.bounded;
    root["schedulable"] = report.schedulability == verify::Schedulability::Unknown ? OrderedJson(nullptr)
                                                                                   : OrderedJson(report.schedulable);
    root["schedulability"] = verify::schedulability_to_string(report.schedulability);
    root["has_steady_cycle"] = report.has_steady_cycle;
    root["recurrent_scc_size"] = report.recurrent_scc_size;
    root["hyperperiod"] = report.hyperperiod;
    if (report.horizon.enabled)
    {
        root["horizon"] = to_ordered_json(report.horizon, report.deadlock_analysis_certified);
    }
    root["deadlock_states"] = report.deadlock_states;

    OrderedJson tasks = OrderedJson::array();
    for (const verify::TaskMetrics &t : report.tasks)
    {
        OrderedJson tj = OrderedJson::object();
        tj["name"] = t.name;
        if (t.is_isr)
        {
            tj["is_isr"] = true;
            tj["irq_priority"] = t.irq_priority;
            tj["maskable"] = t.maskable;
            tj["nested"] = t.nested;
        }
        tj["core"] = t.core;
        tj["priority"] = t.priority;
        tj["wcet"] = t.wcet;
        tj["bcet"] = t.bcet;
        tj["period"] = t.period;
        tj["deadline"] = t.has_deadline ? OrderedJson(t.deadline) : OrderedJson(nullptr);
        tj["observed"] = t.observed;
        tj["activations"] = t.activations;
        tj["wcrt"] = t.observed ? to_ordered_json(t.wcrt) : OrderedJson(nullptr);
        tj["wcrt_infinite"] = t.observed && t.wcrt.infinite;
        tj["wcrt_lb"] = (t.observed && report.wcrt_lb_valid) ? to_ordered_json(t.wcrt_lb) : OrderedJson(nullptr);
        tj["wcrt_interval_tight"] = report.wcrt_lb_valid && t.wcrt_interval_tight;
        tj["wcrt_exact"] = t.wcrt_exact;
        tj["wcrt_capped"] = t.wcrt_capped;
        tj["wcrt_evidence"] = t.wcrt_evidence;
        if (!t.undecided_reason.empty())
        {
            tj["undecided_reason"] = t.undecided_reason;
        }
        tj["non_completion_certified"] = t.non_completion_certified;
        if (t.observed)
        {
            tj["completed_wcrt_lb"] = (report.wcrt_lb_valid && t.has_completed_wcrt_lb)
                                          ? to_ordered_json(t.completed_wcrt_lb)
                                          : OrderedJson(nullptr);
            tj["completed_wcrt_ub"] =
                t.has_completed_wcrt_ub ? to_ordered_json(t.completed_wcrt_ub) : OrderedJson(nullptr);
        }
        if (t.non_completion_certificate.has_value())
        {
            tj["non_completion_certificate"] = to_ordered_json(*t.non_completion_certificate);
        }
        tj["bcrt"] = t.observed ? to_ordered_json(t.bcrt) : OrderedJson(nullptr);
        tj["jitter"] = t.observed ? to_ordered_json(t.jitter) : OrderedJson(nullptr);
        if (t.has_max_response_jitter)
        {
            tj["max_response_jitter"] = t.max_response_jitter;
            tj["jitter_verdict"] = verify::deadline_verdict_to_string(t.jitter_verdict);
            tj["jitter_violated"] = t.jitter_verdict == verify::DeadlineVerdict::Unknown
                                        ? OrderedJson(nullptr)
                                        : OrderedJson(t.jitter_violated);
        }
        tj["worst_interference"] = t.observed ? to_ordered_json(t.worst_interference) : OrderedJson(nullptr);
        tj["worst_blocking"] = t.observed ? to_ordered_json(t.worst_blocking) : OrderedJson(nullptr);
        tj["worst_initial_wait"] = t.observed ? to_ordered_json(t.worst_initial_wait) : OrderedJson(nullptr);
        tj["worst_spin_wait"] = t.observed ? to_ordered_json(t.worst_spin_wait) : OrderedJson(nullptr);
        tj["max_preemptions"] = t.observed ? OrderedJson(t.max_preemptions) : OrderedJson(nullptr);
        tj["max_in_flight"] = t.max_in_flight;
        tj["slack"] = (t.observed && t.has_deadline) ? to_ordered_json(t.slack) : OrderedJson(nullptr);
        tj["deadline_missed"] = deadline_missed_or_null(t.has_deadline, t.verdict, t.deadline_missed);
        if (t.has_deadline)
        {
            tj["verdict"] = verify::deadline_verdict_to_string(t.verdict);
        }
        if (!t.worst_case_path.empty())
        {
            tj["worst_case_path"] = t.worst_case_path;
        }
        if (!t.worst_case_trace.empty())
        {
            tj["worst_case_trace"] = build_witness_trace_array(t.worst_case_trace);
        }
        if (t.suspension.evaluated)
        {
            tj["suspension"] = to_ordered_json(t.suspension, /*include_witness=*/true);
        }
        if (t.wcrt_decomposition.available)
        {
            tj["wcrt_decomposition"] = to_ordered_json(t.wcrt_decomposition, /*include_events=*/true);
        }
        tj["local_deadlock"] =
            t.local_deadlock ? OrderedJson(true)
                             : (report.periodic_certification ? OrderedJson(nullptr) : OrderedJson(false));
        tj["local_deadlock_scc_size"] = t.local_deadlock_scc_size;
        tj["jobs_per_hyperperiod"] = t.jobs_per_hyperperiod;
        tasks.push_back(std::move(tj));
    }
    root["tasks"] = std::move(tasks);

    if (!report.chains.empty())
    {
        OrderedJson chains = OrderedJson::array();
        for (const verify::ChainMetrics &c : report.chains)
        {
            OrderedJson cj = OrderedJson::object();
            cj["id"] = c.id;
            cj["semantics"] = tdg::to_string(c.semantics);
            cj["tasks"] = c.tasks;
            cj["observed"] = c.observed;
            cj["deadline"] = c.has_deadline ? OrderedJson(c.deadline) : OrderedJson(nullptr);
            cj["wcrt"] = c.observed ? to_ordered_json(c.wcrt) : OrderedJson(nullptr);
            cj["wcrt_infinite"] = c.observed && c.wcrt.infinite;
            cj["wcrt_lb"] = (c.observed && report.wcrt_lb_valid) ? to_ordered_json(c.wcrt_lb) : OrderedJson(nullptr);
            cj["wcrt_exact"] = c.wcrt_exact;
            cj["wcrt_evidence"] = c.wcrt_evidence;
            if (!c.undecided_reason.empty())
            {
                cj["undecided_reason"] = c.undecided_reason;
            }
            cj["non_completion_certified"] = c.non_completion_certified;
            if (c.observed)
            {
                cj["completed_wcrt_lb"] = (report.wcrt_lb_valid && c.has_completed_wcrt_lb)
                                              ? to_ordered_json(c.completed_wcrt_lb)
                                              : OrderedJson(nullptr);
                cj["completed_wcrt_ub"] =
                    c.has_completed_wcrt_ub ? to_ordered_json(c.completed_wcrt_ub) : OrderedJson(nullptr);
            }
            if (c.non_completion_certificate.has_value())
            {
                cj["non_completion_certificate"] = to_ordered_json(*c.non_completion_certificate);
            }
            cj["bcrt"] = c.observed ? to_ordered_json(c.bcrt) : OrderedJson(nullptr);
            cj["jitter"] = c.observed ? to_ordered_json(c.jitter) : OrderedJson(nullptr);
            cj["slack"] = (c.observed && c.has_deadline) ? to_ordered_json(c.slack) : OrderedJson(nullptr);
            cj["deadline_missed"] = deadline_missed_or_null(c.has_deadline, c.verdict, c.deadline_missed);
            if (c.has_deadline)
            {
                cj["verdict"] = verify::deadline_verdict_to_string(c.verdict);
            }
            if (!c.worst_case_path.empty())
            {
                cj["worst_case_path"] = c.worst_case_path;
            }
            if (!c.worst_case_trace.empty())
            {
                cj["worst_case_trace"] = build_witness_trace_array(c.worst_case_trace);
            }
            chains.push_back(std::move(cj));
        }
        root["chains"] = std::move(chains);
    }

    if (!report.channels.empty())
    {
        OrderedJson channels = OrderedJson::array();
        for (const verify::ChannelMetrics &ch : report.channels)
        {
            channels.push_back(to_ordered_json(ch));
        }
        root["channels"] = std::move(channels);
    }

    OrderedJson locks = OrderedJson::array();
    for (const verify::LockMetrics &l : report.locks)
    {
        locks.push_back(to_ordered_json(l));
    }
    root["locks"] = std::move(locks);

    OrderedJson cores = OrderedJson::array();
    for (const verify::CoreMetrics &c : report.cores)
    {
        cores.push_back(to_ordered_json(c, /*always_include_core_meta=*/false));
    }
    root["cores"] = std::move(cores);

    return root;
}

OrderedJson build_telemetry_json(const verify::MetricsReport &report)
{
    OrderedJson j = OrderedJson::object();
    j["net_places"] = report.net_places;
    j["net_transitions"] = report.net_transitions;
    j["t1_transitions"] = report.t1_transitions;
    j["t2_transitions"] = report.t2_transitions;
    j["uniform_2t_clock_slots"] = report.uniform_2t_clock_slots;
    j["formal_clock_slots"] = report.formal_clock_slots;
    j["max_active_clocks"] = report.max_active_clocks;
    j["peak_clock_dim"] = report.peak_clock_dim;
    j["scg_classes"] = report.states;
    j["scg_edges"] = report.transitions;
    j["scg_table_bytes"] = report.scg_table_bytes;
    j["peak_memory_kb"] = report.peak_memory_kb;
    j["exact"] = report.exact;
    j["wcrt_lb_valid"] = report.wcrt_lb_valid;
    j["wcrt_exact"] = report.wcrt_exact;
    j["truncated"] = is_report_truncated(report);
    j["schedulable"] = report.schedulability == verify::Schedulability::Unknown ? OrderedJson(nullptr)
                                                                                : OrderedJson(report.schedulable);
    j["schedulability"] = verify::schedulability_to_string(report.schedulability);
    j["deadlock_states"] = report.deadlock_states;
    if (report.horizon.enabled)
    {
        j["horizon"] = to_ordered_json(report.horizon, report.deadlock_analysis_certified);
    }
    j["peak_projected_suspension_dims"] = report.peak_projected_suspension_dims;
    j["peak_kept_suspension_dims"] = report.peak_kept_suspension_dims;
    j["states_with_projected_suspension"] = report.states_with_projected_suspension;
    j["recovery_cost"] = report.recovery_cost;
    if (!report.time_unit.empty())
    {
        j["time_unit"] = report.time_unit;
    }

    j["timing_ms"] = OrderedJson{
        {"scg_build_ms", normalize_double(report.scg_build_ms)},
        {"dbm_query_ms", normalize_double(report.dbm_query_ms)},
        {"path_lp_ms", normalize_double(report.path_lp_ms)},
        {"scc_starv_ms", normalize_double(report.scc_starv_ms)},
        {"lowering_ms", normalize_double(report.lowering_ms)},
        {"exploration_ms", normalize_double(report.exploration_ms)},
        {"metrics_ms", normalize_double(report.metrics_ms)},
    };

    if (report.target_ablation.evaluated)
    {
        const auto &ab = report.target_ablation;
        j["target_ablation"] = OrderedJson{
            {"task", ab.task},
            {"window_states", ab.window_states},
            {"window_edges", ab.window_edges},
            {"engine_dbm_ms", normalize_double(ab.engine_dbm_ms)},
            {"engine_local_lp_ms", normalize_double(ab.engine_local_lp_ms)},
            {"engine_full_lp_ms", normalize_double(ab.engine_full_lp_ms)},
            {"dbm_bcrt", to_ordered_json(ab.dbm_bcrt)},
            {"dbm_wcrt", to_ordered_json(ab.dbm_wcrt)},
            {"local_lp_wcrt", to_ordered_json(ab.local_lp_wcrt)},
            {"lp_bcrt", to_ordered_json(ab.lp_bcrt)},
            {"lp_wcrt", to_ordered_json(ab.lp_wcrt)},
            {"prefix_verified", ab.prefix_verified},
            {"prefix_status", ab.prefix_status},
        };
    }

    OrderedJson tasks = OrderedJson::array();
    for (const auto &t : report.tasks)
    {
        OrderedJson tj = OrderedJson::object();
        tj["name"] = t.name;
        if (t.is_isr)
        {
            tj["is_isr"] = true;
            tj["irq_priority"] = t.irq_priority;
            tj["maskable"] = t.maskable;
            tj["nested"] = t.nested;
        }
        tj["core"] = t.core;
        tj["priority"] = t.priority;
        tj["bcet"] = t.bcet;
        tj["wcet"] = t.wcet;
        tj["period"] = t.period;
        tj["deadline"] = t.has_deadline ? OrderedJson(t.deadline) : OrderedJson(nullptr);
        tj["observed"] = t.observed;
        tj["bcrt"] = t.observed ? to_ordered_json(t.bcrt) : OrderedJson(nullptr);
        tj["wcrt"] = t.observed ? to_ordered_json(t.wcrt) : OrderedJson(nullptr);
        tj["wcrt_infinite"] = t.observed && t.wcrt.infinite;
        tj["wcrt_lb"] = (t.observed && report.wcrt_lb_valid) ? to_ordered_json(t.wcrt_lb) : OrderedJson(nullptr);
        tj["wcrt_exact"] = t.wcrt_exact;
        tj["wcrt_evidence"] = t.wcrt_evidence;
        tj["undecided_reason"] = t.undecided_reason;
        tj["verdict"] =
            t.has_deadline ? OrderedJson(verify::deadline_verdict_to_string(t.verdict)) : OrderedJson(nullptr);
        tj["worst_blocking"] = t.observed ? to_ordered_json(t.worst_blocking) : OrderedJson(nullptr);
        tj["worst_interference"] = t.observed ? to_ordered_json(t.worst_interference) : OrderedJson(nullptr);
        tj["worst_initial_wait"] = t.observed ? to_ordered_json(t.worst_initial_wait) : OrderedJson(nullptr);
        tj["worst_spin_wait"] = t.observed ? to_ordered_json(t.worst_spin_wait) : OrderedJson(nullptr);
        tj["max_preemptions"] = t.observed ? OrderedJson(t.max_preemptions) : OrderedJson(nullptr);
        tj["local_deadlock"] =
            t.local_deadlock ? OrderedJson(true)
                             : (report.periodic_certification ? OrderedJson(nullptr) : OrderedJson(false));
        tj["local_deadlock_scc_size"] = t.local_deadlock_scc_size;
        tj["candidate_scc_count"] = t.candidate_scc_count;
        tj["non_completion_certified"] = t.non_completion_certified;
        tj["completed_wcrt_lb"] = (t.observed && report.wcrt_lb_valid && t.has_completed_wcrt_lb)
                                      ? to_ordered_json(t.completed_wcrt_lb)
                                      : OrderedJson(nullptr);
        tj["completed_wcrt_ub"] =
            (t.observed && t.has_completed_wcrt_ub) ? to_ordered_json(t.completed_wcrt_ub) : OrderedJson(nullptr);
        tj["window_states"] = t.window_states;
        tj["window_edges"] = t.window_edges;
        tj["raw_dbm_bound"] = OrderedJson{
            {"min", t.observed ? to_ordered_json(t.raw_dbm_bcrt) : OrderedJson(nullptr)},
            {"max", t.observed ? to_ordered_json(t.raw_dbm_wcrt) : OrderedJson(nullptr)},
            {"lb", (t.observed && report.wcrt_lb_valid) ? to_ordered_json(t.raw_dbm_wcrt_lb) : OrderedJson(nullptr)},
        };
        tj["r_disp_bound"] = OrderedJson{
            {"min", t.observed ? to_ordered_json(t.r_disp_min) : OrderedJson(nullptr)},
            {"max", t.observed ? to_ordered_json(t.r_disp_max) : OrderedJson(nullptr)},
        };
        tj["completing_branch_bound"] = (t.observed && t.has_completing_branch_bounds)
                                            ? OrderedJson{{"min", to_ordered_json(t.completing_branch_min)},
                                                          {"max", to_ordered_json(t.completing_branch_max)}}
                                            : OrderedJson(nullptr);
        tj["path_lp_bound"] = OrderedJson{
            {"min", t.observed ? to_ordered_json(t.bcrt) : OrderedJson(nullptr)},
            {"max", t.observed ? to_ordered_json(t.wcrt) : OrderedJson(nullptr)},
            {"lb", (t.observed && report.wcrt_lb_valid) ? to_ordered_json(t.wcrt_lb) : OrderedJson(nullptr)},
            {"prefix_verified", t.prefix_verified},
            {"prefix_status", t.prefix_status},
        };
        if (t.non_completion_certificate.has_value())
        {
            tj["non_completion_certificate"] = to_ordered_json(*t.non_completion_certificate);
        }
        if (t.periodic_certificate.has_value())
        {
            const auto &pc = *t.periodic_certificate;
            tj["periodic_certificate"] = OrderedJson{
                {"cycle_duration", pc.cycle_duration},
                {"prefix_len", pc.prefix.size()},
                {"cycle_len", pc.cycle.size()},
            };
        }
        if (t.wcrt_decomposition.available)
        {
            OrderedJson dec = to_ordered_json(t.wcrt_decomposition, /*include_events=*/false);
            dec.erase("available");
            tj["wcrt_decomposition"] = std::move(dec);
        }
        if (t.suspension.evaluated)
        {
            const auto &s = t.suspension;
            OrderedJson sj = OrderedJson{
                {"verdict", verify::suspension_verdict_to_string(s.verdict)},
                {"threshold", s.has_threshold ? finite_double_or_null(s.threshold) : OrderedJson(nullptr)},
                {"max_continuous_lb",
                 s.has_max_continuous_lb ? finite_double_or_null(s.max_continuous_lb) : OrderedJson(nullptr)},
                {"max_continuous_ub", s.max_continuous_ub_infinite
                                          ? OrderedJson("inf")
                                          : (s.has_max_continuous_ub ? finite_double_or_null(s.max_continuous_ub)
                                                                     : OrderedJson(nullptr))},
                {"raw_clock_ub", s.has_raw_clock_ub ? finite_double_or_null(s.raw_clock_ub) : OrderedJson(nullptr)},
                {"raw_vs_merged_discrepancy", s.raw_vs_merged_discrepancy},
                {"lp_queries_used", s.lp_queries_used},
                {"prefix_verified", s.prefix_verified},
                {"verdict_reason", s.verdict_reason},
            };
            if (s.witness.has_value())
            {
                sj["witness_duration"] =
                    s.witness->unbounded ? OrderedJson("inf") : finite_double_or_null(s.witness->duration);
                sj["witness_ongoing"] = s.witness->ongoing;
                sj["witness_permanent"] = s.witness->permanent;
            }
            tj["suspension"] = std::move(sj);
        }
        tasks.push_back(std::move(tj));
    }
    j["tasks"] = std::move(tasks);

    if (!report.chains.empty())
    {
        OrderedJson chains = OrderedJson::array();
        for (const auto &c : report.chains)
        {
            OrderedJson cj = OrderedJson::object();
            cj["id"] = c.id;
            cj["semantics"] = tdg::to_string(c.semantics);
            cj["tasks"] = c.tasks;
            cj["observed"] = c.observed;
            cj["deadline"] = c.has_deadline ? OrderedJson(c.deadline) : OrderedJson(nullptr);
            cj["bcrt"] = c.observed ? to_ordered_json(c.bcrt) : OrderedJson(nullptr);
            cj["wcrt"] = c.observed ? to_ordered_json(c.wcrt) : OrderedJson(nullptr);
            cj["wcrt_infinite"] = c.observed && c.wcrt.infinite;
            cj["wcrt_lb"] = (c.observed && report.wcrt_lb_valid) ? to_ordered_json(c.wcrt_lb) : OrderedJson(nullptr);
            cj["wcrt_exact"] = c.wcrt_exact;
            cj["verdict"] =
                c.has_deadline ? OrderedJson(verify::deadline_verdict_to_string(c.verdict)) : OrderedJson(nullptr);
            cj["non_completion_certified"] = c.non_completion_certified;
            cj["completed_wcrt_lb"] = (c.observed && report.wcrt_lb_valid && c.has_completed_wcrt_lb)
                                          ? to_ordered_json(c.completed_wcrt_lb)
                                          : OrderedJson(nullptr);
            cj["completed_wcrt_ub"] =
                (c.observed && c.has_completed_wcrt_ub) ? to_ordered_json(c.completed_wcrt_ub) : OrderedJson(nullptr);
            chains.push_back(std::move(cj));
        }
        j["chains"] = std::move(chains);
    }

    if (!report.channels.empty())
    {
        OrderedJson chs = OrderedJson::array();
        for (const auto &ch : report.channels)
        {
            chs.push_back(to_ordered_json(ch));
        }
        j["channels"] = std::move(chs);
    }
    return j;
}

OrderedJson build_wcet_json(const tdg::Graph &graph)
{
    OrderedJson wcet = OrderedJson::object();
    if (!graph.platform.time_unit.empty())
    {
        wcet["time_unit"] = graph.platform.time_unit;
    }
    OrderedJson tasks = OrderedJson::array();

    bool all_certified = true;
    std::size_t task_id = 0;
    for (const tdg::TaskSpec *task : graph.tasks())
    {
        const auto [wcet_lo, wcet_hi] = graph.effective_bcet_wcet_for_core(*task, task->core);
        const std::string kind = task->wcet.kind.empty() ? std::string("model") : task->wcet.kind;
        all_certified = all_certified && kind == "certified";
        tasks.push_back(OrderedJson{
            {"id", task_id++},
            {"name", task->id},
            {"wcet", wcet_hi},
            {"interval", OrderedJson::array({wcet_lo, wcet_hi})},
            {"segments", graph.effective_compute_segment_count(*task, task->core)},
            {"wcet_kind", kind},
            {"wcet_method", task->wcet.method},
            {"wcet_artifact", task->wcet.artifact},
        });
    }
    wcet["tasks"] = std::move(tasks);
    wcet["all_certified"] = all_certified;
    return wcet;
}

OrderedJson build_allocation_json(const verify::AllocationReport &report)
{
    OrderedJson json = OrderedJson::object();

    OrderedJson search = OrderedJson::object();
    search["strategy"] = strategy_name(report.strategy);
    search["complete"] = report.complete;
    search["domain_size"] = report.domain_size;
    search["evaluated"] = report.evaluated;
    search["feasible_count"] = report.feasible_count;
    search["truncated"] = report.truncated;
    search["pareto_truncated"] = report.pareto_truncated;
    search["utilization_complete"] = report.utilization_complete;
    search["objective"] = objective_name(report.objective);
    search["task_count"] = report.task_names.size();
    search["reason"] = report.reason;
    json["search"] = std::move(search);

    OrderedJson kinds = OrderedJson::array();
    for (const auto &[task, kind] : report.wcet_kinds)
    {
        kinds.push_back(OrderedJson{{"task", task}, {"kind", kind}});
    }
    json["timing_model"] = OrderedJson{
        {"all_certified", report.all_wcet_certified},
        {"kinds", std::move(kinds)},
    };

    json["assignment"] =
        report.best.has_value() ? assignment_to_json(report.best->assignment) : OrderedJson::array();
    json["best"] = report.best.has_value() ? candidate_to_json(report.best.value()) : OrderedJson(nullptr);

    OrderedJson pareto = OrderedJson::array();
    for (const auto &candidate : report.pareto)
    {
        pareto.push_back(candidate_to_json(candidate));
    }
    json["pareto"] = std::move(pareto);
    return json;
}

OrderedJson build_check_diagnostics_result_json(const tdg::Graph &graph)
{
    OrderedJson pending = OrderedJson::array();
    for (const tdg::PendingMeasurement &item : tdg::collect_pending_measurements(graph))
    {
        pending.push_back(OrderedJson{
            {"task", item.task},
            {"expected_segments", item.expected_segments},
            {"locks", item.locks},
            {"wcet_method", item.wcet_method},
            {"wcet_artifact", item.wcet_artifact},
        });
    }
    return OrderedJson{{"pending_measurements", std::move(pending)}};
}

OrderedJson build_inspect_diagnostics_result_json(std::string_view description)
{
    return OrderedJson{{"description", description}};
}

OrderedJson build_explain_diagnostics_result_json(std::span<const DiagnosticCodeInfo> codes)
{
    OrderedJson array = OrderedJson::array();
    for (const DiagnosticCodeInfo &info : codes)
    {
        array.push_back(OrderedJson{
            {"code", info.code},
            {"category", info.category},
            {"severity", info.severity},
            {"stage", info.stage},
            {"trigger", info.trigger},
            {"subject", info.subject},
            {"fix", info.fix},
            {"group", info.group},
        });
    }
    return OrderedJson{{"codes", std::move(array)}};
}

OrderedJson build_allocation_diagnostics_result_json(const verify::AllocationReport &report)
{
    return OrderedJson{{"allocation", build_allocation_json(report)}};
}

OrderedJson build_skipped_analysis_diagnostics_result_json(const tdg::Graph &graph)
{
    OrderedJson analysis = OrderedJson::object();
    analysis["analyzed"] = false;
    analysis["tasks"] = graph.tasks().size();
    analysis["edges"] = graph.edges.size();
    return OrderedJson{{"analysis", std::move(analysis)}};
}

OrderedJson build_analysis_diagnostics_result_json(const verify::AnalysisWorkflowResult &result)
{
    if (!result.report.has_value())
    {
        OrderedJson analysis = OrderedJson::object();
        analysis["analyzed"] = false;
        analysis["net_places"] = result.system.net.num_places();
        analysis["net_transitions"] = result.system.net.num_transitions();
        analysis["lowering_ms"] = static_cast<double>(result.lowering_ms);
        return OrderedJson{{"analysis", std::move(analysis)}};
    }
    const verify::MetricsReport &report = *result.report;
    const bool deadlock = !report.deadlock_states.empty();

    std::vector<std::string> local_deadlocks;
    OrderedJson deadline_misses = OrderedJson::array();
    OrderedJson non_completions = OrderedJson::array();
    OrderedJson jitter_violations = OrderedJson::array();
    OrderedJson suspension_violations = OrderedJson::array();
    OrderedJson task_results = OrderedJson::array();
    OrderedJson chain_results = OrderedJson::array();

    for (const auto &task : report.tasks)
    {
        if (task.local_deadlock)
        {
            local_deadlocks.push_back(task.name);
        }
        if (task.non_completion_certified)
        {
            non_completions.push_back(OrderedJson{{"task", task.name}});
        }
        if (!task.observed)
        {
            if (!report.response_task.empty())
            {
                task_results.push_back(OrderedJson{{"task", task.name},
                                                   {"observed", false},
                                                   {"wcrt", nullptr},
                                                   {"wcrt_infinite", false},
                                                   {"wcrt_exact", false}});
            }
            continue;
        }

        OrderedJson entry = OrderedJson::object();
        entry["task"] = task.name;
        if (task.is_isr)
        {
            entry["is_isr"] = true;
            entry["irq_priority"] = task.irq_priority;
        }
        entry["wcrt"] = to_ordered_json(task.wcrt);
        entry["wcrt_infinite"] = task.wcrt.infinite;
        if (report.wcrt_lb_valid && !task.wcrt_lb.infinite)
        {
            entry["wcrt_lb"] = task.wcrt_lb.value;
        }
        entry["wcrt_exact"] = task.wcrt_exact;
        entry["wcrt_evidence"] = task.wcrt_evidence;
        if (!task.undecided_reason.empty())
        {
            entry["undecided_reason"] = task.undecided_reason;
        }
        entry["non_completion_certified"] = task.non_completion_certified;
        entry["completed_wcrt_lb"] = (report.wcrt_lb_valid && task.has_completed_wcrt_lb)
                                         ? to_ordered_json(task.completed_wcrt_lb)
                                         : OrderedJson(nullptr);
        entry["completed_wcrt_ub"] =
            task.has_completed_wcrt_ub ? to_ordered_json(task.completed_wcrt_ub) : OrderedJson(nullptr);
        if (task.non_completion_certificate.has_value())
        {
            entry["non_completion_certificate"] = to_ordered_json(*task.non_completion_certificate);
        }
        if (task.wcrt_capped)
        {
            entry["wcrt_capped"] = true;
        }
        if (task.worst_spin_wait.infinite || task.worst_spin_wait.value > 0)
        {
            entry["worst_spin_wait"] = to_ordered_json(task.worst_spin_wait);
        }
        if (task.has_deadline)
        {
            entry["deadline"] = task.deadline;
            entry["verdict"] = verify::deadline_verdict_to_string(task.verdict);
            entry["slack"] = to_ordered_json(task.slack);
        }
        if (task.has_max_response_jitter)
        {
            entry["max_response_jitter"] = task.max_response_jitter;
            entry["jitter"] = to_ordered_json(task.jitter);
            entry["jitter_verdict"] = verify::deadline_verdict_to_string(task.jitter_verdict);
        }
        if (report.response_task.empty() && !task.worst_case_path.empty() &&
            (!task.has_deadline || task.wcrt_capped || task.verdict == verify::DeadlineVerdict::Misses))
        {
            entry["witness"] = task.worst_case_path;
        }
        if (task.suspension.evaluated)
        {
            OrderedJson sj = OrderedJson::object();
            sj["verdict"] = verify::suspension_verdict_to_string(task.suspension.verdict);
            sj["verdict_reason"] = task.suspension.verdict_reason;
            sj["threshold"] =
                task.suspension.has_threshold ? finite_double_or_null(task.suspension.threshold) : OrderedJson(nullptr);
            sj["max_continuous_ub"] = task.suspension.max_continuous_ub_infinite
                                          ? OrderedJson("inf")
                                          : (task.suspension.has_max_continuous_ub
                                                 ? finite_double_or_null(task.suspension.max_continuous_ub)
                                                 : OrderedJson(nullptr));
            sj["max_continuous_lb"] = task.suspension.has_max_continuous_lb
                                          ? finite_double_or_null(task.suspension.max_continuous_lb)
                                          : OrderedJson(nullptr);
            sj["attainment"] = task.suspension.attainment;
            sj["lp_queries_used"] = task.suspension.lp_queries_used;
            sj["prefix_verified"] = task.suspension.prefix_verified;
            sj["raw_vs_merged_discrepancy"] = task.suspension.raw_vs_merged_discrepancy;
            entry["suspension"] = std::move(sj);
        }
        task_results.push_back(std::move(entry));

        if (task.has_deadline && task.verdict == verify::DeadlineVerdict::Misses)
        {
            OrderedJson miss = OrderedJson::object();
            miss["task"] = task.name;
            miss["deadline"] = task.deadline;
            if (report.wcrt_lb_valid && !task.wcrt_lb.infinite)
            {
                miss["wcrt_lb"] = task.wcrt_lb.value;
            }
            if (task.wcrt_capped)
            {
                miss["wcrt_capped"] = true;
            }
            if (report.response_task.empty() && !task.worst_case_path.empty())
            {
                miss["witness"] = task.worst_case_path;
            }
            deadline_misses.push_back(std::move(miss));
        }
        if (task.has_max_response_jitter && task.jitter_verdict == verify::DeadlineVerdict::Misses)
        {
            jitter_violations.push_back(OrderedJson{
                {"task", task.name},
                {"max_response_jitter", task.max_response_jitter},
                {"jitter", to_ordered_json(task.jitter)},
            });
        }
        if (task.suspension.evaluated && task.suspension.has_threshold &&
            task.suspension.verdict == verify::SuspensionVerdict::Violated)
        {
            suspension_violations.push_back(OrderedJson{
                {"task", task.name},
                {"max_suspension", finite_double_or_null(task.suspension.threshold)},
                {"max_continuous_lb", task.suspension.has_max_continuous_lb
                                          ? finite_double_or_null(task.suspension.max_continuous_lb)
                                          : OrderedJson(nullptr)},
            });
        }
    }

    for (const auto &chain : report.chains)
    {
        if (chain.non_completion_certified)
        {
            non_completions.push_back(OrderedJson{{"chain", chain.id}});
        }
        OrderedJson centry = OrderedJson::object();
        centry["id"] = chain.id;
        centry["semantics"] = tdg::to_string(chain.semantics);
        centry["tasks"] = chain.tasks;
        centry["observed"] = chain.observed;
        if (chain.observed)
        {
            centry["wcrt"] = to_ordered_json(chain.wcrt);
            centry["wcrt_infinite"] = chain.wcrt.infinite;
            if (report.wcrt_lb_valid && !chain.wcrt_lb.infinite)
            {
                centry["wcrt_lb"] = chain.wcrt_lb.value;
            }
            centry["wcrt_exact"] = chain.wcrt_exact;
            centry["wcrt_evidence"] = chain.wcrt_evidence;
            if (!chain.undecided_reason.empty())
            {
                centry["undecided_reason"] = chain.undecided_reason;
            }
            centry["non_completion_certified"] = chain.non_completion_certified;
            centry["completed_wcrt_lb"] = (report.wcrt_lb_valid && chain.has_completed_wcrt_lb)
                                              ? to_ordered_json(chain.completed_wcrt_lb)
                                              : OrderedJson(nullptr);
            centry["completed_wcrt_ub"] =
                chain.has_completed_wcrt_ub ? to_ordered_json(chain.completed_wcrt_ub) : OrderedJson(nullptr);
            if (chain.non_completion_certificate.has_value())
            {
                centry["non_completion_certificate"] = to_ordered_json(*chain.non_completion_certificate);
            }
            centry["bcrt"] = to_ordered_json(chain.bcrt);
            centry["jitter"] = to_ordered_json(chain.jitter);
            if (chain.has_deadline)
            {
                centry["deadline"] = chain.deadline;
                centry["verdict"] = verify::deadline_verdict_to_string(chain.verdict);
                centry["slack"] = to_ordered_json(chain.slack);
            }
            if (!chain.worst_case_path.empty())
            {
                centry["witness"] = chain.worst_case_path;
            }
        }
        chain_results.push_back(std::move(centry));

        if (chain.observed && chain.has_deadline && chain.verdict == verify::DeadlineVerdict::Misses)
        {
            OrderedJson miss = OrderedJson::object();
            miss["chain"] = chain.id;
            miss["deadline"] = chain.deadline;
            if (report.wcrt_lb_valid && !chain.wcrt_lb.infinite)
            {
                miss["wcrt_lb"] = chain.wcrt_lb.value;
            }
            if (!chain.worst_case_path.empty())
            {
                miss["witness"] = chain.worst_case_path;
            }
            deadline_misses.push_back(std::move(miss));
        }
    }

    OrderedJson channel_results = OrderedJson::array();
    OrderedJson channel_overflows = OrderedJson::array();
    for (const auto &ch : report.channels)
    {
        channel_results.push_back(to_ordered_json(ch));
        if (ch.overflow)
        {
            channel_overflows.push_back(
                OrderedJson{{"source", ch.source}, {"target", ch.target}, {"buffer_size", ch.buffer_size}});
        }
    }

    const std::string counterexample_kind = classify_counterexample(report);
    const bool truncated = is_workflow_truncated(result);

    OrderedJson analysis = OrderedJson::object();
    if (report.periodic_certification)
    {
        analysis["periodic_noncompletion"] = build_periodic_noncompletion_json(report);
    }
    if (!report.response_task.empty())
    {
        analysis["scope"] = OrderedJson{{"kind", report.response_kind}, {"task", report.response_task}};
        if (report.response_kind == "response-dominance")
        {
            analysis["response_dominated"] = report.response_dominated;
        }
    }
    analysis["exact"] = report.exact;
    analysis["wcrt_exact"] = report.wcrt_exact;
    analysis["truncated"] = truncated;
    analysis["max_states"] = result.max_states;
    analysis["max_states_truncated"] = result.max_states_truncated;
    analysis["horizon_truncated"] = result.horizon_truncated || report.horizon.truncated;
    if (!result.budget_reason.empty())
    {
        analysis["budget_reason"] = result.budget_reason;
    }
    analysis["deadlock_analysis_certified"] = report.deadlock_analysis_certified;
    analysis["states"] = report.states;
    analysis["transitions"] = report.transitions;
    analysis["peak_clock_dim"] = report.peak_clock_dim;
    analysis["peak_memory_kb"] = report.peak_memory_kb;
    analysis["lowering_ms"] = normalize_double(report.lowering_ms);
    analysis["exploration_ms"] = normalize_double(report.exploration_ms);
    analysis["metrics_ms"] = normalize_double(report.metrics_ms);
    analysis["suspension_clocks_projected"] = report.suspension_clocks_projected;
    analysis["peak_projected_suspension_dims"] = report.peak_projected_suspension_dims;
    analysis["peak_kept_suspension_dims"] = report.peak_kept_suspension_dims;
    analysis["states_with_projected_suspension"] = report.states_with_projected_suspension;
    analysis["recovery_cost"] = report.recovery_cost;
    if (!report.time_unit.empty())
    {
        analysis["time_unit"] = report.time_unit;
    }
    analysis["deadlock"] = report.response_task.empty() ? OrderedJson(deadlock) : OrderedJson(nullptr);
    analysis["deadlock_states"] =
        report.response_task.empty() ? OrderedJson(report.deadlock_states.size()) : OrderedJson(nullptr);
    const bool schedulability_known = report.schedulability != verify::Schedulability::Unknown;
    analysis["schedulable"] = schedulability_known ? OrderedJson(report.schedulable) : OrderedJson(nullptr);
    analysis["schedulability"] = verify::schedulability_to_string(report.schedulability);
    analysis["local_deadlocks"] = report.response_task.empty() ? OrderedJson(local_deadlocks) : OrderedJson(nullptr);
    analysis["deadline_misses"] = std::move(deadline_misses);
    if (!non_completions.empty())
    {
        analysis["non_completions"] = std::move(non_completions);
    }
    if (!jitter_violations.empty())
    {
        analysis["jitter_violations"] = std::move(jitter_violations);
    }
    if (!suspension_violations.empty())
    {
        analysis["suspension_violations"] = std::move(suspension_violations);
    }
    analysis["tasks"] = std::move(task_results);
    if (!chain_results.empty())
    {
        analysis["chains"] = std::move(chain_results);
    }
    if (!channel_results.empty())
    {
        analysis["channels"] = std::move(channel_results);
    }
    if (!channel_overflows.empty())
    {
        analysis["channel_overflows"] = std::move(channel_overflows);
    }
    analysis["counterexample"] =
        counterexample_kind.empty() ? OrderedJson(nullptr) : OrderedJson(counterexample_kind);
    return OrderedJson{{"analysis", std::move(analysis)}};
}

OrderedJson build_diagnostics_envelope_json(const Diagnostics &diagnostics)
{
    OrderedJson diag_obj = to_ordered_json(diagnostics);
    OrderedJson root = OrderedJson::object();
    root["protocol"] = kDiagnosticsProtocol;
    root["version"] = kDiagnosticsVersion;
    root["ok"] = diag_obj["ok"];
    root["exit_code"] = diag_obj["exit_code"];
    root["truncated_diagnostics"] = diag_obj["truncated"];
    root["summary"] = std::move(diag_obj["summary"]);
    root["diagnostics"] = std::move(diag_obj["entries"]);
    if (diagnostics.result_json().has_value())
    {
        root["result"] = OrderedJson::parse(*diagnostics.result_json());
    }
    return root;
}

namespace detail
{

nlohmann::json ordered_to_unordered(const OrderedJson &src)
{
    if (src.is_object())
    {
        nlohmann::json dst = nlohmann::json::object();
        for (auto it = src.begin(); it != src.end(); ++it)
        {
            dst[it.key()] = ordered_to_unordered(it.value());
        }
        return dst;
    }
    if (src.is_array())
    {
        nlohmann::json dst = nlohmann::json::array();
        for (const auto &elem : src)
        {
            dst.push_back(ordered_to_unordered(elem));
        }
        return dst;
    }
    if (src.is_null())
    {
        return nullptr;
    }
    if (src.is_boolean())
    {
        return src.get<bool>();
    }
    if (src.is_number_integer())
    {
        return src.get<std::int64_t>();
    }
    if (src.is_number_unsigned())
    {
        return src.get<std::uint64_t>();
    }
    if (src.is_number_float())
    {
        return src.get<double>();
    }
    if (src.is_string())
    {
        return src.get<std::string>();
    }
    return nullptr;
}

} // namespace detail

} // namespace ptpn::io

// ---------------------------------------------------------------------------
// Standard nlohmann ADL hooks
// ---------------------------------------------------------------------------

namespace ptpn
{

void to_json(nlohmann::ordered_json &j, const Diagnostic &diagnostic)
{
    j = io::to_ordered_json(diagnostic);
}

void to_json(nlohmann::json &j, const Diagnostic &diagnostic)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(diagnostic));
}

void to_json(nlohmann::ordered_json &j, const Diagnostics &diagnostics)
{
    j = io::to_ordered_json(diagnostics);
}

void to_json(nlohmann::json &j, const Diagnostics &diagnostics)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(diagnostics));
}

} // namespace ptpn

namespace ptpn::verify
{

void to_json(nlohmann::ordered_json &j, const TimeValue &value)
{
    j = io::to_ordered_json(value);
}

void to_json(nlohmann::json &j, const TimeValue &value)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(value));
}

void to_json(nlohmann::ordered_json &j, const WitnessStep &step)
{
    j = io::to_ordered_json(step);
}

void to_json(nlohmann::json &j, const WitnessStep &step)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(step));
}

void to_json(nlohmann::ordered_json &j, const NonCompletionStep &step)
{
    j = io::to_ordered_json(step);
}

void to_json(nlohmann::json &j, const NonCompletionStep &step)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(step));
}

void to_json(nlohmann::ordered_json &j, const NonCompletionCertificate &cert)
{
    j = io::to_ordered_json(cert);
}

void to_json(nlohmann::json &j, const NonCompletionCertificate &cert)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(cert));
}

void to_json(nlohmann::ordered_json &j, const TaskMetrics::PeriodicStep &step)
{
    j = io::to_ordered_json(step);
}

void to_json(nlohmann::json &j, const TaskMetrics::PeriodicStep &step)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(step));
}

void to_json(nlohmann::ordered_json &j, const TaskMetrics::PeriodicCertificate &cert)
{
    j = io::to_ordered_json(cert);
}

void to_json(nlohmann::json &j, const TaskMetrics::PeriodicCertificate &cert)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(cert));
}

void to_json(nlohmann::ordered_json &j, const SuspensionEpisodeWitness &witness)
{
    j = io::to_ordered_json(witness);
}

void to_json(nlohmann::json &j, const SuspensionEpisodeWitness &witness)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(witness));
}

void to_json(nlohmann::ordered_json &j, const SuspensionMetrics &susp)
{
    j = io::to_ordered_json(susp);
}

void to_json(nlohmann::json &j, const SuspensionMetrics &susp)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(susp));
}

void to_json(nlohmann::ordered_json &j, const WitnessDecompositionEvent &event)
{
    j = io::to_ordered_json(event);
}

void to_json(nlohmann::json &j, const WitnessDecompositionEvent &event)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(event));
}

void to_json(nlohmann::ordered_json &j, const WitnessDecomposition &decomp)
{
    j = io::to_ordered_json(decomp);
}

void to_json(nlohmann::json &j, const WitnessDecomposition &decomp)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(decomp));
}

void to_json(nlohmann::ordered_json &j, const LockMetrics &lock)
{
    j = io::to_ordered_json(lock);
}

void to_json(nlohmann::json &j, const LockMetrics &lock)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(lock));
}

void to_json(nlohmann::ordered_json &j, const CoreMetrics &core)
{
    j = io::to_ordered_json(core);
}

void to_json(nlohmann::json &j, const CoreMetrics &core)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(core));
}

void to_json(nlohmann::ordered_json &j, const ChannelMetrics &channel)
{
    j = io::to_ordered_json(channel);
}

void to_json(nlohmann::json &j, const ChannelMetrics &channel)
{
    j = io::detail::ordered_to_unordered(io::to_ordered_json(channel));
}

void to_json(nlohmann::ordered_json &j, const MetricsReport &report)
{
    j = io::build_static_analysis_report_json(report);
}

void to_json(nlohmann::json &j, const MetricsReport &report)
{
    j = io::detail::ordered_to_unordered(io::build_static_analysis_report_json(report));
}

void to_json(nlohmann::ordered_json &j, const AllocationReport &report)
{
    j = io::build_allocation_json(report);
}

void to_json(nlohmann::json &j, const AllocationReport &report)
{
    j = io::detail::ordered_to_unordered(io::build_allocation_json(report));
}

void to_json(nlohmann::ordered_json &j, const AnalysisWorkflowResult &result)
{
    j = io::build_static_analysis_report_json(result);
}

void to_json(nlohmann::json &j, const AnalysisWorkflowResult &result)
{
    j = io::detail::ordered_to_unordered(io::build_static_analysis_report_json(result));
}

} // namespace ptpn::verify
