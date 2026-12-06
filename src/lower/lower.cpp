#include "lower/lower.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower/policy_priorities.h"

// Minimal Isomorphic Lowering (L_min):
// Translates a validated tdg::Graph into a pure petri::Net paired with a
// semantic LoweringTrace. Key invariants:
//   - Uncontended 1-segment tasks lower to 1 ready place + 1 exec transition.
//   - Zero-delay [0,0] precedence edges fuse directly onto producer post-arcs.
//   - Pure [0,0] fork/join sync nodes collapse losslessly into arcs/conjunctive entries.
//   - Nested locks expand a task into 2*k+1 segments with explicit req/hold spans.
//   - Core capacity is enforced natively via Net::core_parallelism_ (no CPU places).

namespace ptpn::lower
{

namespace
{

petri::TimeInterval immediate_interval()
{
    return petri::TimeInterval(0, 0);
}

struct SupportedClassFeatures
{
    bool independent_tasks = false;
    bool allow_dependencies = false;
    bool requires_deadline_or_period = false;
    bool requires_deterministic_segments = false;
    bool single_job_chain = false;
};

const SupportedClassFeatures *supported_class_features(tdg::SchedulePolicy policy)
{
    static const std::map<tdg::SchedulePolicy, SupportedClassFeatures> table = [] {
        SupportedClassFeatures edf;
        edf.independent_tasks = true;
        edf.allow_dependencies = true;
        edf.requires_deadline_or_period = true;

        SupportedClassFeatures fifo;
        fifo.independent_tasks = true;

        SupportedClassFeatures llf = edf;
        llf.requires_deterministic_segments = true;

        SupportedClassFeatures locks;
        locks.single_job_chain = true;

        return std::map<tdg::SchedulePolicy, SupportedClassFeatures>{
            {tdg::SchedulePolicy::Edf, edf},   {tdg::SchedulePolicy::Fifo, fifo}, {tdg::SchedulePolicy::Llf, llf},
            {tdg::SchedulePolicy::Pip, locks}, {tdg::SchedulePolicy::Pcp, locks}, {tdg::SchedulePolicy::Srp, locks}};
    }();
    const auto it = table.find(policy);
    return it == table.end() ? nullptr : &it->second;
}

void validate_independent_tasks_for_policy(const tdg::Graph &graph, const std::string &name,
                                           tdg::SchedulePolicy target_policy, const SupportedClassFeatures &features)
{
    if (graph.platform.num_cpus < 1)
    {
        throw UnsupportedClassError(
            name + " requires num_cpus >= 1; configuration has num_cpus = " + std::to_string(graph.platform.num_cpus),
            "config:num_cpus");
    }
    if (graph.platform.cores_per_cpu != 1)
    {
        throw UnsupportedClassError(name + " requires cores_per_cpu == 1 (one running job per real core), got " +
                                        std::to_string(graph.platform.cores_per_cpu),
                                    "config:cores_per_cpu");
    }
    if (graph.platform.task_place_capacity != 1)
    {
        throw UnsupportedClassError(name + " requires task_place_capacity == 1 (one in-flight job per task), got " +
                                        std::to_string(graph.platform.task_place_capacity),
                                    "config:task_place_capacity");
    }

    std::map<std::string, int> period_of;
    for (const tdg::PeriodicBinding &binding : graph.periodic_bindings)
    {
        if (binding.period <= 0)
        {
            throw UnsupportedClassError(name + " requires a positive period for periodic task '" + binding.task +
                                            "', got " + std::to_string(binding.period),
                                        "task:" + binding.task);
        }
        period_of[binding.task] = binding.period;
    }

    std::set<std::string> started;
    for (const tdg::StartBinding &start : graph.start_bindings)
    {
        if (start.tokens < 0 || start.tokens > 1)
        {
            throw UnsupportedClassError(name + " requires at most one initial job per task; start binding for '" +
                                            start.task + "' requests " + std::to_string(start.tokens) + " tokens",
                                        "task:" + start.task);
        }
        if (start.tokens == 1)
        {
            started.insert(start.task);
        }
    }

    std::set<std::string> has_incoming_edge;
    for (const tdg::EdgeSpec &edge : graph.edges)
    {
        if (!edge.is_self_loop() && !edge.is_dashed())
        {
            has_incoming_edge.insert(edge.target);
        }
    }

    for (const tdg::Node &node : graph.nodes())
    {
        if (const auto *sync = tdg::as_sync(node))
        {
            if (!features.allow_dependencies)
            {
                if (graph.policy == target_policy && graph.core_policies.empty())
                {
                    throw UnsupportedClassError(
                        name + " supported class does not include fork/join nodes: " + tdg::node_id(node),
                        "node:" + tdg::node_id(node));
                }
            }
            else if (sync->has_core && sync->core >= 0 && graph.policy_for_core(sync->core) == target_policy)
            {
                throw UnsupportedClassError(
                    name + " supported class does not include core-bound fork/join nodes: " + tdg::node_id(node),
                    "node:" + tdg::node_id(node));
            }
            continue;
        }
        const auto *task = tdg::as_task(node);
        if (task == nullptr || graph.policy_for_core(task->core) != target_policy)
        {
            continue;
        }
        if (task->core < 0 || task->core >= graph.platform.num_cpus)
        {
            throw UnsupportedClassError(name + " task '" + task->id + "' is bound to core " +
                                            std::to_string(task->core) + " outside [0, " +
                                            std::to_string(graph.platform.num_cpus) + ")",
                                        "task:" + task->id);
        }
        if (!task->locks.empty())
        {
            throw UnsupportedClassError(name + " supported class does not include locks; task '" + task->id +
                                            "' declares locks",
                                        "task:" + task->id);
        }
        const auto period_it = period_of.find(task->id);
        const int period = period_it == period_of.end() ? 0 : period_it->second;
        if (features.requires_deadline_or_period && task->deadline <= 0 && period <= 0)
        {
            throw UnsupportedClassError(name + " requires a positive absolute deadline or period for task '" +
                                            task->id + "'",
                                        "task:" + task->id);
        }
        const bool has_dependency_release = features.allow_dependencies && has_incoming_edge.contains(task->id);
        if (period <= 0 && !started.contains(task->id) && !has_dependency_release)
        {
            throw UnsupportedClassError(name + " task '" + task->id +
                                            "' is neither periodic (released by _fire) nor started at time 0",
                                        "task:" + task->id);
        }
        if (!features.requires_deterministic_segments)
        {
            continue;
        }
        if (task->time.empty())
        {
            throw UnsupportedClassError(name + " task '" + task->id + "' has no execution segments",
                                        "task:" + task->id);
        }
        for (const tdg::TimeSegment &seg : task->time)
        {
            if (seg.min != seg.max)
            {
                throw UnsupportedClassError(
                    name + " supports only deterministic execution segments (earliest == latest); task '" + task->id +
                        "' has an interval [" + std::to_string(seg.min) + ", " + std::to_string(seg.max) + "]",
                    "task:" + task->id);
            }
            if (seg.min < 0)
            {
                throw UnsupportedClassError(name + " requires non-negative execution times; task '" + task->id +
                                                "' has segment [" + std::to_string(seg.min) + ", " +
                                                std::to_string(seg.max) + "]",
                                            "task:" + task->id);
            }
        }
    }

    if (!features.allow_dependencies)
    {
        for (const tdg::EdgeSpec &edge : graph.edges)
        {
            if (edge.is_self_loop() || edge.is_dashed())
            {
                continue;
            }
            const tdg::Node *src = graph.find_node(edge.source);
            const tdg::Node *dst = graph.find_node(edge.target);
            if (src != nullptr && dst != nullptr)
            {
                const auto *dst_task = tdg::as_task(*dst);
                const auto *src_task = tdg::as_task(*src);
                if (src_task != nullptr && dst_task != nullptr &&
                    graph.policy_for_core(dst_task->core) == target_policy)
                {
                    throw UnsupportedClassError(
                        name + " supported class does not include dependency-driven releases: edge " + edge.source +
                            " -> " + edge.target + " connects two tasks (independent periodic/one-shot tasks only)",
                        "edge:" + edge.source + "->" + edge.target);
                }
            }
        }
    }
}

void validate_supported_class(const tdg::Graph &graph, tdg::SchedulePolicy policy,
                              const SupportedClassFeatures &features)
{
    const std::string name = tdg::to_string(policy);
    if (features.independent_tasks)
    {
        validate_independent_tasks_for_policy(graph, name, policy, features);
    }
    if (features.single_job_chain)
    {
        if (graph.platform.task_place_capacity != 1)
        {
            throw UnsupportedClassError(name + " requires task_place_capacity == 1 (one in-flight job per task), got " +
                                            std::to_string(graph.platform.task_place_capacity),
                                        "config:task_place_capacity");
        }
        for (const tdg::StartBinding &start : graph.start_bindings)
        {
            if (start.tokens < 0 || start.tokens > 1)
            {
                throw UnsupportedClassError(name + " requires at most one initial job per task; start binding for '" +
                                                start.task + "' requests " + std::to_string(start.tokens) + " tokens",
                                            "task:" + start.task);
            }
        }
    }
}

std::string trim(std::string_view text)
{
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos)
    {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(begin, end - begin + 1));
}

bool parse_time_bound(std::string_view token, int &out)
{
    const std::string value = trim(token);
    if (value.empty())
    {
        return false;
    }
    if (value == "inf" || value == "+inf" || value == "∞" || value == "*")
    {
        out = kInfTime;
        return true;
    }
    try
    {
        std::size_t consumed = 0;
        const long parsed = std::stol(value, &consumed);
        if (consumed != value.size() || parsed < 0)
        {
            return false;
        }
        out = static_cast<int>(parsed);
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}

petri::TimeInterval parse_edge_interval(std::string_view label, std::string_view source_name,
                                        std::string_view target_name)
{
    std::string body = trim(label);
    if (!body.empty() && (body.front() == '[' || body.front() == '(') && (body.back() == ']' || body.back() == ')'))
    {
        body = trim(std::string_view(body).substr(1, body.size() - 2));
    }
    if (body.empty())
    {
        return immediate_interval();
    }

    const auto comma = body.find(',');
    int earliest = 0;
    int latest = 0;
    bool ok = false;
    if (comma == std::string::npos)
    {
        ok = parse_time_bound(body, earliest);
        latest = earliest;
    }
    else
    {
        ok = parse_time_bound(std::string_view(body).substr(0, comma), earliest) &&
             parse_time_bound(std::string_view(body).substr(comma + 1), latest);
    }

    if (!ok || earliest == kInfTime || (latest != kInfTime && latest < earliest))
    {
        spdlog::warn("[LOWER] Invalid time label '{}' on edge {} -> {}; using [0, 0]", label, source_name, target_name);
        return immediate_interval();
    }
    return petri::TimeInterval(earliest, latest);
}

bool is_zero_interval(const petri::TimeInterval &interval) noexcept
{
    return !interval.left_open && !interval.right_open && interval.earliest == 0 && interval.latest == 0;
}

// Determines whether segment `seg_idx` of `task` executes while holding any spinlock.
// Locks are acquired in order j=0..k-1 and released in strict LIFO order, so lock j
// spans segments [j + 1, 2*k - 1 - j].
bool is_spin_segment(const tdg::Graph &graph, const tdg::TaskSpec &task, std::size_t seg_idx)
{
    const std::size_t k = task.locks.size();
    for (std::size_t j = 0; j < k; ++j)
    {
        if (graph.lock_kind_of(task.locks[j]) != tdg::LockKind::Spin)
        {
            continue;
        }
        // Lock j is held over execution segments [j + 1, 2*k - 1 - j] (inclusive).
        if (seg_idx >= j + 1 && seg_idx <= 2 * k - 1 - j)
        {
            return true;
        }
    }
    return false;
}

// Resolves segment suspendability (T_S vs T_NS) using spinlock non-preemption first,
// then segment override, task override, and finally core policy defaults.
bool segment_suspendable(const tdg::Graph &graph, const tdg::TaskSpec &task, std::size_t seg_idx)
{
    if (is_spin_segment(graph, task, seg_idx))
    {
        return false;
    }
    if (task.time[seg_idx].preemptible.has_value())
    {
        return *task.time[seg_idx].preemptible;
    }
    if (task.preemptible.has_value())
    {
        return *task.preemptible;
    }
    const tdg::SchedulePolicy core_policy = graph.policy_for_core(task.core);
    if (core_policy == tdg::SchedulePolicy::Fifo || core_policy == tdg::SchedulePolicy::Unknown)
    {
        return false;
    }
    return true;
}

struct TaskLoweringRecord
{
    const tdg::TaskSpec *spec = nullptr;
    std::vector<PlaceId> entry_places;
    std::vector<TransitionId> exec_transitions;
    std::optional<PlaceId> branch_place;
    TaskTrace trace;
};

// Lowers a single TDG task into a chain of `2*k + 1` timed execution transitions
// interleaved with `[0,0]` lock-acquire transitions for `k` nested locks.
// Tasks fed by an AND-join allocate `conjunctive_inputs` separate entry places that
// all feed the first execution segment.
TaskLoweringRecord lower_minimal_task(petri::Net &net, const tdg::Graph &graph, const tdg::TaskSpec &task,
                                      std::size_t conjunctive_inputs, int task_place_capacity, int period)
{
    if (task.time.empty())
    {
        throw std::runtime_error("Task has no execution segments: " + task.id);
    }
    if (task.time.size() != 2 * task.locks.size() + 1)
    {
        throw std::runtime_error("Task segment count does not match 2*locks+1 for: " + task.id);
    }

    TaskLoweringRecord record;
    record.spec = &task;

    TaskTrace &tr = record.trace;
    tr.name = task.id;
    tr.core = task.core;
    tr.priority = task.priority;
    tr.period = period;
    tr.deadline = task.deadline > 0 ? task.deadline : period;
    tr.locks = task.locks;

    const int capacity = task_place_capacity;
    const bool saturate = true;

    const std::size_t entry_count = std::max<std::size_t>(1, conjunctive_inputs);
    for (std::size_t i = 0; i < entry_count; ++i)
    {
        const std::string name = entry_count == 1 ? (task.id + "_ready") : (task.id + "_in_" + std::to_string(i + 1));
        const PlaceId ep = net.add_place(name, capacity, saturate);
        record.entry_places.push_back(ep);
        tr.entry_places.push_back(ep);
        tr.all_places.push_back(ep);
        tr.in_flight_places.push_back(ep);
    }
    tr.entry_place = record.entry_places.front();
    tr.exit_place = kInvalidPlace; // Sink/completion is transition-event-based in L_min.

    const std::size_t k = task.locks.size();
    std::vector<PlaceId> req_places(k, kInvalidPlace);
    std::vector<TransitionId> acq_transitions(k, kInvalidTransition);
    std::vector<std::vector<PlaceId>> active_hold_stack;

    PlaceId current_place = record.entry_places.front();

    for (std::size_t seg_idx = 0; seg_idx < task.time.size(); ++seg_idx)
    {
        const tdg::TimeSegment &seg = task.time[seg_idx];
        tr.bcet += seg.min;
        tr.wcet += seg.max;

        const std::string exec_name =
            task.time.size() == 1 ? (task.id + "_exec") : (task.id + "_exec_" + std::to_string(seg_idx + 1));
        const bool susp = segment_suspendable(graph, task, seg_idx);
        const int seg_prio = seg.priority.value_or(task.priority);
        const TransitionId exec =
            net.add_transition(exec_name, petri::TimeInterval(seg.min, seg.max), seg_prio, task.core, susp);

        if (seg_idx == 0)
        {
            for (const PlaceId ep : record.entry_places)
            {
                net.set_pre_arc(ep, exec, 1);
            }
        }
        else
        {
            net.set_pre_arc(current_place, exec, 1);
        }

        record.exec_transitions.push_back(exec);
        tr.exec_transitions.push_back(exec);
        tr.all_transitions.push_back(exec);

        const bool is_last = (seg_idx + 1 == task.time.size());
        if (seg_idx < k)
        {
            // Acquire lock j = seg_idx after this segment completes.
            const PlaceId req_place =
                net.add_place(task.id + "_req_" + std::to_string(seg_idx + 1), capacity, saturate);
            const TransitionId acq =
                net.add_transition(task.id + "_acq_" + std::to_string(seg_idx + 1), immediate_interval(), task.priority,
                                   task.core, /*suspendable=*/false);
            const PlaceId hold_place =
                net.add_place(task.id + "_hold_" + std::to_string(seg_idx + 1), capacity, saturate);

            net.set_post_arc(exec, req_place, 1);
            net.set_pre_arc(req_place, acq, 1);
            net.set_post_arc(acq, hold_place, 1);

            req_places[seg_idx] = req_place;
            acq_transitions[seg_idx] = acq;
            active_hold_stack.push_back({hold_place});
            // Every previously acquired outer lock is also held at req_place and hold_place.
            for (std::size_t outer = 0; outer < seg_idx; ++outer)
            {
                active_hold_stack[outer].push_back(req_place);
                active_hold_stack[outer].push_back(hold_place);
            }

            tr.all_places.push_back(req_place);
            tr.all_places.push_back(hold_place);
            tr.in_flight_places.push_back(req_place);
            tr.in_flight_places.push_back(hold_place);
            tr.admitted_places.push_back(req_place);
            tr.admitted_places.push_back(hold_place);
            tr.all_transitions.push_back(acq);

            current_place = hold_place;
        }
        else if (!is_last)
        {
            // Releases lock j = 2*k - 1 - seg_idx upon completion of this segment.
            const PlaceId seg_done =
                net.add_place(task.id + "_seg_" + std::to_string(seg_idx + 1) + "_done", capacity, saturate);
            net.set_post_arc(exec, seg_done, 1);
            // Any still-held outer locks remain held in seg_done.
            const std::size_t releasing_lock = 2 * k - 1 - seg_idx;
            for (std::size_t outer = 0; outer < releasing_lock; ++outer)
            {
                active_hold_stack[outer].push_back(seg_done);
            }

            tr.all_places.push_back(seg_done);
            tr.in_flight_places.push_back(seg_done);
            tr.admitted_places.push_back(seg_done);
            current_place = seg_done;
        }
        else
        {
            // Final segment: transition itself is the completion/sink event.
            tr.completion_transitions.push_back(exec);
        }
    }

    for (std::size_t j = 0; j < k; ++j)
    {
        const std::size_t release_seg = 2 * k - 1 - j;
        LockSpanTrace span;
        span.lock_name = task.locks[j];
        span.is_spin = (graph.lock_kind_of(task.locks[j]) == tdg::LockKind::Spin);
        span.request_places.push_back(req_places[j]);
        span.acquire_transitions.push_back(acq_transitions[j]);
        span.hold_places = std::move(active_hold_stack[j]);
        span.release_transitions.push_back(record.exec_transitions[release_seg]);
        tr.lock_spans.push_back(std::move(span));
    }

    return record;
}

std::optional<std::string> unsupported_subject(const std::string &message, tdg::SchedulePolicy policy)
{
    const auto quoted_after = [&](std::string_view marker) -> std::optional<std::string> {
        const auto pos = message.find(marker);
        if (pos == std::string::npos)
        {
            return std::nullopt;
        }
        const auto start = pos + marker.size();
        const auto end = message.find('\'', start);
        if (end == std::string::npos)
        {
            return std::nullopt;
        }
        return message.substr(start, end - start);
    };

    if (auto task = quoted_after("task '"); task.has_value())
    {
        return "task:" + *task;
    }
    if (auto task = quoted_after("start binding for '"); task.has_value())
    {
        return "task:" + *task;
    }
    const std::string_view fork_marker = "fork/join nodes: ";
    if (const auto pos = message.find(fork_marker); pos != std::string::npos)
    {
        return "node:" + message.substr(pos + fork_marker.size());
    }
    const std::string_view edge_marker = "releases: edge ";
    if (const auto pos = message.find(edge_marker); pos != std::string::npos)
    {
        std::string edge = message.substr(pos + edge_marker.size());
        if (const auto stop = edge.find(" connects"); stop != std::string::npos)
        {
            edge = edge.substr(0, stop);
        }
        std::erase(edge, ' ');
        return "edge:" + edge;
    }
    return "policy:" + tdg::to_string(policy);
}

} // namespace

LoweredSystem lower_tdg(const tdg::Graph &graph, const LowerOptions &options)
{
    tdg::Graph configured = graph;
    if (options.policy_override.has_value())
    {
        configured.policy = *options.policy_override;
        configured.core_policies.clear();
    }
    configured = resolve_policy_priorities(configured);

    std::set<tdg::SchedulePolicy> active_policies{configured.policy};
    for (const auto &[core, pol] : configured.core_policies)
    {
        (void)core;
        active_policies.insert(pol);
    }
    for (const tdg::SchedulePolicy pol : active_policies)
    {
        if (const SupportedClassFeatures *supported = supported_class_features(pol); supported != nullptr)
        {
            validate_supported_class(configured, pol, *supported);
        }
    }

    LoweredSystem out;
    out.net.set_tie_mode(options.tie_mode);
    out.trace.policy = configured.policy;
    out.trace.core_policies = configured.core_policies;
    for (const tdg::EndToEndChain &chain : configured.chains)
    {
        out.trace.chains.push_back(ChainTrace{chain.id, chain.tasks, chain.deadline, chain.has_deadline});
    }

    // Gather active directed edges (non-self, non-dashed).
    std::vector<const tdg::EdgeSpec *> active_edges;
    std::unordered_map<std::string, std::vector<const tdg::EdgeSpec *>> in_edges;
    std::unordered_map<std::string, std::vector<const tdg::EdgeSpec *>> out_edges;
    for (const tdg::EdgeSpec &edge : configured.edges)
    {
        if (edge.is_self_loop() || edge.is_dashed())
        {
            continue;
        }
        active_edges.push_back(&edge);
        out_edges[edge.source].push_back(&edge);
        in_edges[edge.target].push_back(&edge);
    }

    std::set<std::string> started_or_periodic;
    for (const tdg::StartBinding &b : configured.start_bindings)
    {
        if (b.tokens > 0)
        {
            started_or_periodic.insert(b.task);
        }
    }
    for (const tdg::PeriodicBinding &b : configured.periodic_bindings)
    {
        started_or_periodic.insert(b.task);
    }

    // Determine which explicit fork/join nodes collapse losslessly into direct arcs / conjunctive entries.
    std::unordered_set<std::string> collapsed_forks;
    std::unordered_set<std::string> collapsed_joins;
    std::unordered_map<std::string, std::string> collapsed_join_target;

    for (const tdg::Node &node : configured.nodes())
    {
        const auto *sync = tdg::as_sync(node);
        if (sync == nullptr)
        {
            continue;
        }
        const bool zero_ctrl =
            sync->time.min == 0 && sync->time.max == 0 && (!sync->has_core || sync->core == kControlCore);
        if (!zero_ctrl)
        {
            continue;
        }
        const auto &ins = in_edges[sync->id];
        const auto &outs = out_edges[sync->id];
        if (sync->kind == tdg::SyncNodeSpec::Kind::Fork)
        {
            if (ins.size() == 1 && !outs.empty())
            {
                const auto *src_node = configured.find_node(ins.front()->source);
                const bool src_is_task = src_node != nullptr && tdg::as_task(*src_node) != nullptr;
                const bool in_zero =
                    ins.front()->kind == tdg::EdgeKind::Precedence &&
                    is_zero_interval(parse_edge_interval(ins.front()->label, ins.front()->source, sync->id));
                bool all_out_ok = true;
                for (const auto *oe : outs)
                {
                    const auto *dst_node = configured.find_node(oe->target);
                    if (dst_node == nullptr || tdg::as_task(*dst_node) == nullptr ||
                        oe->kind != tdg::EdgeKind::Precedence ||
                        !is_zero_interval(parse_edge_interval(oe->label, sync->id, oe->target)))
                    {
                        all_out_ok = false;
                        break;
                    }
                }
                if (src_is_task && in_zero && all_out_ok)
                {
                    collapsed_forks.insert(sync->id);
                }
            }
        }
        else if (sync->kind == tdg::SyncNodeSpec::Kind::Join)
        {
            if (!ins.empty() && outs.size() == 1)
            {
                const auto *oe = outs.front();
                const auto *dst_node = configured.find_node(oe->target);
                const auto *dst_task = dst_node != nullptr ? tdg::as_task(*dst_node) : nullptr;
                const bool out_zero = oe->kind == tdg::EdgeKind::Precedence &&
                                      is_zero_interval(parse_edge_interval(oe->label, sync->id, oe->target));
                const bool dst_clean = dst_task != nullptr && in_edges[dst_task->id].size() == 1 &&
                                       !started_or_periodic.contains(dst_task->id);
                bool all_in_ok = true;
                for (const auto *ie : ins)
                {
                    const auto *src_node = configured.find_node(ie->source);
                    if (src_node == nullptr || tdg::as_task(*src_node) == nullptr ||
                        ie->kind != tdg::EdgeKind::Precedence ||
                        !is_zero_interval(parse_edge_interval(ie->label, ie->source, sync->id)))
                    {
                        all_in_ok = false;
                        break;
                    }
                }
                if (out_zero && dst_clean && all_in_ok)
                {
                    collapsed_joins.insert(sync->id);
                    collapsed_join_target[dst_task->id] = sync->id;
                }
            }
        }
    }

    // Stage 1: Lower tasks and non-collapsed sync nodes in deterministic declaration order.
    std::size_t node_index = 0;
    std::unordered_map<std::string, TaskLoweringRecord> task_records;
    std::unordered_map<std::string, TransitionId> sync_transitions;
    std::unordered_map<std::string, PlaceId> sync_places;

    for (const tdg::Node &node : configured.nodes())
    {
        if (const auto *task = tdg::as_task(node))
        {
            std::size_t conjunctive_inputs = 1;
            if (const auto cj_it = collapsed_join_target.find(task->id); cj_it != collapsed_join_target.end())
            {
                conjunctive_inputs = std::max<std::size_t>(1, in_edges[cj_it->second].size());
            }
            else if (task->join_policy == tdg::JoinPolicy::And && in_edges[task->id].size() >= 2 &&
                     !started_or_periodic.contains(task->id))
            {
                conjunctive_inputs = in_edges[task->id].size();
            }
            TaskLoweringRecord record =
                lower_minimal_task(out.net, configured, *task, conjunctive_inputs,
                                   configured.platform.task_place_capacity, configured.period_of(task->id));
            out.trace.node_spans.emplace(task->id, std::make_pair(NetNodeRef::of(record.entry_places.front()),
                                                                  NetNodeRef::of(record.exec_transitions.back())));
            task_records.emplace(task->id, std::move(record));
        }
        else
        {
            const auto &sync = std::get<tdg::SyncNodeSpec>(node);
            if (collapsed_forks.contains(sync.id) || collapsed_joins.contains(sync.id))
            {
                continue;
            }
            if (sync.kind == tdg::SyncNodeSpec::Kind::Fork)
            {
                const TransitionId t = out.net.add_transition("Fork" + std::to_string(node_index++),
                                                              petri::TimeInterval(sync.time.min, sync.time.max),
                                                              sync.priority, sync.core, false);
                const NetNodeRef ref = NetNodeRef::of(t);
                out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
                sync_transitions.emplace(sync.id, t);
            }
            else if (sync.kind == tdg::SyncNodeSpec::Kind::Join)
            {
                const TransitionId t = out.net.add_transition("Join" + std::to_string(node_index++),
                                                              petri::TimeInterval(sync.time.min, sync.time.max),
                                                              sync.priority, sync.core, false);
                const NetNodeRef ref = NetNodeRef::of(t);
                out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
                sync_transitions.emplace(sync.id, t);
            }
            else
            {
                const PlaceId p = out.net.add_place("Empty" + std::to_string(node_index++), 1);
                const NetNodeRef ref = NetNodeRef::of(p);
                out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
                sync_places.emplace(sync.id, p);
            }
        }
    }

    // Track slot index for tasks with conjunctive AND-Join entry places.
    std::unordered_map<std::string, std::size_t> next_entry_slot;
    const auto allocate_target_place = [&](const std::string &target_id) -> PlaceId {
        if (auto t_it = task_records.find(target_id); t_it != task_records.end())
        {
            auto &slots = t_it->second.entry_places;
            std::size_t &idx = next_entry_slot[target_id];
            const PlaceId p = slots[std::min(idx, slots.size() - 1)];
            if (idx + 1 < slots.size())
            {
                ++idx;
            }
            return p;
        }
        if (auto p_it = sync_places.find(target_id); p_it != sync_places.end())
        {
            return p_it->second;
        }
        return kInvalidPlace;
    };

    // Stage 2: Lower directed non-dashed non-self edges.
    const auto connect_edge = [&](const std::string &src_id, const std::string &dst_id,
                                  const petri::TimeInterval &interval, tdg::EdgeKind kind) {
        const auto src_task_it = task_records.find(src_id);
        const auto dst_task_it = task_records.find(dst_id);
        const auto src_sync_t = sync_transitions.find(src_id);
        const auto dst_sync_t = sync_transitions.find(dst_id);
        const auto src_sync_p = sync_places.find(src_id);
        const auto dst_sync_p = sync_places.find(dst_id);

        const bool src_is_trans = (src_task_it != task_records.end()) || (src_sync_t != sync_transitions.end());
        const bool dst_is_trans = (dst_sync_t != sync_transitions.end());
        const bool src_is_place = (src_sync_p != sync_places.end());
        const bool dst_is_place = (dst_task_it != task_records.end()) || (dst_sync_p != sync_places.end());

        if ((!src_is_trans && !src_is_place) || (!dst_is_trans && !dst_is_place))
        {
            throw std::runtime_error("Node mapping not found for edge: " + src_id + " -> " + dst_id);
        }

        if (kind == tdg::EdgeKind::Branch && src_task_it != task_records.end() && dst_is_place)
        {
            TaskLoweringRecord &src_rec = src_task_it->second;
            const TransitionId src_last = src_rec.exec_transitions.back();
            if (!src_rec.branch_place.has_value())
            {
                const PlaceId bp = out.net.add_place(src_id + "_branch", configured.platform.task_place_capacity, true);
                out.net.set_post_arc(src_last, bp, 1);
                src_rec.branch_place = bp;
            }
            const PlaceId dst_p = allocate_target_place(dst_id);
            const TransitionId br = out.net.add_transition(
                src_id + "_branch_" + dst_id + "_" + std::to_string(node_index++), interval, 0, kControlCore, false);
            out.net.set_pre_arc(*src_rec.branch_place, br, 1);
            out.net.set_post_arc(br, dst_p, 1);
            return;
        }

        if (src_is_trans && dst_is_place)
        {
            const TransitionId src_t =
                (src_task_it != task_records.end()) ? src_task_it->second.exec_transitions.back() : src_sync_t->second;
            const PlaceId dst_p = allocate_target_place(dst_id);
            if (is_zero_interval(interval))
            {
                // Lossless zero-delay arc fusion directly onto the completion transition!
                out.net.set_post_arc(src_t, dst_p, 1);
            }
            else
            {
                const PlaceId buf =
                    out.net.add_place(src_id + "_to_" + dst_id + "_buf", configured.platform.task_place_capacity, true);
                const TransitionId bridge =
                    out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
                out.net.set_post_arc(src_t, buf, 1);
                out.net.set_pre_arc(buf, bridge, 1);
                out.net.set_post_arc(bridge, dst_p, 1);
            }
            return;
        }

        if (src_is_place && dst_is_trans)
        {
            out.net.set_pre_arc(src_sync_p->second, dst_sync_t->second, 1);
            return;
        }

        if (src_is_place && dst_is_place)
        {
            const PlaceId dst_p = allocate_target_place(dst_id);
            const TransitionId bridge =
                out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
            out.net.set_pre_arc(src_sync_p->second, bridge, 1);
            out.net.set_post_arc(bridge, dst_p, 1);
            return;
        }

        // Transition -> non-collapsed Fork/Join transition: insert a buffer place.
        const TransitionId src_t =
            (src_task_it != task_records.end()) ? src_task_it->second.exec_transitions.back() : src_sync_t->second;
        const TransitionId dst_t = dst_sync_t->second;
        const PlaceId buf =
            out.net.add_place(src_id + "_to_" + dst_id + "_buf", configured.platform.task_place_capacity, true);
        out.net.set_post_arc(src_t, buf, 1);
        if (is_zero_interval(interval))
        {
            out.net.set_pre_arc(buf, dst_t, 1);
        }
        else
        {
            const PlaceId buf2 =
                out.net.add_place(src_id + "_to_" + dst_id + "_ready", configured.platform.task_place_capacity, true);
            const TransitionId delay =
                out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
            out.net.set_pre_arc(buf, delay, 1);
            out.net.set_post_arc(delay, buf2, 1);
            out.net.set_pre_arc(buf2, dst_t, 1);
        }
    };

    // Wire collapsed forks first, then normal edges, then collapsed joins.
    for (const std::string &fork_id : collapsed_forks)
    {
        const std::string &src_id = in_edges[fork_id].front()->source;
        for (const auto *oe : out_edges[fork_id])
        {
            connect_edge(src_id, oe->target, immediate_interval(), tdg::EdgeKind::Precedence);
        }
    }
    for (const tdg::EdgeSpec *edge : active_edges)
    {
        if (collapsed_forks.contains(edge->source) || collapsed_forks.contains(edge->target) ||
            collapsed_joins.contains(edge->source) || collapsed_joins.contains(edge->target))
        {
            continue;
        }
        const petri::TimeInterval interval = parse_edge_interval(edge->label, edge->source, edge->target);
        connect_edge(edge->source, edge->target, interval, edge->kind);
    }
    for (const std::string &join_id : collapsed_joins)
    {
        const std::string &dst_id = out_edges[join_id].front()->target;
        for (const auto *ie : in_edges[join_id])
        {
            connect_edge(ie->source, dst_id, immediate_interval(), tdg::EdgeKind::Precedence);
        }
    }

    // Stage 3: Bindings (start markings, periodic/offset/jitter/sporadic releases).
    // Note: sink tasks naturally consume their tokens via empty post-arcs (no _consume needed).
    for (const tdg::StartBinding &start : configured.start_bindings)
    {
        const auto rec_it = task_records.find(start.task);
        if (rec_it == task_records.end())
        {
            const auto span_it = out.trace.node_spans.find(start.task);
            if (span_it != out.trace.node_spans.end() && start.tokens > 0 && span_it->second.first.is_place())
            {
                out.net.set_initial_marking(span_it->second.first.as_place(), start.tokens);
            }
            else
            {
                spdlog::warn("[LOWER] Start task not found in node map: {}", start.task);
            }
            continue;
        }
        if (start.tokens > 0)
        {
            for (const PlaceId ep : rec_it->second.entry_places)
            {
                out.net.set_initial_marking(ep, start.tokens);
            }
        }
    }

    for (const tdg::PeriodicBinding &periodic : configured.periodic_bindings)
    {
        const auto rec_it = task_records.find(periodic.task);
        if (rec_it == task_records.end())
        {
            spdlog::warn("[LOWER] Periodic task not found: {}", periodic.task);
            continue;
        }
        TaskTrace &tr = rec_it->second.trace;
        const PlaceId period_place = out.net.add_place(periodic.task + "_period", 1, /*saturate=*/true);
        const petri::TimeInterval fire_interval = periodic.sporadic
                                                      ? petri::TimeInterval(periodic.period, kInfTime)
                                                      : petri::TimeInterval(periodic.period, periodic.period);
        const TransitionId fire =
            out.net.add_transition(periodic.task + "_fire", fire_interval, 0, kControlCore, false);
        out.net.set_pre_arc(period_place, fire, 1);
        out.net.set_post_arc(fire, period_place, 1);
        tr.period_place = period_place;
        tr.periodic_transition = fire;
        tr.release_places.push_back(period_place);
        tr.release_transitions.push_back(fire);

        // Optional jitter stage between release and task entry.
        PlaceId release_target_place = kInvalidPlace;
        if (periodic.jitter > 0 && !periodic.sporadic)
        {
            const PlaceId jp =
                out.net.add_place(periodic.task + "_jitter_p", configured.platform.task_place_capacity, true);
            const TransitionId jt = out.net.add_transition(
                periodic.task + "_jitter", petri::TimeInterval(0, periodic.jitter), 0, kControlCore, false);
            out.net.set_pre_arc(jp, jt, 1);
            for (const PlaceId ep : rec_it->second.entry_places)
            {
                out.net.set_post_arc(jt, ep, 1);
            }
            tr.release_places.push_back(jp);
            tr.release_transitions.push_back(jt);
            out.net.set_post_arc(fire, jp, 1);
            release_target_place = jp;
        }
        else
        {
            for (const PlaceId ep : rec_it->second.entry_places)
            {
                out.net.set_post_arc(fire, ep, 1);
            }
        }

        if (periodic.offset > 0)
        {
            // Phase-shifted activation: first release at [offset, offset + jitter] (or [offset, inf) if sporadic).
            out.net.set_initial_marking(period_place, 0);
            const PlaceId op = out.net.add_place(periodic.task + "_offset_p", 1, /*saturate=*/true);
            const int off_max = periodic.sporadic ? kInfTime : (periodic.offset + periodic.jitter);
            const TransitionId ot = out.net.add_transition(
                periodic.task + "_offset_fire", petri::TimeInterval(periodic.offset, off_max), 0, kControlCore, false);
            out.net.set_initial_marking(op, 1);
            out.net.set_pre_arc(op, ot, 1);
            out.net.set_post_arc(ot, period_place, 1);
            if (release_target_place.is_valid())
            {
                out.net.set_post_arc(ot, release_target_place, 1);
            }
            else
            {
                for (const PlaceId ep : rec_it->second.entry_places)
                {
                    out.net.set_post_arc(ot, ep, 1);
                }
            }
            tr.release_places.push_back(op);
            tr.release_transitions.push_back(ot);
        }
        else
        {
            out.net.set_initial_marking(period_place, 1);
        }
    }

    // Stage 4: Core parallelism (native engine preemption & T_S / T_NS core-lock, zero CPU places)
    // and Lock places.
    for (int cpu = 0; cpu < configured.platform.num_cpus; ++cpu)
    {
        out.net.set_core_parallelism(cpu, configured.platform.cores_per_cpu);
    }

    const std::set<std::string> all_locks = configured.collect_all_locks();
    for (const std::string &lock_name : all_locks)
    {
        const PlaceId lock_place = out.net.add_place(lock_name, 1);
        out.net.set_initial_marking(lock_place, 1);
        out.trace.lock_places.emplace(lock_name, lock_place);
    }

    for (auto &[task_name, record] : task_records)
    {
        (void)task_name;
        for (LockSpanTrace &span : record.trace.lock_spans)
        {
            const auto lock_it = out.trace.lock_places.find(span.lock_name);
            if (lock_it == out.trace.lock_places.end())
            {
                throw std::runtime_error("Lock place not found: " + span.lock_name);
            }
            span.lock_place = lock_it->second;
            for (const TransitionId acq : span.acquire_transitions)
            {
                out.net.set_pre_arc(lock_it->second, acq, 1);
            }
            for (const TransitionId rel : span.release_transitions)
            {
                out.net.set_post_arc(rel, lock_it->second, 1);
            }
        }
    }

    // Finalize LoweringTrace in deterministic task-name order.
    out.trace.tasks.reserve(task_records.size());
    for (auto &[name, record] : task_records)
    {
        (void)name;
        out.trace.tasks.push_back(std::move(record.trace));
    }
    std::sort(out.trace.tasks.begin(), out.trace.tasks.end(),
              [](const TaskTrace &a, const TaskTrace &b) { return a.name < b.name; });
    out.trace.rebuild_index();

    if (options.verify_structure && !out.net.verify_structure())
    {
        spdlog::warn("[LOWER] Structure verification failed, continuing anyway");
    }

    return out;
}

Result<LoweredSystem> try_lower_tdg(const tdg::Graph &graph, const LowerOptions &options, Diagnostics *diagnostics)
{
    const tdg::SchedulePolicy effective_policy = options.policy_override.value_or(graph.policy);
    try
    {
        return Result<LoweredSystem>::success(lower_tdg(graph, options));
    }
    catch (const UnsupportedClassError &error)
    {
        spdlog::error("[LOWER] TDG lowering rejected by supported class: {}", error.what());
        if (diagnostics != nullptr)
        {
            const std::optional<std::string> subject =
                error.subject().has_value() ? error.subject() : unsupported_subject(error.what(), effective_policy);
            diagnostics->add("E-UNS-001", error.what(), subject, std::nullopt,
                             "simplify the model or choose a supported scheduling policy");
        }
        return Result<LoweredSystem>::failure(error.what());
    }
    catch (const std::exception &error)
    {
        spdlog::error("[LOWER] TDG lowering failed: {}", error.what());
        if (diagnostics != nullptr)
        {
            diagnostics->add("E-INT-003", error.what(), "policy:" + tdg::to_string(effective_policy), std::nullopt,
                             "this is an internal lowering failure; report it");
        }
        return Result<LoweredSystem>::failure(error.what());
    }
}

} // namespace ptpn::lower
