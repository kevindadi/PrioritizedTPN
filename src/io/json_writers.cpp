// ============================================================================
// Module: io/json_writers.cpp
// Role:   String/file export wrappers delegating JSON construction to
//         `io/static_analysis_json.h`, plus human-readable TDG semantic
//         descriptions (`ptpn inspect`) and diagnostics text formatting.
// Invariants:
//   - `describe_segments` reflects strict LIFO nested lock semantics for
//     legacy `k`-lock tasks (`2k + 1` segments `0..2k`): segment `i` holds
//     `{L_0, ..., L_{depth-1}}` where `depth = min(i, 2k - i)`.
//   - `format_tdg_description` skips dashed annotation edges (`edge.is_dashed()`)
//     in both `releases` and `dependencies`, preserves sync-to-sync edges in
//     `sync_node_links`, and surfaces implicit periodic deadlines, sporadic
//     jitter, per-task overrun/queue_depth, and `task_place_capacity > 1`.
//   - `populate_analysis_diagnostics_result` always delegates to
//     `build_analysis_diagnostics_result_json(result)` (including skipped runs).
// ============================================================================

#include "io/json_writers.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/platform.h"
#include "io/static_analysis_json.h"
#include "lower/policy_priorities.h"
#include "model/tdg/policy.h"

namespace ptpn::io
{

namespace
{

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

/// Formats a task's execution segments (explicit `segments` or legacy `2k + 1`
/// LIFO nested-lock `time` intervals) for `ptpn inspect`.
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
    const std::size_t k = task.locks.size();
    for (std::size_t i = 0; i < eff_time.size(); ++i)
    {
        if (i > 0)
        {
            out << " | ";
        }
        if (k > 0)
        {
            // Legacy k-lock LIFO nesting invariant (mirrors lower/lower.cpp):
            //   - segment 0: pre-critical (no locks held)
            //   - segment j (1 <= j <= k): holds {L_0, ..., L_{j-1}} (entering L_{j-1})
            //   - segment 2k - j (1 <= j < k): holds {L_0, ..., L_{j-1}} (after releasing L_j)
            //   - segment 2k: post-critical (no locks held)
            if (i == 0)
            {
                out << "pre-critical ";
            }
            else if (i == 2 * k)
            {
                out << "post-critical ";
            }
            else if (i < 2 * k)
            {
                const std::size_t depth = std::min(i, 2 * k - i);
                if (k == 1 && depth == 1)
                {
                    out << task.locks[0] << " critical section ";
                }
                else
                {
                    std::vector<std::string> held(task.locks.begin(),
                                                  task.locks.begin() + static_cast<std::ptrdiff_t>(depth));
                    out << "holding {" << join_strings(held, ", ") << "} ";
                    if (i > k)
                    {
                        out << "(after releasing " << task.locks[depth] << ") ";
                    }
                }
            }
            else
            {
                out << "segment " << i << " ";
            }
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

/// Collects all functional incoming/outgoing neighbors of sync vertex `node_id`
/// (including edges connecting two sync nodes, while skipping dashed, self-loop,
/// and non-blocking dataflow edges).
SyncNodeLinks sync_node_links(const tdg::Graph &graph, std::string_view node_id)
{
    SyncNodeLinks links;
    for (const tdg::EdgeSpec &edge : graph.edges)
    {
        if (edge.is_dashed() || edge.is_self_loop() || edge.is_non_blocking_dataflow())
        {
            continue;
        }
        if (edge.target == node_id)
        {
            links.inputs.push_back(edge.source);
        }
        if (edge.source == node_id)
        {
            links.outputs.push_back(edge.target);
        }
    }
    return links;
}

} // namespace

// ---------------------------------------------------------------------------
// JSON string/file export wrappers (all backed by nlohmann::ordered_json)
// ---------------------------------------------------------------------------

std::string format_periodic_noncompletion_json(const verify::MetricsReport &report)
{
    return build_periodic_noncompletion_json(report).dump();
}

std::string format_metrics_json(const verify::MetricsReport &report)
{
    return build_metrics_json(report).dump(2) + "\n";
}

bool write_metrics_json(const verify::MetricsReport &report, const std::string &path)
{
    return write_text_file(path, format_metrics_json(report));
}

std::string format_telemetry_json(const verify::MetricsReport &report)
{
    return build_telemetry_json(report).dump(2) + "\n";
}

bool write_telemetry_json(const verify::MetricsReport &report, const std::string &path)
{
    return write_text_file(path, format_telemetry_json(report));
}

std::string format_wcet_json(const tdg::Graph &graph)
{
    return build_wcet_json(graph).dump(2) + "\n";
}

bool write_wcet_json(const tdg::Graph &graph, const std::string &path)
{
    return write_text_file(path, format_wcet_json(graph));
}

std::string format_allocation_json(const verify::AllocationReport &report)
{
    return build_allocation_json(report).dump(2) + "\n";
}

bool write_allocation_json(const verify::AllocationReport &report, const std::string &path)
{
    return write_text_file(path, format_allocation_json(report));
}

void populate_check_diagnostics_result(Diagnostics &diagnostics, const tdg::Graph &graph)
{
    diagnostics.set_result_json(build_check_diagnostics_result_json(graph).dump());
}

void populate_inspect_diagnostics_result(Diagnostics &diagnostics, std::string_view description)
{
    diagnostics.set_result_json(build_inspect_diagnostics_result_json(description).dump());
}

void populate_explain_diagnostics_result(Diagnostics &diagnostics, std::span<const DiagnosticCodeInfo> codes)
{
    diagnostics.set_result_json(build_explain_diagnostics_result_json(codes).dump());
}

void populate_allocation_diagnostics_result(Diagnostics &diagnostics, const verify::AllocationReport &report)
{
    diagnostics.set_result_json(build_allocation_diagnostics_result_json(report).dump());
}

void populate_analysis_diagnostics_result(Diagnostics &diagnostics, const verify::AnalysisWorkflowResult &result)
{
    diagnostics.set_result_json(build_analysis_diagnostics_result_json(result).dump());
}

std::string format_diagnostics_json(const Diagnostics &diagnostics, bool pretty)
{
    return build_diagnostics_envelope_json(diagnostics).dump(pretty ? 2 : -1) + "\n";
}

bool write_diagnostics_json(const Diagnostics &diagnostics, const std::string &path)
{
    return write_text_file(path, format_diagnostics_json(diagnostics, true));
}

// ---------------------------------------------------------------------------
// Human-readable text formatters
// ---------------------------------------------------------------------------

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
    if (graph.platform.task_place_capacity > 1)
    {
        out << ", task_place_capacity " << graph.platform.task_place_capacity;
    }
    if (graph.platform.has_overrun_policy || graph.platform.queue_depth.has_value() ||
        graph.platform.task_place_capacity > 1)
    {
        const tdg::OverrunPolicy display_overrun =
            graph.platform.has_overrun_policy
                ? graph.platform.overrun_policy
                : ((graph.platform.queue_depth.value_or(1) > 1 || graph.platform.task_place_capacity > 1)
                       ? tdg::OverrunPolicy::Queue
                       : tdg::OverrunPolicy::Drop);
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
        if (task->overrun_policy.has_value() || task->queue_depth.has_value())
        {
            const tdg::OverrunPolicy task_overrun = graph.effective_overrun_policy(*task);
            out << ", overrun=" << tdg::to_string(task_overrun);
            if (task->queue_depth.has_value())
            {
                out << "(depth=" << *task->queue_depth << ")";
            }
            else if (task_overrun == tdg::OverrunPolicy::Queue)
            {
                out << "(depth=" << graph.effective_place_capacity(*task) << ")";
            }
        }
        out << "\n";
        if (task->deadline > 0)
        {
            out << "    deadline " << task->deadline << " (relative to release)\n";
        }
        else if (per != nullptr && per->period > 0)
        {
            out << "    deadline " << per->period << " (implicit = " << (per->sporadic ? "min_inter_arrival" : "period")
                << ", relative to release)\n";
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
            else if (periodic->offset > 0 || periodic->jitter > 0)
            {
                desc += " (";
                if (periodic->offset > 0)
                {
                    desc += "offset " + std::to_string(periodic->offset);
                    if (periodic->jitter > 0)
                    {
                        desc += ", ";
                    }
                }
                if (periodic->jitter > 0)
                {
                    desc += "jitter [0, " + std::to_string(periodic->jitter) + "]";
                }
                desc += ")";
            }
            sources.push_back(std::move(desc));
        }
        for (const tdg::EdgeSpec &edge : graph.edges)
        {
            if (edge.is_dashed() || edge.target != task->id || edge.source == task->id ||
                edge.is_non_blocking_dataflow())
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
        if (edge.is_dashed())
        {
            continue;
        }
        const bool src_sync = is_sync_node_id(graph, edge.source);
        const bool dst_sync = is_sync_node_id(graph, edge.target);
        if (src_sync || dst_sync)
        {
            const auto emit_sync = [&](const std::string &node) {
                if (!reported_sync.insert(node).second)
                {
                    return;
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
            };
            if (src_sync)
            {
                emit_sync(edge.source);
            }
            if (dst_sync)
            {
                emit_sync(edge.target);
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
                return !e.is_dashed() && !e.is_self_loop() && e.target == target && e.kind == tdg::EdgeKind::Channel;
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
