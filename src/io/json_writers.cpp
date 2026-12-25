#include "io/json_writers.h"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/platform.h"
#include "lower/policy_priorities.h"
#include "model/tdg/policy.h"

namespace ptpn::io
{

namespace
{

std::string json_escape(const std::string &value)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string escaped;
    escaped.reserve(value.size());
    for (unsigned char ch : value)
    {
        switch (ch)
        {
        case '"':
            escaped += "\\\"";
            break;
        case '\\':
            escaped += "\\\\";
            break;
        case '\b':
            escaped += "\\b";
            break;
        case '\f':
            escaped += "\\f";
            break;
        case '\n':
            escaped += "\\n";
            break;
        case '\r':
            escaped += "\\r";
            break;
        case '\t':
            escaped += "\\t";
            break;
        default:
            if (ch < 0x20)
            {
                escaped += "\\u00";
                escaped += kHex[ch >> 4];
                escaped += kHex[ch & 0x0f];
            }
            else
            {
                escaped += static_cast<char>(ch);
            }
            break;
        }
    }
    return escaped;
}

std::string time_json(const verify::TimeValue &t)
{
    return t.infinite ? std::string("null") : std::to_string(t.value);
}

const char *strategy_name(verify::AllocationStrategy strategy)
{
    return strategy == verify::AllocationStrategy::Exhaustive ? "exhaustive" : "heuristic";
}

const char *objective_name(verify::AllocationObjective objective)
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

nlohmann::json assignment_to_json(const std::vector<std::pair<std::string, int>> &assignment)
{
    nlohmann::json array = nlohmann::json::array();
    for (const auto &[task, core] : assignment)
    {
        array.push_back({{"task", task}, {"core", core}});
    }
    return array;
}

nlohmann::json candidate_to_json(const verify::CandidateSummary &candidate)
{
    nlohmann::json json;
    json["assignment"] = assignment_to_json(candidate.assignment);
    json["feasible"] = candidate.feasible;
    json["analysis_exact"] = candidate.analysis_exact;
    json["utilization_complete"] = candidate.utilization_complete;
    json["max_wcrt_infinite"] = candidate.max_wcrt_infinite;
    json["max_wcrt"] = candidate.max_wcrt_infinite ? nlohmann::json(nullptr) : nlohmann::json(candidate.max_wcrt);
    json["max_utilization"] = candidate.max_utilization;
    json["max_core_load"] = candidate.max_core_load;
    json["states"] = candidate.states;
    json["deadlock_states"] = candidate.deadlock_states;
    json["deadline_misses"] = candidate.deadline_misses;
    return json;
}

nlohmann::json allocation_report_to_json_obj(const verify::AllocationReport &report)
{
    nlohmann::json json;

    nlohmann::json search;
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

    nlohmann::json kinds = nlohmann::json::array();
    for (const auto &[task, kind] : report.wcet_kinds)
    {
        kinds.push_back({{"task", task}, {"kind", kind}});
    }
    json["timing_model"] = {
        {"all_certified", report.all_wcet_certified},
        {"kinds", std::move(kinds)},
    };

    json["assignment"] =
        report.best.has_value() ? assignment_to_json(report.best->assignment) : nlohmann::json::array();
    json["best"] = report.best.has_value() ? candidate_to_json(report.best.value()) : nlohmann::json(nullptr);

    nlohmann::json pareto = nlohmann::json::array();
    for (const auto &candidate : report.pareto)
    {
        pareto.push_back(candidate_to_json(candidate));
    }
    json["pareto"] = std::move(pareto);
    return json;
}

std::string join_strings(const std::vector<std::string> &values, std::string_view separator)
{
    std::string out;
    for (const std::string &value : values)
    {
        if (!out.empty())
        {
            out += separator;
        }
        out += value;
    }
    return out;
}

std::string describe_segments(const tdg::Graph &graph, const tdg::TaskSpec &task)
{
    std::ostringstream out;
    if (task.uses_explicit_segments())
    {
        const auto segs = graph.effective_segments_for_core(task, task.core);
        for (std::size_t i = 0; i < segs.size(); ++i)
        {
            if (i > 0)
            {
                out << " | ";
            }
            const tdg::TaskSegment &step = segs[i];
            switch (step.kind)
            {
            case tdg::SegmentKind::Compute:
                out << "compute [" << step.min << ", " << step.max << "]";
                if (step.disable_irq)
                {
                    out << " (disable_irq)";
                }
                break;
            case tdg::SegmentKind::Suspend:
                out << "suspend [" << step.min << ", " << step.max << "]";
                break;
            case tdg::SegmentKind::Acquire:
                out << "acquire " << step.lock;
                break;
            case tdg::SegmentKind::Release:
                out << "release " << step.lock;
                break;
            case tdg::SegmentKind::Unknown:
            default:
                out << "unknown";
                break;
            }
        }
        return out.str();
    }
    const auto eff_time = graph.effective_time_for_core(task, task.core);
    const std::size_t locks = task.locks.size();
    for (std::size_t i = 0; i < eff_time.size(); ++i)
    {
        if (i > 0)
        {
            out << " | ";
        }
        if (locks > 0 && i % 2 == 1 && (i - 1) / 2 < locks)
        {
            out << task.locks[(i - 1) / 2] << " critical section ";
        }
        else if (locks > 0 && i > 0 && i == 2 * locks)
        {
            out << "post-critical ";
        }
        else if (locks > 0 && i % 2 == 0 && i > 0)
        {
            out << "between locks ";
        }
        else if (locks > 0)
        {
            out << "pre-critical ";
        }
        out << "[" << eff_time[i].min << ", " << eff_time[i].max << "]";
        if (eff_time[i].disable_irq)
        {
            out << " (disable_irq)";
        }
    }
    return out.str();
}

bool is_sync_node_id(const tdg::Graph &graph, std::string_view id)
{
    const tdg::Node *node = graph.find_node(id);
    return node != nullptr && tdg::is_fork_or_join(*node);
}

bool is_fork_node_id(const tdg::Graph &graph, std::string_view id)
{
    const tdg::Node *node = graph.find_node(id);
    if (node == nullptr)
    {
        return false;
    }
    const auto *sync = tdg::as_sync(*node);
    return sync != nullptr && sync->kind == tdg::SyncNodeSpec::Kind::Fork;
}

struct SyncNodeLinks
{
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
};

SyncNodeLinks sync_node_links(const tdg::Graph &graph, std::string_view node_id)
{
    SyncNodeLinks links;
    for (const tdg::EdgeSpec &edge : graph.edges)
    {
        if (edge.target == node_id && !is_sync_node_id(graph, edge.source))
        {
            links.inputs.push_back(edge.source);
        }
        if (edge.source == node_id && !is_sync_node_id(graph, edge.target))
        {
            links.outputs.push_back(edge.target);
        }
    }
    return links;
}

} // namespace

std::string format_periodic_noncompletion_json(const verify::MetricsReport &report)
{
    std::ostringstream out;
    const auto ids = [&](const std::vector<std::size_t> &active) {
        out << '[';
        for (std::size_t i = 0; i < active.size(); ++i)
        {
            if (i != 0)
            {
                out << ',';
            }
            out << active[i];
        }
        out << ']';
    };
    const auto steps = [&](const std::vector<verify::TaskMetrics::PeriodicStep> &trace) {
        out << '[';
        for (std::size_t i = 0; i < trace.size(); ++i)
        {
            if (i != 0)
            {
                out << ',';
            }
            const auto &step = trace[i];
            out << "{\"transition_id\":" << step.transition_id << ",\"transition\":\"" << json_escape(step.transition)
                << "\",\"delay\":" << step.delay << ",\"active_after\":";
            ids(step.active_after);
            out << '}';
        }
        out << ']';
    };
    out << '{';
    for (std::size_t i = 0; i < report.tasks.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        const verify::TaskMetrics &task = report.tasks[i];
        out << '"' << json_escape(task.name) << "\":{\"status\":\"";
        if (const auto &certificate = task.periodic_certificate)
        {
            out << "certified\",\"cycle_duration\":" << certificate->cycle_duration << ",\"initial_active\":";
            ids(certificate->initial_active);
            out << ",\"prefix\":";
            steps(certificate->prefix);
            out << ",\"cycle\":";
            steps(certificate->cycle);
        }
        else
        {
            out << "unknown\"";
        }
        out << '}';
    }
    out << '}';
    return out.str();
}

nlohmann::json non_completion_certificate_to_json(const verify::NonCompletionCertificate &cert)
{
    auto steps_json = [](const std::vector<verify::NonCompletionStep> &steps) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto &step : steps)
        {
            arr.push_back(
                {{"transition_id", step.transition_id}, {"transition", step.transition}, {"delay", step.delay}});
        }
        return arr;
    };
    return nlohmann::json{{"initial_state", cert.initial_state},
                          {"cycle_duration", cert.cycle_duration},
                          {"prefix", steps_json(cert.prefix)},
                          {"cycle", steps_json(cert.cycle)}};
}

std::string format_metrics_json(const verify::MetricsReport &report)
{
    std::ostringstream out;
    if (!report.response_task.empty())
    {
        const verify::TaskMetrics &task = report.tasks.front();
        out << "{\n  \"scope\": {\"kind\": \"" << json_escape(report.response_kind) << "\", \"task\": \""
            << json_escape(report.response_task) << "\"},\n";
        if (report.response_kind == "response-dominance")
        {
            out << "  \"response_dominated\": " << report.response_dominated << ",\n";
        }
        out << "  \"states\": " << report.states << ",\n";
        out << "  \"transitions\": " << report.transitions << ",\n";
        out << "  \"truncated\": " << (report.truncated ? "true" : "false") << ",\n";
        out << "  \"schedulable\": null,\n  \"deadlock\": null,\n";
        out << "  \"tasks\": [{\n    \"name\": \"" << json_escape(task.name) << "\",\n";
        out << "    \"wcrt\": " << (task.observed ? time_json(task.wcrt) : "null") << ",\n";
        out << "    \"wcrt_lb\": " << (task.observed && report.wcrt_lb_valid ? time_json(task.wcrt_lb) : "null")
            << ",\n";
        out << "    \"wcrt_exact\": " << (task.wcrt_exact ? "true" : "false") << ",\n";
        out << "    \"wcrt_capped\": " << (task.wcrt_capped ? "true" : "false") << ",\n";
        out << "    \"deadline\": " << (task.has_deadline ? std::to_string(task.deadline) : "null")
            << ",\n    \"verdict\": \"" << verify::deadline_verdict_to_string(task.verdict) << "\"\n";
        out << "  }]\n}\n";
        return out.str();
    }

    out << "{\n";
    if (report.periodic_certification)
    {
        out << "  \"periodic_noncompletion\": " << format_periodic_noncompletion_json(report) << ",\n";
    }
    out << "  \"exact\": " << (report.exact ? "true" : "false") << ",\n";
    out << "  \"wcrt_lb_valid\": " << (report.wcrt_lb_valid ? "true" : "false") << ",\n";
    out << "  \"wcrt_exact\": " << (report.wcrt_exact ? "true" : "false") << ",\n";
    out << "  \"truncated\": " << (report.truncated ? "true" : "false") << ",\n";
    out << "  \"states\": " << report.states << ",\n";
    out << "  \"transitions\": " << report.transitions << ",\n";
    out << "  \"peak_clock_dim\": " << report.peak_clock_dim << ",\n";
    out << "  \"peak_memory_kb\": " << report.peak_memory_kb << ",\n";
    out << "  \"lowering_ms\": " << report.lowering_ms << ",\n";
    out << "  \"exploration_ms\": " << report.exploration_ms << ",\n";
    out << "  \"metrics_ms\": " << report.metrics_ms << ",\n";
    out << "  \"suspension_clocks_projected\": " << (report.suspension_clocks_projected ? "true" : "false") << ",\n";
    out << "  \"peak_projected_suspension_dims\": " << report.peak_projected_suspension_dims << ",\n";
    out << "  \"peak_kept_suspension_dims\": " << report.peak_kept_suspension_dims << ",\n";
    out << "  \"states_with_projected_suspension\": " << report.states_with_projected_suspension << ",\n";
    out << "  \"recovery_cost\": " << report.recovery_cost << ",\n";
    if (!report.time_unit.empty())
    {
        out << "  \"time_unit\": \"" << json_escape(report.time_unit) << "\",\n";
    }
    out << "  \"bounded\": " << (report.bounded ? "true" : "false") << ",\n";
    out << "  \"schedulable\": ";
    if (report.schedulability == verify::Schedulability::Unknown)
    {
        out << "null";
    }
    else
    {
        out << (report.schedulable ? "true" : "false");
    }
    out << ",\n";
    out << "  \"schedulability\": \"" << verify::schedulability_to_string(report.schedulability) << "\",\n";
    out << "  \"has_steady_cycle\": " << (report.has_steady_cycle ? "true" : "false") << ",\n";
    out << "  \"recurrent_scc_size\": " << report.recurrent_scc_size << ",\n";
    out << "  \"hyperperiod\": " << report.hyperperiod << ",\n";
    if (report.horizon.enabled)
    {
        out << "  \"horizon\": {\n";
        out << "    \"bound\": " << report.horizon.bound << ",\n";
        out << "    \"truncated\": " << (report.horizon.truncated ? "true" : "false") << ",\n";
        out << "    \"pruned_states\": " << report.horizon.pruned_states << ",\n";
        out << "    \"deadlock_analysis_certified\": " << (report.deadlock_analysis_certified ? "true" : "false")
            << "\n";
        out << "  },\n";
    }

    out << "  \"deadlock_states\": [";
    for (std::size_t i = 0; i < report.deadlock_states.size(); ++i)
    {
        if (i > 0)
        {
            out << ", ";
        }
        out << report.deadlock_states[i];
    }
    out << "],\n";

    out << "  \"tasks\": [\n";
    for (std::size_t i = 0; i < report.tasks.size(); ++i)
    {
        const verify::TaskMetrics &t = report.tasks[i];
        out << "    {\n";
        out << "      \"name\": \"" << json_escape(t.name) << "\",\n";
        if (t.is_isr)
        {
            out << "      \"is_isr\": true,\n";
            out << "      \"irq_priority\": " << t.irq_priority << ",\n";
            out << "      \"maskable\": " << (t.maskable ? "true" : "false") << ",\n";
            out << "      \"nested\": " << (t.nested ? "true" : "false") << ",\n";
        }
        out << "      \"core\": " << t.core << ",\n";
        out << "      \"priority\": " << t.priority << ",\n";
        out << "      \"wcet\": " << t.wcet << ",\n";
        out << "      \"bcet\": " << t.bcet << ",\n";
        out << "      \"period\": " << t.period << ",\n";
        out << "      \"deadline\": " << t.deadline << ",\n";
        out << "      \"observed\": " << (t.observed ? "true" : "false") << ",\n";
        out << "      \"activations\": " << t.activations << ",\n";
        out << "      \"wcrt\": " << time_json(t.wcrt) << ",\n";
        out << "      \"wcrt_lb\": " << (report.wcrt_lb_valid ? time_json(t.wcrt_lb) : std::string("null")) << ",\n";
        out << "      \"wcrt_interval_tight\": " << ((report.wcrt_lb_valid && t.wcrt_interval_tight) ? "true" : "false")
            << ",\n";
        out << "      \"wcrt_exact\": " << (t.wcrt_exact ? "true" : "false") << ",\n";
        out << "      \"wcrt_capped\": " << (t.wcrt_capped ? "true" : "false") << ",\n";
        out << "      \"wcrt_evidence\": \"" << json_escape(t.wcrt_evidence) << "\",\n";
        if (!t.undecided_reason.empty())
        {
            out << "      \"undecided_reason\": \"" << json_escape(t.undecided_reason) << "\",\n";
        }
        out << "      \"non_completion_certified\": " << (t.non_completion_certified ? "true" : "false") << ",\n";
        if (t.observed)
        {
            out << "      \"completed_wcrt_lb\": "
                << ((report.wcrt_lb_valid && t.has_completed_wcrt_lb) ? time_json(t.completed_wcrt_lb)
                                                                      : std::string("null"))
                << ",\n";
            out << "      \"completed_wcrt_ub\": "
                << (t.has_completed_wcrt_ub ? time_json(t.completed_wcrt_ub) : std::string("null")) << ",\n";
        }
        if (t.non_completion_certificate.has_value())
        {
            out << "      \"non_completion_certificate\": "
                << non_completion_certificate_to_json(*t.non_completion_certificate).dump() << ",\n";
        }
        out << "      \"bcrt\": " << time_json(t.bcrt) << ",\n";
        out << "      \"jitter\": " << time_json(t.jitter) << ",\n";
        if (t.has_max_response_jitter)
        {
            out << "      \"max_response_jitter\": " << t.max_response_jitter << ",\n";
            out << "      \"jitter_verdict\": \"" << verify::deadline_verdict_to_string(t.jitter_verdict) << "\",\n";
            out << "      \"jitter_violated\": " << (t.jitter_violated ? "true" : "false") << ",\n";
        }
        out << "      \"worst_interference\": " << time_json(t.worst_interference) << ",\n";
        out << "      \"worst_blocking\": " << time_json(t.worst_blocking) << ",\n";
        out << "      \"worst_initial_wait\": " << time_json(t.worst_initial_wait) << ",\n";
        out << "      \"worst_spin_wait\": " << time_json(t.worst_spin_wait) << ",\n";
        out << "      \"max_preemptions\": " << t.max_preemptions << ",\n";
        out << "      \"max_in_flight\": " << t.max_in_flight << ",\n";
        out << "      \"slack\": " << (t.has_deadline ? time_json(t.slack) : std::string("null")) << ",\n";
        out << "      \"deadline_missed\": "
            << (report.periodic_certification && t.has_deadline && t.verdict == verify::DeadlineVerdict::Unknown
                    ? "null"
                    : (t.deadline_missed ? "true" : "false"))
            << ",\n";
        if (t.has_deadline)
        {
            out << "      \"verdict\": \"" << verify::deadline_verdict_to_string(t.verdict) << "\",\n";
        }
        if (!t.worst_case_path.empty())
        {
            out << "      \"worst_case_path\": [";
            for (std::size_t step = 0; step < t.worst_case_path.size(); ++step)
            {
                if (step > 0)
                {
                    out << ", ";
                }
                out << "\"" << json_escape(t.worst_case_path[step]) << "\"";
            }
            out << "],\n";
        }
        if (!t.worst_case_trace.empty())
        {
            out << "      \"worst_case_trace\": [";
            for (std::size_t step = 0; step < t.worst_case_trace.size(); ++step)
            {
                if (step > 0)
                {
                    out << ", ";
                }
                out << "{\"transition\": \"" << json_escape(t.worst_case_trace[step].transition)
                    << "\", \"duration\": " << t.worst_case_trace[step].duration << "}";
            }
            out << "],\n";
        }
        if (t.suspension.evaluated)
        {
            nlohmann::json susp_json;
            susp_json["evaluated"] = true;
            susp_json["has_threshold"] = t.suspension.has_threshold;
            susp_json["threshold"] = t.suspension.has_threshold ? nlohmann::json(t.suspension.threshold) : nlohmann::json(nullptr);
            susp_json["max_continuous_ub"] =
                t.suspension.max_continuous_ub_infinite
                    ? nlohmann::json("inf")
                    : (t.suspension.has_max_continuous_ub ? nlohmann::json(t.suspension.max_continuous_ub)
                                                          : nlohmann::json(nullptr));
            susp_json["max_continuous_lb"] =
                t.suspension.has_max_continuous_lb ? nlohmann::json(t.suspension.max_continuous_lb)
                                                   : nlohmann::json(nullptr);
            susp_json["attainment"] = t.suspension.attainment;
            susp_json["raw_clock_ub"] =
                t.suspension.has_raw_clock_ub ? nlohmann::json(t.suspension.raw_clock_ub) : nlohmann::json(nullptr);
            susp_json["raw_vs_merged_discrepancy"] = t.suspension.raw_vs_merged_discrepancy;
            susp_json["ongoing_violation_found"] = t.suspension.ongoing_violation_found;
            susp_json["permanent_suspension_certified"] = t.suspension.permanent_suspension_certified;
            susp_json["lp_queries_used"] = t.suspension.lp_queries_used;
            susp_json["prefix_verified"] = t.suspension.prefix_verified;
            susp_json["verdict"] = verify::suspension_verdict_to_string(t.suspension.verdict);
            susp_json["verdict_reason"] = t.suspension.verdict_reason;
            if (t.suspension.witness.has_value())
            {
                nlohmann::json wit;
                wit["ongoing"] = t.suspension.witness->ongoing;
                wit["permanent"] = t.suspension.witness->permanent;
                wit["unbounded"] = t.suspension.witness->unbounded;
                wit["duration"] = t.suspension.witness->unbounded ? nlohmann::json("inf")
                                                                  : nlohmann::json(t.suspension.witness->duration);
                wit["prior_service"] = t.suspension.witness->prior_service;
                wit["attainment"] = t.suspension.witness->attainment;
                wit["segment_transition"] = t.suspension.witness->segment_transition;
                nlohmann::json wsteps = nlohmann::json::array();
                for (const auto &ws : t.suspension.witness->steps)
                {
                    wsteps.push_back({{"transition", ws.transition}, {"duration", ws.duration}});
                }
                wit["steps"] = std::move(wsteps);
                susp_json["witness"] = std::move(wit);
            }
            out << "      \"suspension\": " << susp_json.dump() << ",\n";
        }
        if (t.wcrt_decomposition.available)
        {
            const auto &dec = t.wcrt_decomposition;
            nlohmann::json dec_json;
            dec_json["available"] = dec.available;
            dec_json["completed"] = dec.completed;
            dec_json["recovery_cost_param"] = dec.recovery_cost_param;
            dec_json["total_response"] = dec.total_response;
            dec_json["initial_queue"] = dec.initial_queue;
            dec_json["service_time"] = dec.service_time;
            dec_json["interruption_time"] = dec.interruption_time;
            dec_json["recovery_time"] = dec.recovery_time;
            dec_json["spin_wait"] = dec.spin_wait;
            dec_json["lock_wait"] = dec.lock_wait;
            dec_json["inter_segment_wait"] = dec.inter_segment_wait;
            dec_json["other_wait"] = dec.other_wait;
            dec_json["first_dispatch_time"] = dec.first_dispatch_time;
            dec_json["first_dispatch_to_completion"] = dec.first_dispatch_to_completion;
            dec_json["identity_residual"] = dec.identity_residual;
            dec_json["true_resumptions"] = dec.true_resumptions;
            dec_json["recovery_firings"] = dec.recovery_firings;
            dec_json["preemption_episodes"] = dec.preemption_episodes;
            nlohmann::json evs = nlohmann::json::array();
            for (const auto &ev : dec.events)
            {
                evs.push_back({{"step_index", ev.step_index},
                               {"transition", ev.transition},
                               {"category", ev.category},
                               {"t_start", ev.t_start},
                               {"t_end", ev.t_end},
                               {"duration", ev.duration}});
            }
            dec_json["events"] = std::move(evs);
            out << "      \"wcrt_decomposition\": " << dec_json.dump() << ",\n";
        }
        out << "      \"local_deadlock\": "
            << (t.local_deadlock ? "true" : (report.periodic_certification ? "null" : "false")) << ",\n";
        out << "      \"local_deadlock_scc_size\": " << t.local_deadlock_scc_size << ",\n";
        out << "      \"jobs_per_hyperperiod\": " << t.jobs_per_hyperperiod << "\n";
        out << "    }" << (i + 1 < report.tasks.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    if (!report.chains.empty())
    {
        out << "  \"chains\": [\n";
        for (std::size_t i = 0; i < report.chains.size(); ++i)
        {
            const verify::ChainMetrics &c = report.chains[i];
            out << "    {\n";
            out << "      \"id\": \"" << json_escape(c.id) << "\",\n";
            out << "      \"semantics\": \"" << tdg::to_string(c.semantics) << "\",\n";
            out << "      \"tasks\": [";
            for (std::size_t t = 0; t < c.tasks.size(); ++t)
            {
                if (t > 0)
                {
                    out << ", ";
                }
                out << "\"" << json_escape(c.tasks[t]) << "\"";
            }
            out << "],\n";
            out << "      \"observed\": " << (c.observed ? "true" : "false") << ",\n";
            out << "      \"deadline\": " << (c.has_deadline ? std::to_string(c.deadline) : "null") << ",\n";
            out << "      \"wcrt\": " << time_json(c.wcrt) << ",\n";
            if (report.wcrt_lb_valid)
            {
                out << "      \"wcrt_lb\": " << time_json(c.wcrt_lb) << ",\n";
            }
            out << "      \"wcrt_exact\": " << (c.wcrt_exact ? "true" : "false") << ",\n";
            out << "      \"wcrt_evidence\": \"" << json_escape(c.wcrt_evidence) << "\",\n";
            if (!c.undecided_reason.empty())
            {
                out << "      \"undecided_reason\": \"" << json_escape(c.undecided_reason) << "\",\n";
            }
            out << "      \"non_completion_certified\": " << (c.non_completion_certified ? "true" : "false") << ",\n";
            if (c.observed)
            {
                out << "      \"completed_wcrt_lb\": "
                    << ((report.wcrt_lb_valid && c.has_completed_wcrt_lb) ? time_json(c.completed_wcrt_lb)
                                                                          : std::string("null"))
                    << ",\n";
                out << "      \"completed_wcrt_ub\": "
                    << (c.has_completed_wcrt_ub ? time_json(c.completed_wcrt_ub) : std::string("null")) << ",\n";
            }
            if (c.non_completion_certificate.has_value())
            {
                out << "      \"non_completion_certificate\": "
                    << non_completion_certificate_to_json(*c.non_completion_certificate).dump() << ",\n";
            }
            out << "      \"bcrt\": " << time_json(c.bcrt) << ",\n";
            out << "      \"jitter\": " << time_json(c.jitter) << ",\n";
            out << "      \"slack\": " << (c.has_deadline ? time_json(c.slack) : std::string("null")) << ",\n";
            out << "      \"deadline_missed\": " << (c.deadline_missed ? "true" : "false");
            if (c.has_deadline || !c.worst_case_path.empty() || !c.worst_case_trace.empty())
            {
                out << ",";
            }
            out << "\n";
            if (c.has_deadline)
            {
                out << "      \"verdict\": \"" << verify::deadline_verdict_to_string(c.verdict) << "\""
                    << ((!c.worst_case_path.empty() || !c.worst_case_trace.empty()) ? "," : "") << "\n";
            }
            if (!c.worst_case_path.empty())
            {
                out << "      \"worst_case_path\": [";
                for (std::size_t step = 0; step < c.worst_case_path.size(); ++step)
                {
                    if (step > 0)
                    {
                        out << ", ";
                    }
                    out << "\"" << json_escape(c.worst_case_path[step]) << "\"";
                }
                out << "]" << (!c.worst_case_trace.empty() ? "," : "") << "\n";
            }
            if (!c.worst_case_trace.empty())
            {
                out << "      \"worst_case_trace\": [";
                for (std::size_t step = 0; step < c.worst_case_trace.size(); ++step)
                {
                    if (step > 0)
                    {
                        out << ", ";
                    }
                    out << "{\"transition\": \"" << json_escape(c.worst_case_trace[step].transition)
                        << "\", \"duration\": " << c.worst_case_trace[step].duration << "}";
                }
                out << "]\n";
            }
            out << "    }" << (i + 1 < report.chains.size() ? "," : "") << "\n";
        }
        out << "  ],\n";
    }

    if (!report.channels.empty())
    {
        out << "  \"channels\": [\n";
        for (std::size_t i = 0; i < report.channels.size(); ++i)
        {
            const verify::ChannelMetrics &ch = report.channels[i];
            out << "    {\n";
            out << "      \"source\": \"" << json_escape(ch.source) << "\",\n";
            out << "      \"target\": \"" << json_escape(ch.target) << "\",\n";
            out << "      \"buffer_size\": " << ch.buffer_size << ",\n";
            out << "      \"initial_tokens\": " << ch.initial_tokens << ",\n";
            out << "      \"max_occupancy\": " << ch.max_occupancy << ",\n";
            out << "      \"overflow\": " << (ch.overflow ? "true" : "false") << ",\n";
            out << "      \"drop_on_full\": " << (ch.drop_on_full ? "true" : "false");
            if (ch.payload_bytes.has_value())
            {
                out << ",\n      \"payload_bytes\": " << *ch.payload_bytes;
            }
            out << "\n    }" << (i + 1 < report.channels.size() ? "," : "") << "\n";
        }
        out << "  ],\n";
    }

    out << "  \"locks\": [\n";
    for (std::size_t i = 0; i < report.locks.size(); ++i)
    {
        const verify::LockMetrics &l = report.locks[i];
        out << "    {\n";
        out << "      \"name\": \"" << json_escape(l.name) << "\",\n";
        out << "      \"worst_hold\": " << time_json(l.worst_hold) << ",\n";
        out << "      \"total_hold\": " << time_json(l.total_hold) << ",\n";
        out << "      \"total_wait\": " << time_json(l.total_wait) << "\n";
        out << "    }" << (i + 1 < report.locks.size() ? "," : "") << "\n";
    }
    out << "  ],\n";

    out << "  \"cores\": [\n";
    for (std::size_t i = 0; i < report.cores.size(); ++i)
    {
        const verify::CoreMetrics &c = report.cores[i];
        out << "    {\n";
        out << "      \"core\": " << c.core << ",\n";
        if (!c.core_type.empty())
        {
            out << "      \"core_type\": \"" << json_escape(c.core_type) << "\",\n";
        }
        if (!c.core_type.empty() || std::abs(c.speed - 1.0) > 1e-12)
        {
            out << "      \"speed\": " << c.speed << ",\n";
        }
        if (c.capacity > 1 || !c.core_type.empty())
        {
            out << "      \"capacity\": " << c.capacity << ",\n";
        }
        if (!c.policy.empty() && (!c.core_type.empty() || std::abs(c.speed - 1.0) > 1e-12 || c.capacity > 1))
        {
            out << "      \"policy\": \"" << json_escape(c.policy) << "\",\n";
        }
        out << "      \"util_min\": " << c.util_min << ",\n";
        out << "      \"util_max\": " << c.util_max << ",\n";
        out << "      \"graph_busy_fraction\": " << c.graph_busy_fraction << "\n";
        out << "    }" << (i + 1 < report.cores.size() ? "," : "") << "\n";
    }
    out << "  ]\n";
    out << "}\n";
    return out.str();
}

bool write_metrics_json(const verify::MetricsReport &report, const std::string &path)
{
    return write_text_file(path, format_metrics_json(report));
}

namespace
{

nlohmann::json tv_json(const verify::TimeValue &tv)
{
    return tv.infinite ? nlohmann::json(nullptr) : nlohmann::json(tv.value);
}

} // namespace

std::string format_telemetry_json(const verify::MetricsReport &report)
{
    nlohmann::json j;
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
    j["wcrt_exact"] = report.wcrt_exact;
    j["truncated"] = report.truncated;
    j["schedulable"] = report.schedulable;
    j["schedulability"] = verify::schedulability_to_string(report.schedulability);
    j["deadlock_states"] = report.deadlock_states;
    j["peak_projected_suspension_dims"] = report.peak_projected_suspension_dims;
    j["peak_kept_suspension_dims"] = report.peak_kept_suspension_dims;
    j["states_with_projected_suspension"] = report.states_with_projected_suspension;
    j["recovery_cost"] = report.recovery_cost;
    if (!report.time_unit.empty())
    {
        j["time_unit"] = report.time_unit;
    }

    j["timing_ms"] = {
        {"scg_build_ms", report.scg_build_ms},
        {"dbm_query_ms", report.dbm_query_ms},
        {"path_lp_ms", report.path_lp_ms},
        {"scc_starv_ms", report.scc_starv_ms},
        {"lowering_ms", report.lowering_ms},
        {"exploration_ms", report.exploration_ms},
        {"metrics_ms", report.metrics_ms},
    };

    if (report.target_ablation.evaluated)
    {
        const auto &ab = report.target_ablation;
        j["target_ablation"] = {
            {"task", ab.task},
            {"window_states", ab.window_states},
            {"window_edges", ab.window_edges},
            {"engine_dbm_ms", ab.engine_dbm_ms},
            {"engine_local_lp_ms", ab.engine_local_lp_ms},
            {"engine_full_lp_ms", ab.engine_full_lp_ms},
            {"dbm_bcrt", tv_json(ab.dbm_bcrt)},
            {"dbm_wcrt", tv_json(ab.dbm_wcrt)},
            {"local_lp_wcrt", tv_json(ab.local_lp_wcrt)},
            {"lp_bcrt", tv_json(ab.lp_bcrt)},
            {"lp_wcrt", tv_json(ab.lp_wcrt)},
            {"prefix_verified", ab.prefix_verified},
            {"prefix_status", ab.prefix_status},
        };
    }

    nlohmann::json tasks = nlohmann::json::array();
    for (const auto &t : report.tasks)
    {
        nlohmann::json tj;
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
        tj["deadline"] = t.deadline;
        tj["observed"] = t.observed;
        tj["bcrt"] = tv_json(t.bcrt);
        tj["wcrt"] = tv_json(t.wcrt);
        tj["wcrt_lb"] = report.wcrt_lb_valid ? tv_json(t.wcrt_lb) : nlohmann::json(nullptr);
        tj["wcrt_exact"] = t.wcrt_exact;
        tj["wcrt_evidence"] = t.wcrt_evidence;
        tj["undecided_reason"] = t.undecided_reason;
        tj["verdict"] = t.has_deadline ? nlohmann::json(verify::deadline_verdict_to_string(t.verdict))
                                       : nlohmann::json(nullptr);
        tj["worst_blocking"] = tv_json(t.worst_blocking);
        tj["worst_interference"] = tv_json(t.worst_interference);
        tj["worst_initial_wait"] = tv_json(t.worst_initial_wait);
        tj["worst_spin_wait"] = tv_json(t.worst_spin_wait);
        tj["max_preemptions"] = t.max_preemptions;
        tj["local_deadlock"] = t.local_deadlock;
        tj["local_deadlock_scc_size"] = t.local_deadlock_scc_size;
        tj["candidate_scc_count"] = t.candidate_scc_count;
        tj["non_completion_certified"] = t.non_completion_certified;
        tj["completed_wcrt_lb"] = t.has_completed_wcrt_lb ? tv_json(t.completed_wcrt_lb) : nlohmann::json(nullptr);
        tj["completed_wcrt_ub"] = t.has_completed_wcrt_ub ? tv_json(t.completed_wcrt_ub) : nlohmann::json(nullptr);
        tj["window_states"] = t.window_states;
        tj["window_edges"] = t.window_edges;
        tj["raw_dbm_bound"] = {
            {"min", tv_json(t.raw_dbm_bcrt)},
            {"max", tv_json(t.raw_dbm_wcrt)},
            {"lb", report.wcrt_lb_valid ? tv_json(t.raw_dbm_wcrt_lb) : nlohmann::json(nullptr)},
        };
        tj["r_disp_bound"] = {
            {"min", tv_json(t.r_disp_min)},
            {"max", tv_json(t.r_disp_max)},
        };
        tj["completing_branch_bound"] = t.has_completing_branch_bounds
                                            ? nlohmann::json{{"min", tv_json(t.completing_branch_min)},
                                                             {"max", tv_json(t.completing_branch_max)}}
                                            : nlohmann::json(nullptr);
        tj["path_lp_bound"] = {
            {"min", tv_json(t.bcrt)},
            {"max", tv_json(t.wcrt)},
            {"lb", report.wcrt_lb_valid ? tv_json(t.wcrt_lb) : nlohmann::json(nullptr)},
            {"prefix_verified", t.prefix_verified},
            {"prefix_status", t.prefix_status},
        };
        if (t.non_completion_certificate.has_value())
        {
            tj["non_completion_certificate"] = non_completion_certificate_to_json(*t.non_completion_certificate);
        }
        if (t.periodic_certificate.has_value())
        {
            const auto &pc = *t.periodic_certificate;
            tj["periodic_certificate"] = {
                {"cycle_duration", pc.cycle_duration},
                {"prefix_len", pc.prefix.size()},
                {"cycle_len", pc.cycle.size()},
            };
        }
        if (t.wcrt_decomposition.available)
        {
            const auto &d = t.wcrt_decomposition;
            tj["wcrt_decomposition"] = {
                {"completed", d.completed},
                {"recovery_cost_param", d.recovery_cost_param},
                {"total_response", d.total_response},
                {"initial_queue", d.initial_queue},
                {"service_time", d.service_time},
                {"interruption_time", d.interruption_time},
                {"recovery_time", d.recovery_time},
                {"spin_wait", d.spin_wait},
                {"lock_wait", d.lock_wait},
                {"inter_segment_wait", d.inter_segment_wait},
                {"other_wait", d.other_wait},
                {"first_dispatch_time", d.first_dispatch_time},
                {"first_dispatch_to_completion", d.first_dispatch_to_completion},
                {"identity_residual", d.identity_residual},
                {"true_resumptions", d.true_resumptions},
                {"recovery_firings", d.recovery_firings},
                {"preemption_episodes", d.preemption_episodes},
            };
        }
        if (t.suspension.evaluated)
        {
            const auto &s = t.suspension;
            nlohmann::json sj = {
                {"verdict", verify::suspension_verdict_to_string(s.verdict)},
                {"threshold", s.has_threshold ? nlohmann::json(s.threshold) : nlohmann::json(nullptr)},
                {"max_continuous_lb", s.has_max_continuous_lb ? nlohmann::json(s.max_continuous_lb) : nlohmann::json(nullptr)},
                {"max_continuous_ub",
                 s.max_continuous_ub_infinite
                     ? nlohmann::json("inf")
                     : (s.has_max_continuous_ub ? nlohmann::json(s.max_continuous_ub) : nlohmann::json(nullptr))},
                {"raw_clock_ub", s.has_raw_clock_ub ? nlohmann::json(s.raw_clock_ub) : nlohmann::json(nullptr)},
                {"raw_vs_merged_discrepancy", s.raw_vs_merged_discrepancy},
                {"lp_queries_used", s.lp_queries_used},
                {"prefix_verified", s.prefix_verified},
                {"verdict_reason", s.verdict_reason},
            };
            if (s.witness.has_value())
            {
                sj["witness_duration"] =
                    s.witness->unbounded ? nlohmann::json("inf") : nlohmann::json(s.witness->duration);
                sj["witness_ongoing"] = s.witness->ongoing;
                sj["witness_permanent"] = s.witness->permanent;
            }
            tj["suspension"] = std::move(sj);
        }
        tasks.push_back(std::move(tj));
    }
    j["tasks"] = std::move(tasks);
    if (!report.channels.empty())
    {
        nlohmann::json chs = nlohmann::json::array();
        for (const auto &ch : report.channels)
        {
            nlohmann::json cj = {
                {"source", ch.source},
                {"target", ch.target},
                {"buffer_size", ch.buffer_size},
                {"initial_tokens", ch.initial_tokens},
                {"max_occupancy", ch.max_occupancy},
                {"overflow", ch.overflow},
                {"drop_on_full", ch.drop_on_full},
            };
            if (ch.payload_bytes.has_value())
            {
                cj["payload_bytes"] = *ch.payload_bytes;
            }
            chs.push_back(std::move(cj));
        }
        j["channels"] = std::move(chs);
    }
    return j.dump(2) + "\n";
}

bool write_telemetry_json(const verify::MetricsReport &report, const std::string &path)
{
    return write_text_file(path, format_telemetry_json(report));
}

std::string format_wcet_json(const tdg::Graph &graph)
{
    nlohmann::json wcet = nlohmann::json::object();
    if (!graph.platform.time_unit.empty())
    {
        wcet["time_unit"] = graph.platform.time_unit;
    }
    wcet["tasks"] = nlohmann::json::array();

    bool all_certified = true;
    std::size_t task_id = 0;
    for (const tdg::TaskSpec *task : graph.tasks())
    {
        const auto [wcet_lo, wcet_hi] = graph.effective_bcet_wcet_for_core(*task, task->core);
        const std::string kind = task->wcet.kind.empty() ? std::string("model") : task->wcet.kind;
        all_certified = all_certified && kind == "certified";
        wcet["tasks"].push_back({
            {"id", task_id++},
            {"name", task->id},
            {"wcet", wcet_hi},
            {"interval", nlohmann::json::array({wcet_lo, wcet_hi})},
            {"segments", graph.effective_compute_segment_count(*task, task->core)},
            {"wcet_kind", kind},
            {"wcet_method", task->wcet.method},
            {"wcet_artifact", task->wcet.artifact},
        });
    }
    wcet["all_certified"] = all_certified;
    return wcet.dump(2) + "\n";
}

bool write_wcet_json(const tdg::Graph &graph, const std::string &path)
{
    return write_text_file(path, format_wcet_json(graph));
}

std::string format_allocation_json(const verify::AllocationReport &report)
{
    return allocation_report_to_json_obj(report).dump(2) + "\n";
}

bool write_allocation_json(const verify::AllocationReport &report, const std::string &path)
{
    return write_text_file(path, format_allocation_json(report));
}

std::string format_tdg_description(const tdg::Graph &graph, const Diagnostics &validation, std::string_view tie_mode,
                                   std::string_view policy_override)
{
    std::ostringstream out;
    const std::string policy = policy_override.empty() ? tdg::to_string(graph.policy) : std::string(policy_override);
    out << "model: " << graph.platform.num_cpus << " core(s), cores_per_cpu " << graph.platform.cores_per_cpu
        << ", policy " << policy << ", tie " << tie_mode;
    if (!graph.platform.time_unit.empty())
    {
        out << ", time_unit " << graph.platform.time_unit;
    }
    if (graph.platform.preemption_cost > 0)
    {
        out << ", preemption_cost " << graph.platform.preemption_cost;
    }
    if (graph.platform.has_overrun_policy || graph.platform.queue_depth.has_value())
    {
        const tdg::OverrunPolicy display_overrun =
            graph.platform.has_overrun_policy
                ? graph.platform.overrun_policy
                : (graph.platform.queue_depth.value_or(1) > 1 ? tdg::OverrunPolicy::Queue : tdg::OverrunPolicy::Drop);
        out << ", overrun " << tdg::to_string(display_overrun);
        if (graph.platform.queue_depth.has_value())
        {
            out << "(depth=" << *graph.platform.queue_depth << ")";
        }
    }
    out << "\n";
    if (!graph.platform.cores.empty())
    {
        out << "  cores:";
        for (const tdg::CoreSpec &cs : graph.platform.cores)
        {
            out << " core " << cs.id << "(" << (cs.type.empty() ? "default" : cs.type) << ", speed=" << cs.speed;
            if (cs.capacity.has_value())
            {
                out << ", cap=" << *cs.capacity;
            }
            if (cs.policy.has_value())
            {
                out << ", policy=" << tdg::to_string(*cs.policy);
            }
            out << ")";
        }
        out << "\n";
    }
    if (!graph.core_policies.empty())
    {
        std::vector<std::pair<int, tdg::SchedulePolicy>> sorted_cp(graph.core_policies.begin(),
                                                                   graph.core_policies.end());
        std::sort(sorted_cp.begin(), sorted_cp.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        out << "  per-core policies:";
        for (const auto &[c, p] : sorted_cp)
        {
            out << " core " << c << "=" << tdg::to_string(p);
        }
        out << "\n";
    }
    out << "  priority semantics: higher value = higher priority; tasks without an explicit "
           "priority use 100\n";
    out << "  deadline semantics: relative to each job's release (a response-time budget)\n";

    std::unordered_map<std::string, int> computed;
    bool any_rm_dm = graph.policy == tdg::SchedulePolicy::Rm || graph.policy == tdg::SchedulePolicy::Dm;
    for (const auto &[c, p] : graph.core_policies)
    {
        (void)c;
        if (p == tdg::SchedulePolicy::Rm || p == tdg::SchedulePolicy::Dm)
        {
            any_rm_dm = true;
        }
    }
    for (const tdg::CoreSpec &cs : graph.platform.cores)
    {
        if (cs.policy.has_value() && (*cs.policy == tdg::SchedulePolicy::Rm || *cs.policy == tdg::SchedulePolicy::Dm))
        {
            any_rm_dm = true;
        }
    }
    if (any_rm_dm)
    {
        computed = lower::compute_effective_priorities(graph);
    }

    const auto tasks = graph.tasks();
    const auto periodic_of = [&](std::string_view name) -> const tdg::PeriodicBinding * {
        const tdg::PeriodicBinding *found = nullptr;
        for (const auto &binding : graph.periodic_bindings)
        {
            if (binding.task == name)
            {
                found = &binding;
            }
        }
        return found;
    };
    const auto is_started = [&](std::string_view name) {
        return std::any_of(
            graph.start_bindings.begin(), graph.start_bindings.end(),
            [&](const tdg::StartBinding &binding) { return binding.task == name && binding.tokens > 0; });
    };

    out << "\ntasks\n";
    for (const tdg::TaskSpec *task : tasks)
    {
        const tdg::PeriodicBinding *per = periodic_of(task->id);
        const std::string kind = task->is_isr
                                     ? (std::string("isr (") + (task->maskable ? "maskable" : "nmi") + ", " +
                                        (task->nested ? "nested" : "non-nested") + ")")
                                     : (per != nullptr ? (per->sporadic ? "sporadic" : "periodic")
                                                       : "normal (one-shot)");
        out << "  " << task->id << ": " << kind << ", core " << task->core;
        const std::string ctype = graph.core_type_of(task->core);
        if (!ctype.empty())
        {
            out << " [" << ctype << "]";
        }
        const std::vector<int> eff_allowed = graph.effective_allowed_cores(*task);
        if (eff_allowed.size() > 1)
        {
            std::vector<std::string> allowed;
            allowed.reserve(eff_allowed.size());
            for (int core_id : eff_allowed)
            {
                allowed.push_back(std::to_string(core_id));
            }
            out << " (allowed {" << join_strings(allowed, ", ") << "})";
        }
        if (task->is_isr)
        {
            out << ", irq_priority " << graph.effective_irq_priority(*task);
        }
        else
        {
            const auto computed_it = computed.find(task->id);
            const tdg::SchedulePolicy eff_pol = graph.policy_for_core(task->core);
            if (computed_it != computed.end() &&
                (eff_pol == tdg::SchedulePolicy::Rm || eff_pol == tdg::SchedulePolicy::Dm))
            {
                out << ", priority " << task->priority << " (the " << tdg::to_string(eff_pol) << " policy computes "
                    << computed_it->second << " during lowering)";
            }
            else
            {
                out << ", priority " << task->priority;
            }
        }
        if (task->preemptible.has_value())
        {
            out << ", preemptible=" << (*task->preemptible ? "true" : "false");
        }
        const int eff_pcost = graph.effective_preemption_cost(*task);
        if (eff_pcost > 0)
        {
            out << ", preemption_cost=" << eff_pcost;
        }
        out << "\n";
        if (task->deadline > 0)
        {
            out << "    deadline " << task->deadline << " (relative to release)\n";
        }
        if (task->max_response_jitter.has_value())
        {
            out << "    max_response_jitter " << *task->max_response_jitter << "\n";
        }
        if (task->max_suspension.has_value())
        {
            out << "    max_suspension " << *task->max_suspension << "\n";
        }
        const std::size_t seg_count = task->uses_explicit_segments()
                                          ? graph.effective_segments_for_core(*task, task->core).size()
                                          : graph.effective_time_for_core(*task, task->core).size();
        out << "    execution: " << describe_segments(graph, *task) << " (" << seg_count
            << (seg_count == 1 ? " segment" : " segments") << ")\n";
    }

    out << "\nreleases\n";
    for (const tdg::TaskSpec *task : tasks)
    {
        std::vector<std::string> sources;
        if (is_started(task->id))
        {
            sources.push_back("t=0 (start binding)");
        }
        if (const tdg::PeriodicBinding *periodic = periodic_of(task->id))
        {
            std::string desc = (periodic->sporadic ? "sporadic min_inter_arrival " : "every ") +
                               std::to_string(periodic->period) + " engine ticks";
            if (!periodic->sporadic)
            {
                desc +=
                    " (first release at " + std::to_string(periodic->offset > 0 ? periodic->offset : periodic->period);
                if (periodic->jitter > 0)
                {
                    desc += ", jitter [0, " + std::to_string(periodic->jitter) + "]";
                }
                desc += is_started(task->id) ? "; the start binding adds t=0)" : ")";
            }
            else if (periodic->offset > 0)
            {
                desc += " (offset " + std::to_string(periodic->offset) + ")";
            }
            sources.push_back(std::move(desc));
        }
        for (const tdg::EdgeSpec &edge : graph.edges)
        {
            if (edge.target != task->id || edge.source == task->id || edge.is_non_blocking_dataflow())
            {
                continue;
            }
            if (is_sync_node_id(graph, edge.source))
            {
                const SyncNodeLinks links = sync_node_links(graph, edge.source);
                const bool fork = is_fork_node_id(graph, edge.source);
                sources.push_back(std::string(fork ? "when " : "when all of ") + join_strings(links.inputs, ", ") +
                                  (fork ? " completes (through the fork " : " complete (through the join ") +
                                  edge.source + ")");
            }
            else
            {
                sources.push_back("when " + edge.source + " completes");
            }
        }
        if (sources.empty())
        {
            out << "  " << task->id << ": never released (no start binding, no period, no edge)\n";
            continue;
        }
        out << "  " << task->id << ": " << join_strings(sources, "; ") << "\n";
    }

    out << "\ndependencies\n";
    std::vector<std::string> plain;
    std::set<std::string> reported_sync;
    std::unordered_map<std::string, std::vector<std::string>> broadcast_targets_by_source;
    std::unordered_map<std::string, std::vector<std::string>> branch_targets_by_source;
    std::unordered_map<std::string, std::vector<std::string>> plain_sources_by_target;
    std::vector<std::string> broadcast_order;
    std::vector<std::string> branch_order;
    std::vector<std::string> target_order;

    for (const tdg::EdgeSpec &edge : graph.edges)
    {
        if (is_sync_node_id(graph, edge.source) || is_sync_node_id(graph, edge.target))
        {
            const std::string node = is_sync_node_id(graph, edge.source) ? edge.source : edge.target;
            if (!reported_sync.insert(node).second)
            {
                continue;
            }
            const SyncNodeLinks links = sync_node_links(graph, node);
            if (is_fork_node_id(graph, node))
            {
                out << "  {" << join_strings(links.inputs, ", ") << "} -> {" << join_strings(links.outputs, ", ")
                    << "}: AND fork (" << node << "): every target is released when the source completes\n";
            }
            else
            {
                out << "  {" << join_strings(links.inputs, ", ") << "} -> {" << join_strings(links.outputs, ", ")
                    << "}: AND join (" << node << "): the target waits for every source\n";
            }
            continue;
        }
        if (edge.is_self_loop())
        {
            out << "  " << edge.source << " -> " << edge.target << ": self-loop annotation (no release)\n";
            continue;
        }
        std::string line = "  " + edge.source + " -> " + edge.target;
        if (edge.kind == tdg::EdgeKind::Branch)
        {
            line += " [branch]";
        }
        else if (edge.kind == tdg::EdgeKind::Dataflow)
        {
            line += " [dataflow/register]";
        }
        else if (edge.kind == tdg::EdgeKind::Channel)
        {
            line += " [channel cap=" + std::to_string(edge.buffer_size.value_or(1));
            if (edge.initial_tokens > 0)
            {
                line += ", init=" + std::to_string(edge.initial_tokens);
            }
            line += "]";
        }
        if (!edge.label.empty())
        {
            line += " (label " + edge.label + ")";
        }
        if (edge.delay_min.has_value() || edge.delay_max.has_value())
        {
            line += " (delay [" + std::to_string(edge.delay_min.value_or(0)) + ", " +
                    std::to_string(edge.delay_max.value_or(edge.delay_min.value_or(0))) + "])";
        }
        plain.push_back(std::move(line));
        if (edge.is_non_blocking_dataflow())
        {
            continue;
        }
        if (edge.kind == tdg::EdgeKind::Branch)
        {
            if (!branch_targets_by_source.contains(edge.source))
            {
                branch_order.push_back(edge.source);
            }
            branch_targets_by_source[edge.source].push_back(edge.target);
        }
        else
        {
            if (!broadcast_targets_by_source.contains(edge.source))
            {
                broadcast_order.push_back(edge.source);
            }
            broadcast_targets_by_source[edge.source].push_back(edge.target);
        }
        if (!plain_sources_by_target.contains(edge.target))
        {
            target_order.push_back(edge.target);
        }
        plain_sources_by_target[edge.target].push_back(edge.source);
    }
    for (const std::string &line : plain)
    {
        out << line << "\n";
    }
    for (const std::string &source : broadcast_order)
    {
        const auto &targets = broadcast_targets_by_source.at(source);
        if (targets.size() >= 2)
        {
            out << "  broadcast: " << source << " -> " << join_strings(targets, ", ")
                << ": AND broadcast: every target is released per completion\n";
        }
    }
    for (const std::string &source : branch_order)
    {
        const auto &targets = branch_targets_by_source.at(source);
        if (targets.size() >= 2)
        {
            out << "  choice: " << source << " -> " << join_strings(targets, " | ")
                << ": conditional branch (XOR): only one target is released per completion\n";
        }
    }
    for (const std::string &target : target_order)
    {
        const auto &sources = plain_sources_by_target.at(target);
        if (sources.size() >= 2)
        {
            const tdg::TaskSpec *dst_task = graph.find_task(target);
            const bool has_channel_input = std::any_of(graph.edges.begin(), graph.edges.end(), [&](const tdg::EdgeSpec &e) {
                return e.target == target && e.kind == tdg::EdgeKind::Channel;
            });
            if (dst_task != nullptr && (dst_task->join_policy == tdg::JoinPolicy::And || has_channel_input))
            {
                out << "  join: {" << join_strings(sources, ", ") << "} -> " << target
                    << ": AND join: the target waits for every source\n";
            }
            else
            {
                out << "  choice: " << join_strings(sources, " | ") << " -> " << target
                    << ": OR trigger: the target is released by whichever source completes\n";
            }
        }
    }

    if (!graph.chains.empty())
    {
        out << "\nchains\n";
        for (const tdg::EndToEndChain &chain : graph.chains)
        {
            out << "  " << chain.id << " [" << tdg::to_string(chain.semantics) << "]: "
                << join_strings(chain.tasks, " -> ");
            if (chain.has_deadline)
            {
                out << " (deadline " << chain.deadline << ")";
            }
            out << "\n";
        }
    }

    const auto all_locks = graph.collect_all_locks();
    if (!all_locks.empty())
    {
        out << "\nlocks\n";
        for (const std::string &lock : all_locks)
        {
            std::vector<std::string> users;
            for (const tdg::TaskSpec *task : tasks)
            {
                const auto used = graph.effective_used_locks(*task, task->core);
                if (std::find(used.begin(), used.end(), lock) != used.end())
                {
                    users.push_back(task->id);
                }
            }
            std::sort(users.begin(), users.end());
            const tdg::LockKind kind = graph.lock_kind_of(lock);
            const char *kind_label = kind == tdg::LockKind::Spin
                                         ? "spin"
                                         : (kind == tdg::LockKind::Semaphore ? "semaphore" : "mutex");
            out << "  " << lock << ": used by " << join_strings(users, ", ") << " (" << kind_label;
            if (kind == tdg::LockKind::Semaphore)
            {
                out << ", capacity=" << graph.lock_capacity_of(lock)
                    << ", init=" << graph.lock_initial_tokens_of(lock);
            }
            out << ")\n";
        }
    }

    std::vector<const Diagnostic *> notes;
    for (const Diagnostic &diagnostic : validation.entries())
    {
        if (diagnostic.severity == "hint" || diagnostic.severity == "warning")
        {
            notes.push_back(&diagnostic);
        }
    }
    if (!notes.empty())
    {
        out << "\nnotes (from validation; they do not block the analysis)\n";
        for (const Diagnostic *note : notes)
        {
            out << "  " << note->code << " " << (note->subject.has_value() ? *note->subject : "") << ": "
                << note->message << "\n";
        }
    }

    out << "\nsummary: " << tasks.size() << " task(s), " << graph.edges.size() << " edge(s), " << all_locks.size()
        << " lock(s)\n";
    return out.str();
}

std::string format_pending_measurements_text(const tdg::Graph & /*graph*/,
                                             std::span<const tdg::PendingMeasurement> pending,
                                             std::string_view source_label)
{
    std::ostringstream out;
    out << "model: " << source_label << "\n";
    out << "pending measurements: fill each task's `time` array before describing the semantics\n";
    for (const auto &entry : pending)
    {
        out << "  " << entry.task << ": needs " << entry.expected_segments << " interval(s)\n";
    }
    return out.str();
}

void populate_check_diagnostics_result(Diagnostics &diagnostics, const tdg::Graph &graph)
{
    nlohmann::json pending = nlohmann::json::array();
    for (const tdg::PendingMeasurement &item : tdg::collect_pending_measurements(graph))
    {
        pending.push_back({
            {"task", item.task},
            {"expected_segments", item.expected_segments},
            {"locks", item.locks},
            {"wcet_method", item.wcet_method},
            {"wcet_artifact", item.wcet_artifact},
        });
    }
    diagnostics.set_result_json(nlohmann::json{{"pending_measurements", std::move(pending)}}.dump());
}

void populate_inspect_diagnostics_result(Diagnostics &diagnostics, std::string_view description)
{
    diagnostics.set_result_json(nlohmann::json{{"description", description}}.dump());
}

void populate_explain_diagnostics_result(Diagnostics &diagnostics, std::span<const DiagnosticCodeInfo> codes)
{
    nlohmann::json array = nlohmann::json::array();
    for (const DiagnosticCodeInfo &info : codes)
    {
        array.push_back({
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
    diagnostics.set_result_json(nlohmann::json{{"codes", std::move(array)}}.dump());
}

void populate_allocation_diagnostics_result(Diagnostics &diagnostics, const verify::AllocationReport &report)
{
    diagnostics.set_result_json(nlohmann::json{{"allocation", allocation_report_to_json_obj(report)}}.dump());
}

void populate_analysis_diagnostics_result(Diagnostics &diagnostics, const verify::AnalysisWorkflowResult &result)
{
    if (!result.report.has_value())
    {
        return;
    }
    const verify::MetricsReport &report = *result.report;
    const bool deadlock = report.deadlock_analysis_certified && !report.deadlock_states.empty();

    std::vector<std::string> local_deadlocks;
    nlohmann::json deadline_misses = nlohmann::json::array();
    nlohmann::json jitter_violations = nlohmann::json::array();
    nlohmann::json suspension_violations = nlohmann::json::array();
    nlohmann::json task_results = nlohmann::json::array();
    nlohmann::json chain_results = nlohmann::json::array();

    for (const auto &task : report.tasks)
    {
        if (report.deadlock_analysis_certified && task.local_deadlock)
        {
            local_deadlocks.push_back(task.name);
        }
        if (!task.observed)
        {
            if (!report.response_task.empty())
            {
                task_results.push_back(
                    {{"task", task.name}, {"observed", false}, {"wcrt", nullptr}, {"wcrt_exact", false}});
            }
            continue;
        }

        nlohmann::json entry;
        entry["task"] = task.name;
        if (task.is_isr)
        {
            entry["is_isr"] = true;
            entry["irq_priority"] = task.irq_priority;
        }
        entry["wcrt"] = task.wcrt.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.wcrt.value);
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
        entry["completed_wcrt_lb"] =
            (report.wcrt_lb_valid && task.has_completed_wcrt_lb && !task.completed_wcrt_lb.infinite)
                ? nlohmann::json(task.completed_wcrt_lb.value)
                : nlohmann::json(nullptr);
        entry["completed_wcrt_ub"] = (task.has_completed_wcrt_ub && !task.completed_wcrt_ub.infinite)
                                         ? nlohmann::json(task.completed_wcrt_ub.value)
                                         : nlohmann::json(nullptr);
        if (task.non_completion_certificate.has_value())
        {
            entry["non_completion_certificate"] = non_completion_certificate_to_json(*task.non_completion_certificate);
        }
        if (task.wcrt_capped)
        {
            entry["wcrt_capped"] = true;
        }
        if (task.worst_spin_wait.infinite || task.worst_spin_wait.value > 0)
        {
            entry["worst_spin_wait"] =
                task.worst_spin_wait.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.worst_spin_wait.value);
        }
        if (task.has_deadline)
        {
            entry["deadline"] = task.deadline;
            entry["verdict"] = verify::deadline_verdict_to_string(task.verdict);
            entry["slack"] = task.slack.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.slack.value);
        }
        if (task.has_max_response_jitter)
        {
            entry["max_response_jitter"] = task.max_response_jitter;
            entry["jitter"] = task.jitter.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.jitter.value);
            entry["jitter_verdict"] = verify::deadline_verdict_to_string(task.jitter_verdict);
        }
        if (report.response_task.empty() && !task.worst_case_path.empty() &&
            (!task.has_deadline || task.wcrt_capped || task.verdict == verify::DeadlineVerdict::Misses))
        {
            entry["witness"] = task.worst_case_path;
        }
        if (task.suspension.evaluated)
        {
            nlohmann::json susp_json;
            susp_json["verdict"] = verify::suspension_verdict_to_string(task.suspension.verdict);
            susp_json["verdict_reason"] = task.suspension.verdict_reason;
            susp_json["threshold"] =
                task.suspension.has_threshold ? nlohmann::json(task.suspension.threshold) : nlohmann::json(nullptr);
            susp_json["max_continuous_ub"] =
                task.suspension.max_continuous_ub_infinite
                    ? nlohmann::json("inf")
                    : (task.suspension.has_max_continuous_ub ? nlohmann::json(task.suspension.max_continuous_ub)
                                                          : nlohmann::json(nullptr));
            susp_json["max_continuous_lb"] =
                task.suspension.has_max_continuous_lb ? nlohmann::json(task.suspension.max_continuous_lb)
                                                   : nlohmann::json(nullptr);
            susp_json["attainment"] = task.suspension.attainment;
            susp_json["lp_queries_used"] = task.suspension.lp_queries_used;
            susp_json["prefix_verified"] = task.suspension.prefix_verified;
            susp_json["raw_vs_merged_discrepancy"] = task.suspension.raw_vs_merged_discrepancy;
            entry["suspension"] = std::move(susp_json);
        }
        task_results.push_back(std::move(entry));

        if (task.has_deadline && task.verdict == verify::DeadlineVerdict::Misses)
        {
            nlohmann::json miss;
            miss["task"] = task.name;
            miss["deadline"] = task.deadline;
            if (!task.wcrt_lb.infinite)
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
            jitter_violations.push_back({
                {"task", task.name},
                {"max_response_jitter", task.max_response_jitter},
                {"jitter", task.jitter.infinite ? nlohmann::json(nullptr) : nlohmann::json(task.jitter.value)},
            });
        }
        if (task.has_max_suspension_bound && task.suspension.evaluated &&
            task.suspension.verdict == verify::SuspensionVerdict::Violated)
        {
            suspension_violations.push_back({
                {"task", task.name},
                {"max_suspension", task.suspension.threshold},
                {"max_continuous_lb",
                 task.suspension.has_max_continuous_lb ? nlohmann::json(task.suspension.max_continuous_lb)
                                                       : nlohmann::json(nullptr)},
            });
        }
    }

    for (const auto &chain : report.chains)
    {
        nlohmann::json centry;
        centry["id"] = chain.id;
        centry["semantics"] = tdg::to_string(chain.semantics);
        centry["tasks"] = chain.tasks;
        centry["observed"] = chain.observed;
        if (chain.observed)
        {
            centry["wcrt"] = chain.wcrt.infinite ? nlohmann::json(nullptr) : nlohmann::json(chain.wcrt.value);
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
            centry["completed_wcrt_lb"] =
                (report.wcrt_lb_valid && chain.has_completed_wcrt_lb && !chain.completed_wcrt_lb.infinite)
                    ? nlohmann::json(chain.completed_wcrt_lb.value)
                    : nlohmann::json(nullptr);
            centry["completed_wcrt_ub"] = (chain.has_completed_wcrt_ub && !chain.completed_wcrt_ub.infinite)
                                              ? nlohmann::json(chain.completed_wcrt_ub.value)
                                              : nlohmann::json(nullptr);
            if (chain.non_completion_certificate.has_value())
            {
                centry["non_completion_certificate"] =
                    non_completion_certificate_to_json(*chain.non_completion_certificate);
            }
            centry["bcrt"] = chain.bcrt.infinite ? nlohmann::json(nullptr) : nlohmann::json(chain.bcrt.value);
            centry["jitter"] = chain.jitter.infinite ? nlohmann::json(nullptr) : nlohmann::json(chain.jitter.value);
            if (chain.has_deadline)
            {
                centry["deadline"] = chain.deadline;
                centry["verdict"] = verify::deadline_verdict_to_string(chain.verdict);
                centry["slack"] = chain.slack.infinite ? nlohmann::json(nullptr) : nlohmann::json(chain.slack.value);
            }
            if (!chain.worst_case_path.empty())
            {
                centry["witness"] = chain.worst_case_path;
            }
        }
        chain_results.push_back(std::move(centry));

        if (chain.observed && chain.has_deadline && chain.verdict == verify::DeadlineVerdict::Misses)
        {
            nlohmann::json miss;
            miss["chain"] = chain.id;
            miss["deadline"] = chain.deadline;
            if (!chain.wcrt_lb.infinite)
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

    nlohmann::json channel_results = nlohmann::json::array();
    nlohmann::json channel_overflows = nlohmann::json::array();
    for (const auto &ch : report.channels)
    {
        nlohmann::json cj = {
            {"source", ch.source},
            {"target", ch.target},
            {"buffer_size", ch.buffer_size},
            {"initial_tokens", ch.initial_tokens},
            {"max_occupancy", ch.max_occupancy},
            {"overflow", ch.overflow},
            {"drop_on_full", ch.drop_on_full},
        };
        if (ch.payload_bytes.has_value())
        {
            cj["payload_bytes"] = *ch.payload_bytes;
        }
        channel_results.push_back(std::move(cj));
        if (ch.overflow)
        {
            channel_overflows.push_back({{"source", ch.source}, {"target", ch.target}, {"buffer_size", ch.buffer_size}});
        }
    }

    std::string counterexample_kind;
    if (deadlock)
    {
        counterexample_kind = "deadlock";
    }
    else if (!local_deadlocks.empty())
    {
        counterexample_kind = "local-deadlock";
    }
    else if (!deadline_misses.empty())
    {
        counterexample_kind = "deadline";
    }
    else if (!jitter_violations.empty())
    {
        counterexample_kind = "jitter";
    }
    else if (!suspension_violations.empty())
    {
        counterexample_kind = "suspension";
    }
    else if (!channel_overflows.empty())
    {
        counterexample_kind = "channel-overflow";
    }

    const bool truncated = result.max_states_truncated || result.horizon_truncated || !result.budget_reason.empty();

    nlohmann::json analysis = nlohmann::json::object();
    if (report.periodic_certification)
    {
        analysis["periodic_noncompletion"] = nlohmann::json::parse(format_periodic_noncompletion_json(report));
    }
    if (!report.response_task.empty())
    {
        analysis["scope"] = {{"kind", report.response_kind}, {"task", report.response_task}};
        if (report.response_kind == "response-dominance")
        {
            analysis["response_dominated"] = report.response_dominated;
        }
    }
    analysis["exact"] = report.exact;
    analysis["wcrt_exact"] = report.wcrt_exact;
    analysis["truncated"] = truncated;
    analysis["max_states"] = result.max_states;
    analysis["horizon_truncated"] = result.horizon_truncated;
    analysis["states"] = report.states;
    analysis["transitions"] = report.transitions;
    analysis["peak_clock_dim"] = report.peak_clock_dim;
    analysis["peak_memory_kb"] = report.peak_memory_kb;
    analysis["lowering_ms"] = report.lowering_ms;
    analysis["exploration_ms"] = report.exploration_ms;
    analysis["metrics_ms"] = report.metrics_ms;
    analysis["suspension_clocks_projected"] = report.suspension_clocks_projected;
    analysis["peak_projected_suspension_dims"] = report.peak_projected_suspension_dims;
    analysis["peak_kept_suspension_dims"] = report.peak_kept_suspension_dims;
    analysis["states_with_projected_suspension"] = report.states_with_projected_suspension;
    analysis["recovery_cost"] = report.recovery_cost;
    if (!report.time_unit.empty())
    {
        analysis["time_unit"] = report.time_unit;
    }
    analysis["deadlock"] = report.response_task.empty() ? nlohmann::json(deadlock) : nlohmann::json(nullptr);
    analysis["deadlock_states"] =
        report.response_task.empty() ? nlohmann::json(report.deadlock_states.size()) : nlohmann::json(nullptr);
    const bool schedulability_known = report.schedulability != verify::Schedulability::Unknown;
    analysis["schedulable"] = schedulability_known ? nlohmann::json(report.schedulable) : nlohmann::json(nullptr);
    analysis["schedulability"] = verify::schedulability_to_string(report.schedulability);
    analysis["local_deadlocks"] =
        report.response_task.empty() ? nlohmann::json(local_deadlocks) : nlohmann::json(nullptr);
    analysis["deadline_misses"] = std::move(deadline_misses);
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
        counterexample_kind.empty() ? nlohmann::json(nullptr) : nlohmann::json(counterexample_kind);
    diagnostics.set_result_json(nlohmann::json{{"analysis", std::move(analysis)}}.dump());
}

std::string format_diagnostics_json(const Diagnostics &diagnostics, bool pretty)
{
    std::size_t errors = 0;
    std::size_t warnings = 0;
    std::size_t hints = 0;
    nlohmann::json entries = nlohmann::json::array();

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

        nlohmann::json entry = {
            {"code", d.code},
            {"category", d.category},
            {"severity", d.severity},
            {"message", d.message},
        };
        if (d.subject.has_value())
        {
            entry["subject"] = *d.subject;
        }
        if (d.fix.has_value())
        {
            entry["fix"] = *d.fix;
        }
        if (d.location.has_value() && (!d.location->file.empty() || d.location->line > 0))
        {
            nlohmann::json loc = {{"file", d.location->file}};
            if (d.location->line > 0)
            {
                loc["line"] = d.location->line;
            }
            if (d.location->column > 0)
            {
                loc["column"] = d.location->column;
            }
            if (d.location->span > 0)
            {
                loc["span"] = d.location->span;
            }
            entry["location"] = std::move(loc);
        }
        entries.push_back(std::move(entry));
    }

    nlohmann::json root = {
        {"protocol", kDiagnosticsProtocol},
        {"version", kDiagnosticsVersion},
        {"ok", diagnostics.ok()},
        {"exit_code", diagnostics.exit_code()},
        {"truncated_diagnostics", diagnostics.truncated()},
        {"summary", {{"errors", errors}, {"warnings", warnings}, {"hints", hints}}},
        {"diagnostics", std::move(entries)},
    };
    if (diagnostics.result_json().has_value())
    {
        root["result"] = nlohmann::json::parse(*diagnostics.result_json());
    }
    return root.dump(pretty ? 2 : -1) + "\n";
}

bool write_diagnostics_json(const Diagnostics &diagnostics, const std::string &path)
{
    return write_text_file(path, format_diagnostics_json(diagnostics, true));
}

std::string format_diagnostics_text(const Diagnostics &diagnostics)
{
    std::ostringstream out;
    for (const Diagnostic &diagnostic : diagnostics.entries())
    {
        if (diagnostic.severity == "hint")
        {
            out << "HINT: ";
        }
        else if (diagnostic.severity == "warning")
        {
            out << "WARNING: ";
        }
        else
        {
            out << "ERROR: ";
        }
        if (diagnostic.location.has_value())
        {
            const SourceLocation &location = *diagnostic.location;
            if (!location.file.empty())
            {
                out << location.file;
                if (location.line > 0)
                {
                    out << ':' << location.line;
                    if (location.column > 0)
                    {
                        out << ':' << location.column;
                    }
                }
                out << ": ";
            }
        }
        out << diagnostic.code << ": " << diagnostic.message << '\n';
        if (diagnostic.fix.has_value() && !diagnostic.fix->empty())
        {
            out << "  fix: " << *diagnostic.fix << '\n';
        }
    }
    if (diagnostics.truncated())
    {
        out << "ERROR: additional diagnostics were truncated (cap " << Diagnostics::kMaxDiagnostics << ")\n";
    }
    return out.str();
}

} // namespace ptpn::io
