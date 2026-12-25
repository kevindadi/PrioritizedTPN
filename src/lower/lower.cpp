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
// semantic LoweringTrace across four stages:
//
// 1. Node conversion (TDG node -> P-T chain):
//    - 0-lock task:
//        <id>_ready (cap=kappa, sat=true) -> <id>_exec [a0, b0]
//        (sink tasks simply have an empty post-set; no synthetic _consume)
//    - k-lock task (2k+1 segments, LIFO lock release):
//        <id>_ready -> <id>_exec_1 -> <id>_req_1 -> <id>_acq_1 [0,0,susp=false]
//          -> <id>_hold_1 -> ... -> <id>_exec_{k+1} (rel L_k) -> <id>_seg_{k+1}_done
//          -> ... -> <id>_exec_{2k+1}
//        Lock j is held over segments [j+1, 2k-1-j]. Segment suspendability (T_S vs T_NS)
//        is forced false inside any spinlock span; else segment -> task -> core policy
//        (false for fifo/unknown, true otherwise).
//    - Explicit `segments` task (compute / suspend / acquire / release):
//        Lowers an arbitrary balanced step sequence into a linear P-T chain supporting
//        sequential/non-nested locks and off-CPU self-suspension (`suspend` transitions
//        run on kControlCore=-1, freeing the task's CPU core). Consecutive `release` steps
//        immediately following a `compute`/`suspend` fuse onto its post-arcs.
//    - Sync nodes (fork / join / empty):
//        Pure [0,0] control-only (core=-1) fork (Task -> fork -> Tasks) or join
//        (Tasks -> join -> clean Task) with [0,0] precedence edges collapses losslessly
//        into direct arcs / conjunctive entry places. Otherwise lowers to ForkN / JoinN
//        transitions or EmptyN place (cap=1).
//
// 2. Edge conversion (self-loops and dashed edges are ignored):
//    - Zero-delay [0,0] precedence: fused directly onto producer post-arcs (multi-edge = broadcast).
//    - Delayed [a,b] precedence: <src>_to_<dst>_buf -> <src>_to_<dst> ([a,b], core=-1) -> dst entry.
//    - XOR branch (kind="branch"): shared <src>_branch place -> competing <src>_branch_<dst>_<idx> (core=-1).
//    - Register dataflow (kind="dataflow"): non-blocking overwrite communication (zero places when
//      delay=[0,0]; optional decoupled <src>_reg_<dst>_tx -> _commit [a,b] monitor when delay>0).
//    - Bounded FIFO channel (kind="channel"): bounded buffer place (cap=buffer_size, M0=initial_tokens,
//      saturate=drop_on_full) with optional [a,b] transfer delay, tracking occupancy & overflow.
//    - AND-join (join_policy="and" or collapsed join): N entry places <id>_in_1..N feeding <id>_exec[_1].
//    - Non-collapsed sync/empty edges: insert _buf (and delay transition + _ready if non-zero).
//
// 3. Release & start bindings:
//    - start: sets M0 = start.tokens on each entry place of the task (or Empty place).
//    - periodic / sporadic: <id>_period (cap=1, sat=true) <-> <id>_fire ([P,P] or [P,inf), core=-1).
//        * jitter > 0 (periodic): routes through <id>_jitter_p -> <id>_jitter [0,J] -> entry.
//        * offset > 0: M0(<id>_period)=0, adds <id>_offset_p (M0=1) -> <id>_offset_fire
//          ([O,O] for periodic so _period stays phase-locked and jitter applies once; [O,inf) for sporadic).
//
// 4. Shared resources, heterogeneous cores, interrupts & native core attachment:
//    - Each resource gets one place <name> (cap=capacity, M0=initial_tokens; 1/1 for mutex/spin,
//      K/init for counting semaphores) pre-arced to <id>_acq_* and post-arced from releases.
//    - Heterogeneous core specs resolve per-core execution profiles / speed scaling, per-core
//      CRPD preemption_cost, per-core policies, and per-core parallelism via Net::set_core_parallelism.
//    - Hardware interrupts (is_isr=true) lower as task chains annotated with IRQ priority/maskable/
//      nested metadata in LoweringTrace, enforced by InterruptOverlayRule above all task policies.
//    - Tasks with preemption_cost > 0 attach per-segment recovery transitions on suspendable execs.
//    - Task transitions carry core=task.core and effective priority (RM/DM pre-resolved);
//      all control helpers (_fire/_jitter/_offset_fire/_to_/_branch_/_susp_) run on kControlCore (-1).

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
    for (int cpu = 0; cpu < graph.platform.num_cpus; ++cpu)
    {
        if (graph.policy_for_core(cpu) == target_policy && graph.core_capacity_of(cpu) != 1)
        {
            throw UnsupportedClassError(
                name + " requires core capacity == 1 (one running job per real core); core " + std::to_string(cpu) +
                    " has capacity " + std::to_string(graph.core_capacity_of(cpu)),
                "config:cores_per_cpu");
        }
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
        if (!edge.is_self_loop() && !edge.is_dashed() && !edge.is_non_blocking_dataflow())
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
        if (task == nullptr || task->is_isr || graph.policy_for_core(task->core) != target_policy)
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
        if (graph.effective_place_capacity(*task) != 1)
        {
            throw UnsupportedClassError(
                name + " requires unit task capacity (overrun_policy='drop' / queue_depth=1); task '" + task->id +
                    "' has capacity " + std::to_string(graph.effective_place_capacity(*task)),
                "task:" + task->id);
        }
        if (graph.effective_preemption_cost(*task) > 0)
        {
            throw UnsupportedClassError(
                name + " supported class does not support preemption_cost recovery transitions; task '" + task->id +
                    "' sets preemption_cost = " + std::to_string(graph.effective_preemption_cost(*task)),
                "task:" + task->id);
        }
        if (!graph.effective_used_locks(*task, task->core).empty())
        {
            throw UnsupportedClassError(name + " supported class does not include locks; task '" + task->id +
                                            "' declares locks",
                                        "task:" + task->id);
        }
        if (target_policy == tdg::SchedulePolicy::Fifo && graph.effective_has_suspend_segments(*task, task->core))
        {
            throw UnsupportedClassError(name + " supported class does not include self-suspension segments; task '" +
                                            task->id + "' declares suspend segments",
                                        "task:" + task->id);
        }
        const auto period_it = period_of.find(task->id);
        const int period = period_it == period_of.end() ? 0 : period_it->second;
        if (features.requires_deadline_or_period && task->deadline <= 0 && period <= 0)
        {
            throw UnsupportedClassError(name + " requires a positive relative deadline or period for task '" +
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
        if (task->uses_explicit_segments())
        {
            const std::vector<tdg::TaskSegment> eff_segs = graph.effective_segments_for_core(*task, task->core);
            std::size_t comp_cnt = 0;
            for (const tdg::TaskSegment &seg : eff_segs)
            {
                if (seg.kind != tdg::SegmentKind::Compute)
                {
                    continue;
                }
                ++comp_cnt;
                if (seg.min != seg.max)
                {
                    throw UnsupportedClassError(
                        name + " supports only deterministic execution segments (earliest == latest); task '" +
                            task->id + "' has an interval [" + std::to_string(seg.min) + ", " +
                            std::to_string(seg.max) + "]",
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
            if (comp_cnt == 0)
            {
                throw UnsupportedClassError(name + " task '" + task->id + "' has no compute segments",
                                            "task:" + task->id);
            }
            continue;
        }
        const std::vector<tdg::TimeSegment> eff_time = graph.effective_time_for_core(*task, task->core);
        if (eff_time.empty())
        {
            throw UnsupportedClassError(name + " task '" + task->id + "' has no execution segments",
                                        "task:" + task->id);
        }
        for (const tdg::TimeSegment &seg : eff_time)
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
            if (edge.is_self_loop() || edge.is_dashed() || edge.is_non_blocking_dataflow())
            {
                continue;
            }
            const tdg::Node *dst = graph.find_node(edge.target);
            if (dst != nullptr)
            {
                const auto *dst_task = tdg::as_task(*dst);
                if (dst_task != nullptr && !dst_task->is_isr && graph.policy_for_core(dst_task->core) == target_policy)
                {
                    throw UnsupportedClassError(
                        name + " supported class does not include dependency-driven releases: edge " + edge.source +
                            " -> " + edge.target + " targets a task on a " + name +
                            " core (independent periodic/one-shot tasks only)",
                        "edge:" + edge.source + "->" + edge.target);
                }
            }
        }
    }
    else
    {
        // EDF/LLF require unit saturating entry places and single-job task chains; reject
        // non-unit, non-saturating, or periodic-gated FIFO channels cleanly via UnsupportedClassError.
        for (const tdg::EdgeSpec &edge : graph.edges)
        {
            if (edge.is_self_loop() || edge.is_dashed() || edge.kind != tdg::EdgeKind::Channel)
            {
                continue;
            }
            const tdg::TaskSpec *dst_task = graph.find_task(edge.target);
            if (dst_task == nullptr || dst_task->is_isr || graph.policy_for_core(dst_task->core) != target_policy)
            {
                continue;
            }
            const int cap = edge.buffer_size.value_or(1);
            const bool drop_on_full =
                edge.overrun_policy.has_value() && *edge.overrun_policy == tdg::OverrunPolicy::Drop;
            if (cap != 1 || !drop_on_full || period_of.contains(dst_task->id))
            {
                throw UnsupportedClassError(
                    name + " supported class requires unit saturating channels (buffer_size=1, overrun_policy='drop') "
                           "on non-periodic consumers: channel " +
                        edge.source + " -> " + edge.target,
                    "edge:" + edge.source + "->" + edge.target);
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
        for (const tdg::Node &node : graph.nodes())
        {
            const auto *task = tdg::as_task(node);
            if (task != nullptr && graph.effective_place_capacity(*task) != 1)
            {
                throw UnsupportedClassError(name + " requires unit task capacity (one in-flight job per task); task '" +
                                                task->id + "' has capacity " +
                                                std::to_string(graph.effective_place_capacity(*task)),
                                            "task:" + task->id);
            }
        }
        for (const tdg::EdgeSpec &edge : graph.edges)
        {
            if (edge.is_self_loop() || edge.is_dashed() || edge.kind != tdg::EdgeKind::Channel)
            {
                continue;
            }
            if (edge.buffer_size.value_or(1) > 1)
            {
                throw UnsupportedClassError(
                    name + " requires unit task/channel capacity (buffer_size == 1); channel " + edge.source + " -> " +
                        edge.target + " has buffer_size " + std::to_string(*edge.buffer_size),
                    "edge:" + edge.source + "->" + edge.target);
            }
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
    bool left_open = false;
    bool right_open = false;
    if (!body.empty() && (body.front() == '[' || body.front() == '(') && (body.back() == ']' || body.back() == ')'))
    {
        left_open = (body.front() == '(');
        right_open = (body.back() == ')');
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
    try
    {
        return petri::TimeInterval(earliest, latest, left_open, right_open);
    }
    catch (const std::exception &)
    {
        spdlog::warn("[LOWER] Empty open time label '{}' on edge {} -> {}; using [0, 0]", label, source_name,
                     target_name);
        return immediate_interval();
    }
}

bool is_zero_interval(const petri::TimeInterval &interval) noexcept
{
    return !interval.left_open && !interval.right_open && interval.earliest == 0 && interval.latest == 0;
}

petri::TimeInterval resolve_edge_interval(const tdg::EdgeSpec &edge)
{
    if (edge.delay_min.has_value() || edge.delay_max.has_value())
    {
        const int dmin = edge.delay_min.value_or(0);
        const int dmax = edge.delay_max.value_or(dmin);
        return petri::TimeInterval(dmin, dmax);
    }
    return parse_edge_interval(edge.label, edge.source, edge.target);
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

bool is_irq_disabled_spin_segment(const tdg::Graph &graph, const tdg::TaskSpec &task, std::size_t seg_idx)
{
    const std::size_t k = task.locks.size();
    for (std::size_t j = 0; j < k; ++j)
    {
        if (!graph.lock_disables_irq(task.locks[j]))
        {
            continue;
        }
        if (seg_idx >= j + 1 && seg_idx <= 2 * k - 1 - j)
        {
            return true;
        }
    }
    return false;
}

// Resolves segment suspendability (T_S vs T_NS) using spinlock non-preemption first,
// then ISR nesting, segment override, task override, and finally core policy defaults.
bool segment_suspendable(const tdg::Graph &graph, const tdg::TaskSpec &task, const tdg::TimeSegment &seg,
                         std::size_t seg_idx)
{
    if (is_spin_segment(graph, task, seg_idx))
    {
        return false;
    }
    if (seg.disable_irq)
    {
        // Hardware IRQ-disabled critical sections disable timer/task preemption as well.
        return false;
    }
    if (task.is_isr)
    {
        return task.nested;
    }
    if (seg.preemptible.has_value())
    {
        return *seg.preemptible;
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

struct EntryPlaceConfig
{
    int capacity = 1;
    bool saturate = true;
    int initial_tokens = 0;
};

struct TaskLoweringRecord
{
    const tdg::TaskSpec *spec = nullptr;
    std::vector<PlaceId> entry_places;
    std::vector<TransitionId> exec_transitions;
    TransitionId first_transition = kInvalidTransition;
    TransitionId completion_transition = kInvalidTransition;
    std::optional<PlaceId> branch_place;
    TaskTrace trace;
};

// Lowers an explicit `TaskSpec::segments` sequence (compute / suspend / acquire / release)
// into a linear P-T chain supporting sequential/non-nested locks and off-CPU self-suspension.
TaskLoweringRecord lower_explicit_segments_task(petri::Net &net, const tdg::Graph &graph, const tdg::TaskSpec &task,
                                                const std::vector<EntryPlaceConfig> &entry_configs,
                                                int task_place_capacity, int period,
                                                std::vector<petri::ArcSpec> &pre_arcs,
                                                std::vector<petri::ArcSpec> &post_arcs)
{
    const std::vector<tdg::TaskSegment> eff_segments = graph.effective_segments_for_core(task, task.core);
    if (eff_segments.empty())
    {
        throw std::runtime_error("Task has empty explicit segments: " + task.id);
    }

    TaskLoweringRecord record;
    record.spec = &task;

    TaskTrace &tr = record.trace;
    tr.name = task.id;
    tr.core = task.core;
    tr.is_isr = task.is_isr;
    tr.irq_priority = graph.effective_irq_priority(task);
    tr.maskable = task.maskable;
    tr.nested = task.nested;
    tr.priority = task.is_isr ? tr.irq_priority : task.priority;
    tr.period = period;
    tr.deadline = task.deadline > 0 ? task.deadline : period;
    tr.preemption_cost = graph.effective_preemption_cost(task, task.core);
    tr.max_response_jitter = task.max_response_jitter;
    tr.max_suspension = task.max_suspension;
    tr.locks = graph.effective_used_locks(task, task.core);

    const int capacity = task_place_capacity;
    const bool saturate = true;

    const std::size_t entry_count = std::max<std::size_t>(1, entry_configs.size());
    for (std::size_t i = 0; i < entry_count; ++i)
    {
        const EntryPlaceConfig cfg = i < entry_configs.size() ? entry_configs[i] : EntryPlaceConfig{capacity, saturate, 0};
        const std::string name = entry_count == 1 ? (task.id + "_ready") : (task.id + "_in_" + std::to_string(i + 1));
        const PlaceId ep = net.add_place(name, cfg.capacity, cfg.saturate);
        if (cfg.initial_tokens > 0)
        {
            net.set_initial_marking(ep, cfg.initial_tokens);
        }
        record.entry_places.push_back(ep);
        tr.entry_places.push_back(ep);
        tr.all_places.push_back(ep);
        tr.in_flight_places.push_back(ep);
    }
    tr.entry_place = record.entry_places.front();
    tr.exit_place = kInvalidPlace;

    const tdg::SchedulePolicy core_policy = graph.policy_for_core(task.core);
    const bool default_susp =
        task.is_isr ? task.nested : !(core_policy == tdg::SchedulePolicy::Fifo || core_policy == tdg::SchedulePolicy::Unknown);

    struct EmittedStep
    {
        TransitionId tid = kInvalidTransition;
        bool is_compute = false;
        bool is_suspend = false;
        bool is_acquire = false;
        std::string acquire_lock;
        std::vector<std::string> release_locks;
        std::set<std::string> held_after;
    };

    std::vector<EmittedStep> emitted;
    std::set<std::string> held;
    int last_prio = tr.priority;
    std::size_t exec_num = 0;
    std::size_t susp_num = 0;
    std::size_t acq_num = 0;
    std::size_t rel_num = 0;

    for (const tdg::TaskSegment &step : eff_segments)
    {
        if (step.kind == tdg::SegmentKind::Compute)
        {
            const bool in_spin = std::any_of(held.begin(), held.end(), [&](const std::string &lk) {
                return graph.lock_kind_of(lk) == tdg::LockKind::Spin;
            });
            const bool in_irq_disabled_lock = std::any_of(held.begin(), held.end(), [&](const std::string &lk) {
                return graph.lock_disables_irq(lk);
            });
            const bool susp = (in_spin || step.disable_irq)
                                  ? false
                                  : (task.is_isr ? task.nested
                                                 : step.preemptible.value_or(task.preemptible.value_or(default_susp)));
            const int seg_prio = task.is_isr ? tr.irq_priority : step.priority.value_or(task.priority);
            last_prio = seg_prio;
            const std::string name = task.id + "_exec_" + std::to_string(++exec_num);
            const TransitionId tid =
                net.add_transition(name, petri::TimeInterval(step.min, step.max), seg_prio, task.core, susp);
            tr.bcet += step.min;
            tr.wcet += step.max;
            record.exec_transitions.push_back(tid);
            tr.exec_transitions.push_back(tid);
            tr.all_transitions.push_back(tid);
            if (!task.is_isr && (step.disable_irq || in_irq_disabled_lock))
            {
                tr.irq_masked_transitions.push_back(tid);
            }
            emitted.push_back(EmittedStep{tid, true, false, false, {}, {}, held});
        }
        else if (step.kind == tdg::SegmentKind::Suspend)
        {
            const std::string name = task.id + "_susp_" + std::to_string(++susp_num);
            const TransitionId tid =
                net.add_transition(name, petri::TimeInterval(step.min, step.max), 0, kControlCore, false);
            tr.suspend_min += step.min;
            tr.suspend_transitions.push_back(tid);
            tr.all_transitions.push_back(tid);
            emitted.push_back(EmittedStep{tid, false, true, false, {}, {}, held});
        }
        else if (step.kind == tdg::SegmentKind::Acquire)
        {
            const bool in_irq_disabled_lock = std::any_of(held.begin(), held.end(), [&](const std::string &lk) {
                return graph.lock_disables_irq(lk);
            });
            const int acq_prio = task.is_isr ? tr.irq_priority : step.priority.value_or(last_prio);
            const std::string name = task.id + "_acq_" + std::to_string(++acq_num);
            const TransitionId tid =
                net.add_transition(name, immediate_interval(), acq_prio, task.core, /*suspendable=*/false);
            tr.all_transitions.push_back(tid);
            if (!task.is_isr && in_irq_disabled_lock)
            {
                tr.irq_masked_transitions.push_back(tid);
            }
            held.insert(step.lock);
            emitted.push_back(EmittedStep{tid, false, false, true, step.lock, {}, held});
        }
        else if (step.kind == tdg::SegmentKind::Release)
        {
            const bool was_irq_disabled_lock = std::any_of(held.begin(), held.end(), [&](const std::string &lk) {
                return graph.lock_disables_irq(lk);
            });
            held.erase(step.lock);
            const bool can_fuse = !emitted.empty() && (emitted.back().is_compute || emitted.back().is_suspend);
            if (can_fuse)
            {
                emitted.back().release_locks.push_back(step.lock);
                emitted.back().held_after.erase(step.lock);
            }
            else
            {
                const std::string name = task.id + "_rel_" + std::to_string(++rel_num);
                const TransitionId tid =
                    net.add_transition(name, immediate_interval(), last_prio, task.core, /*suspendable=*/false);
                tr.all_transitions.push_back(tid);
                if (!task.is_isr && was_irq_disabled_lock)
                {
                    tr.irq_masked_transitions.push_back(tid);
                }
                emitted.push_back(EmittedStep{tid, false, false, false, {}, {step.lock}, held});
            }
        }
    }

    if (emitted.empty())
    {
        throw std::runtime_error("Task explicit segments produced no transitions: " + task.id);
    }

    std::unordered_map<std::string, std::size_t> span_index;
    const auto get_span = [&](const std::string &lock_name) -> LockSpanTrace & {
        const auto [it, inserted] = span_index.emplace(lock_name, tr.lock_spans.size());
        if (inserted)
        {
            LockSpanTrace span;
            span.lock_name = lock_name;
            const tdg::LockKind kind = graph.lock_kind_of(lock_name);
            span.is_spin = (kind == tdg::LockKind::Spin);
            span.is_semaphore = (kind == tdg::LockKind::Semaphore);
            tr.lock_spans.push_back(std::move(span));
        }
        return tr.lock_spans[it->second];
    };

    PlaceId prev_place = kInvalidPlace;
    for (std::size_t i = 0; i < emitted.size(); ++i)
    {
        const EmittedStep &cur = emitted[i];
        if (i == 0)
        {
            if (cur.is_acquire)
            {
                const int enter_prio = net.transition(cur.tid).priority;
                const TransitionId enter = net.add_transition(task.id + "_enter", immediate_interval(), enter_prio,
                                                              task.core, /*suspendable=*/false);
                const PlaceId req0 = net.add_place(task.id + "_req_0", capacity, saturate);
                tr.all_transitions.push_back(enter);
                tr.all_places.push_back(req0);
                tr.in_flight_places.push_back(req0);
                tr.admitted_places.push_back(req0);
                for (const PlaceId ep : record.entry_places)
                {
                    pre_arcs.push_back(petri::ArcSpec{ep, enter, 1});
                }
                post_arcs.push_back(petri::ArcSpec{req0, enter, 1});
                pre_arcs.push_back(petri::ArcSpec{req0, cur.tid, 1});
                LockSpanTrace &span = get_span(cur.acquire_lock);
                span.request_places.push_back(req0);
                span.acquire_transitions.push_back(cur.tid);
                record.first_transition = enter;
            }
            else
            {
                for (const PlaceId ep : record.entry_places)
                {
                    pre_arcs.push_back(petri::ArcSpec{ep, cur.tid, 1});
                }
                record.first_transition = cur.tid;
            }
        }
        else
        {
            pre_arcs.push_back(petri::ArcSpec{prev_place, cur.tid, 1});
            if (cur.is_acquire)
            {
                LockSpanTrace &span = get_span(cur.acquire_lock);
                span.request_places.push_back(prev_place);
                span.acquire_transitions.push_back(cur.tid);
            }
        }

        for (const std::string &rel_lock : cur.release_locks)
        {
            get_span(rel_lock).release_transitions.push_back(cur.tid);
        }

        if (i + 1 < emitted.size())
        {
            const EmittedStep &nxt = emitted[i + 1];
            std::string pname;
            if (nxt.is_acquire)
            {
                pname = task.id + "_req_" + std::to_string(i + 1);
            }
            else if (cur.is_acquire)
            {
                pname = task.id + "_hold_" + std::to_string(i + 1);
            }
            else if (cur.is_suspend)
            {
                pname = task.id + "_susp_" + std::to_string(i + 1) + "_done";
            }
            else
            {
                pname = task.id + "_seg_" + std::to_string(i + 1) + "_done";
            }
            const PlaceId next_p = net.add_place(pname, capacity, saturate);
            post_arcs.push_back(petri::ArcSpec{next_p, cur.tid, 1});
            tr.all_places.push_back(next_p);
            tr.in_flight_places.push_back(next_p);
            tr.admitted_places.push_back(next_p);
            for (const std::string &held_lk : cur.held_after)
            {
                get_span(held_lk).hold_places.push_back(next_p);
                if (!task.is_isr && graph.lock_disables_irq(held_lk))
                {
                    tr.irq_mask_hold_places.push_back(next_p);
                }
            }
            prev_place = next_p;
        }
        else
        {
            tr.completion_transitions.push_back(cur.tid);
            record.completion_transition = cur.tid;
        }
    }

    return record;
}

// Lowers a single TDG task into a chain of `2*k + 1` timed execution transitions
// interleaved with `[0,0]` lock-acquire transitions for `k` nested locks.
// Tasks fed by an AND-join allocate `entry_configs.size()` separate entry places that
// all feed the first execution segment.
TaskLoweringRecord lower_minimal_task(petri::Net &net, const tdg::Graph &graph, const tdg::TaskSpec &task,
                                      const std::vector<EntryPlaceConfig> &entry_configs, int task_place_capacity,
                                      int period, std::vector<petri::ArcSpec> &pre_arcs,
                                      std::vector<petri::ArcSpec> &post_arcs)
{
    if (task.uses_explicit_segments())
    {
        return lower_explicit_segments_task(net, graph, task, entry_configs, task_place_capacity, period, pre_arcs,
                                            post_arcs);
    }
    const std::vector<tdg::TimeSegment> eff_time = graph.effective_time_for_core(task, task.core);
    if (eff_time.empty())
    {
        throw std::runtime_error("Task has no execution segments: " + task.id);
    }
    if (eff_time.size() != 2 * task.locks.size() + 1)
    {
        throw std::runtime_error("Task segment count does not match 2*locks+1 for: " + task.id);
    }

    TaskLoweringRecord record;
    record.spec = &task;

    TaskTrace &tr = record.trace;
    tr.name = task.id;
    tr.core = task.core;
    tr.is_isr = task.is_isr;
    tr.irq_priority = graph.effective_irq_priority(task);
    tr.maskable = task.maskable;
    tr.nested = task.nested;
    tr.priority = task.is_isr ? tr.irq_priority : task.priority;
    tr.period = period;
    tr.deadline = task.deadline > 0 ? task.deadline : period;
    tr.preemption_cost = graph.effective_preemption_cost(task, task.core);
    tr.max_response_jitter = task.max_response_jitter;
    tr.max_suspension = task.max_suspension;
    tr.locks = task.locks;

    const int capacity = task_place_capacity;
    const bool saturate = true;

    const std::size_t entry_count = std::max<std::size_t>(1, entry_configs.size());
    for (std::size_t i = 0; i < entry_count; ++i)
    {
        const EntryPlaceConfig cfg = i < entry_configs.size() ? entry_configs[i] : EntryPlaceConfig{capacity, saturate, 0};
        const std::string name = entry_count == 1 ? (task.id + "_ready") : (task.id + "_in_" + std::to_string(i + 1));
        const PlaceId ep = net.add_place(name, cfg.capacity, cfg.saturate);
        if (cfg.initial_tokens > 0)
        {
            net.set_initial_marking(ep, cfg.initial_tokens);
        }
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

    for (std::size_t seg_idx = 0; seg_idx < eff_time.size(); ++seg_idx)
    {
        const tdg::TimeSegment &seg = eff_time[seg_idx];
        tr.bcet += seg.min;
        tr.wcet += seg.max;

        const std::string exec_name =
            eff_time.size() == 1 ? (task.id + "_exec") : (task.id + "_exec_" + std::to_string(seg_idx + 1));
        const bool susp = segment_suspendable(graph, task, seg, seg_idx);
        const int seg_prio = task.is_isr ? tr.irq_priority : seg.priority.value_or(task.priority);
        const TransitionId exec =
            net.add_transition(exec_name, petri::TimeInterval(seg.min, seg.max), seg_prio, task.core, susp);

        if (seg_idx == 0)
        {
            for (const PlaceId ep : record.entry_places)
            {
                pre_arcs.push_back(petri::ArcSpec{ep, exec, 1});
            }
            record.first_transition = exec;
        }
        else
        {
            pre_arcs.push_back(petri::ArcSpec{current_place, exec, 1});
        }

        record.exec_transitions.push_back(exec);
        tr.exec_transitions.push_back(exec);
        tr.all_transitions.push_back(exec);
        if (!task.is_isr && (seg.disable_irq || is_irq_disabled_spin_segment(graph, task, seg_idx)))
        {
            tr.irq_masked_transitions.push_back(exec);
        }

        const bool is_last = (seg_idx + 1 == eff_time.size());
        if (seg_idx < k)
        {
            const PlaceId req_place =
                net.add_place(task.id + "_req_" + std::to_string(seg_idx + 1), capacity, saturate);
            const int acq_prio = task.is_isr ? tr.irq_priority : seg.priority.value_or(task.priority);
            const TransitionId acq =
                net.add_transition(task.id + "_acq_" + std::to_string(seg_idx + 1), immediate_interval(), acq_prio,
                                   task.core, /*suspendable=*/false);
            const PlaceId hold_place =
                net.add_place(task.id + "_hold_" + std::to_string(seg_idx + 1), capacity, saturate);

            post_arcs.push_back(petri::ArcSpec{req_place, exec, 1});
            pre_arcs.push_back(petri::ArcSpec{req_place, acq, 1});
            post_arcs.push_back(petri::ArcSpec{hold_place, acq, 1});

            req_places[seg_idx] = req_place;
            acq_transitions[seg_idx] = acq;
            active_hold_stack.push_back({hold_place});
            for (std::size_t outer = 0; outer < seg_idx; ++outer)
            {
                active_hold_stack[outer].push_back(req_place);
                active_hold_stack[outer].push_back(hold_place);
            }
            if (!task.is_isr && is_irq_disabled_spin_segment(graph, task, seg_idx))
            {
                tr.irq_masked_transitions.push_back(acq);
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
            const PlaceId seg_done =
                net.add_place(task.id + "_seg_" + std::to_string(seg_idx + 1) + "_done", capacity, saturate);
            post_arcs.push_back(petri::ArcSpec{seg_done, exec, 1});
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
            tr.completion_transitions.push_back(exec);
            record.completion_transition = exec;
        }
    }

    for (std::size_t j = 0; j < k; ++j)
    {
        const std::size_t release_seg = 2 * k - 1 - j;
        LockSpanTrace span;
        span.lock_name = task.locks[j];
        const tdg::LockKind kind = graph.lock_kind_of(task.locks[j]);
        span.is_spin = (kind == tdg::LockKind::Spin);
        span.is_semaphore = (kind == tdg::LockKind::Semaphore);
        span.request_places.push_back(req_places[j]);
        span.acquire_transitions.push_back(acq_transitions[j]);
        span.hold_places = std::move(active_hold_stack[j]);
        if (!task.is_isr && graph.lock_disables_irq(task.locks[j]))
        {
            tr.irq_mask_hold_places.insert(tr.irq_mask_hold_places.end(), span.hold_places.begin(),
                                           span.hold_places.end());
        }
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
        for (tdg::CoreSpec &cs : configured.platform.cores)
        {
            cs.policy.reset();
        }
    }
    else
    {
        for (const tdg::CoreSpec &cs : configured.platform.cores)
        {
            if (cs.policy.has_value())
            {
                configured.core_policies.try_emplace(cs.id, *cs.policy);
            }
        }
    }
    if (configured.platform.has_overrun_policy && configured.platform.overrun_policy == tdg::OverrunPolicy::Abort)
    {
        throw UnsupportedClassError(
            "overrun_policy 'abort' is not supported by the current P-TPN semantics (requires reset arcs)",
            "config:overrun_policy");
    }
    for (const tdg::Node &node : configured.nodes())
    {
        if (const auto *task = tdg::as_task(node))
        {
            if (configured.effective_overrun_policy(*task) == tdg::OverrunPolicy::Abort)
            {
                throw UnsupportedClassError(
                    "overrun_policy 'abort' is not supported for task '" + task->id + "' (requires reset arcs)",
                    "task:" + task->id);
            }
        }
    }

    for (const tdg::EdgeSpec &edge : configured.edges)
    {
        if (edge.kind == tdg::EdgeKind::Channel && edge.overrun_policy.has_value() &&
            *edge.overrun_policy == tdg::OverrunPolicy::Abort)
        {
            throw UnsupportedClassError(
                "overrun_policy 'abort' is not supported for channel '" + edge.source + " -> " + edge.target + "'",
                "edge:" + edge.source + "->" + edge.target);
        }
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
    petri::TieMode effective_tie = options.tie_mode;
    if (!options.tie_mode_explicit && configured.platform.tie_mode.has_value())
    {
        effective_tie = (*configured.platform.tie_mode == tdg::TdgTieMode::Arbitrary) ? petri::TieMode::Arbitrary
                                                                                      : petri::TieMode::Fifo;
    }
    out.net.set_tie_mode(effective_tie);
    out.trace.policy = configured.policy;
    out.trace.core_policies = configured.core_policies;
    out.trace.time_unit = configured.platform.time_unit;
    out.trace.default_preemption_cost = configured.platform.preemption_cost;
    for (int cpu = 0; cpu < configured.platform.num_cpus; ++cpu)
    {
        CoreTraceInfo ci;
        ci.core = cpu;
        ci.type = configured.core_type_of(cpu);
        ci.speed = configured.core_speed_of(cpu);
        ci.capacity = configured.core_capacity_of(cpu);
        if (const tdg::CoreSpec *cs = configured.core_spec(cpu); cs != nullptr && cs->preemption_cost.has_value())
        {
            ci.preemption_cost = std::max(0, *cs->preemption_cost);
        }
        else
        {
            ci.preemption_cost = std::max(0, configured.platform.preemption_cost);
        }
        ci.policy = configured.policy_for_core(cpu);
        out.trace.cores.push_back(std::move(ci));
    }
    for (const tdg::EndToEndChain &chain : configured.chains)
    {
        out.trace.chains.push_back(
            ChainTrace{chain.id, chain.tasks, chain.deadline, chain.has_deadline, chain.semantics});
    }

    // Gather active directed edges (non-self, non-dashed), partitioned into control,
    // register dataflow, and bounded FIFO channel edges.
    std::vector<const tdg::EdgeSpec *> active_edges;
    std::vector<const tdg::EdgeSpec *> dataflow_edges;
    std::vector<const tdg::EdgeSpec *> channel_edges;
    std::unordered_map<std::string, std::vector<const tdg::EdgeSpec *>> in_edges;
    std::unordered_map<std::string, std::vector<const tdg::EdgeSpec *>> out_edges;
    std::unordered_map<std::string, std::vector<const tdg::EdgeSpec *>> in_channels;
    for (const tdg::EdgeSpec &edge : configured.edges)
    {
        if (edge.is_self_loop() || edge.is_dashed())
        {
            continue;
        }
        if (edge.kind == tdg::EdgeKind::Dataflow)
        {
            dataflow_edges.push_back(&edge);
            continue;
        }
        if (edge.kind == tdg::EdgeKind::Channel)
        {
            channel_edges.push_back(&edge);
            in_channels[edge.target].push_back(&edge);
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
                    is_zero_interval(resolve_edge_interval(*ins.front()));
                bool all_out_ok = true;
                for (const auto *oe : outs)
                {
                    const auto *dst_node = configured.find_node(oe->target);
                    if (dst_node == nullptr || tdg::as_task(*dst_node) == nullptr ||
                        oe->kind != tdg::EdgeKind::Precedence || !is_zero_interval(resolve_edge_interval(*oe)))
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
                const bool out_zero =
                    oe->kind == tdg::EdgeKind::Precedence && is_zero_interval(resolve_edge_interval(*oe));
                const bool dst_clean = dst_task != nullptr && in_edges[dst_task->id].size() == 1 &&
                                       !started_or_periodic.contains(dst_task->id);
                bool all_in_ok = true;
                for (const auto *ie : ins)
                {
                    const auto *src_node = configured.find_node(ie->source);
                    if (src_node == nullptr || tdg::as_task(*src_node) == nullptr ||
                        ie->kind != tdg::EdgeKind::Precedence || !is_zero_interval(resolve_edge_interval(*ie)))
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
    std::unordered_map<std::string, PlaceId> sync_branch_places;
    std::vector<petri::ArcSpec> pre_arcs;
    std::vector<petri::ArcSpec> post_arcs;
    const auto add_pre = [&](PlaceId p, TransitionId t, int w = 1) { pre_arcs.push_back(petri::ArcSpec{p, t, w}); };
    const auto add_post = [&](TransitionId t, PlaceId p, int w = 1) { post_arcs.push_back(petri::ArcSpec{p, t, w}); };

    std::set<std::string> periodic_tasks;
    for (const tdg::PeriodicBinding &b : configured.periodic_bindings)
    {
        periodic_tasks.insert(b.task);
    }

    // Tasks whose incoming edges consist exclusively of 1 channel (or >=2 AND-join channels)
    // with no periodic binding bind their entry place(s) directly to the channel FIFO(s).
    std::unordered_set<std::string> direct_channel_entry_tasks;
    for (const tdg::Node &node : configured.nodes())
    {
        if (const auto *task = tdg::as_task(node))
        {
            const int task_cap = configured.effective_place_capacity(*task);
            std::vector<EntryPlaceConfig> entry_configs;
            const auto ch_it = in_channels.find(task->id);
            const bool has_ch = ch_it != in_channels.end() && !ch_it->second.empty();
            if (has_ch && in_edges[task->id].empty() && !periodic_tasks.contains(task->id) &&
                ch_it->second.size() >= 2 && task->join_policy != tdg::JoinPolicy::And)
            {
                throw UnsupportedClassError("task '" + task->id +
                                                "' has multiple incoming FIFO channels with join_policy='or'; set "
                                                "join_policy='and' or add a periodic release binding",
                                            "task:" + task->id);
            }
            const bool pure_ch_consumer = has_ch && in_edges[task->id].empty() && !periodic_tasks.contains(task->id) &&
                                          (ch_it->second.size() == 1 || task->join_policy == tdg::JoinPolicy::And);
            if (pure_ch_consumer)
            {
                direct_channel_entry_tasks.insert(task->id);
                for (const tdg::EdgeSpec *ch : ch_it->second)
                {
                    const int buf_cap = ch->buffer_size.value_or(1);
                    const bool drop_on_full =
                        ch->overrun_policy.has_value() && *ch->overrun_policy == tdg::OverrunPolicy::Drop;
                    entry_configs.push_back(EntryPlaceConfig{buf_cap, drop_on_full, ch->initial_tokens});
                }
            }
            else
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
                entry_configs.assign(conjunctive_inputs, EntryPlaceConfig{task_cap, true, 0});
            }
            TaskLoweringRecord record =
                lower_minimal_task(out.net, configured, *task, entry_configs, task_cap,
                                   configured.period_of(task->id), pre_arcs, post_arcs);
            out.trace.node_spans.emplace(task->id, std::make_pair(NetNodeRef::of(record.entry_places.front()),
                                                                  NetNodeRef::of(record.completion_transition)));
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

        if (kind == tdg::EdgeKind::Branch && src_is_trans)
        {
            PlaceId bp = kInvalidPlace;
            if (src_task_it != task_records.end())
            {
                TaskLoweringRecord &src_rec = src_task_it->second;
                if (!src_rec.branch_place.has_value())
                {
                    bp = out.net.add_place(src_id + "_branch", configured.effective_place_capacity(*src_rec.spec), true);
                    add_post(src_rec.completion_transition, bp, 1);
                    src_rec.branch_place = bp;
                }
                else
                {
                    bp = *src_rec.branch_place;
                }
            }
            else
            {
                auto bp_it = sync_branch_places.find(src_id);
                if (bp_it == sync_branch_places.end())
                {
                    bp = out.net.add_place(src_id + "_branch", configured.platform.task_place_capacity, true);
                    add_post(src_sync_t->second, bp, 1);
                    sync_branch_places.emplace(src_id, bp);
                }
                else
                {
                    bp = bp_it->second;
                }
            }
            const TransitionId br = out.net.add_transition(
                src_id + "_branch_" + dst_id + "_" + std::to_string(node_index++), interval, 0, kControlCore, false);
            add_pre(bp, br, 1);
            if (dst_is_place)
            {
                add_post(br, allocate_target_place(dst_id), 1);
            }
            else
            {
                const PlaceId buf = out.net.add_place(src_id + "_branch_" + dst_id + "_buf",
                                                      configured.platform.task_place_capacity, true);
                add_post(br, buf, 1);
                add_pre(buf, dst_sync_t->second, 1);
            }
            return;
        }

        if (src_is_trans && dst_is_place)
        {
            const TransitionId src_t =
                (src_task_it != task_records.end()) ? src_task_it->second.completion_transition : src_sync_t->second;
            const PlaceId dst_p = allocate_target_place(dst_id);
            if (is_zero_interval(interval))
            {
                // Lossless zero-delay arc fusion directly onto the completion transition!
                add_post(src_t, dst_p, 1);
            }
            else
            {
                const int buf_cap = (dst_task_it != task_records.end())
                                        ? configured.effective_place_capacity(*dst_task_it->second.spec)
                                        : configured.platform.task_place_capacity;
                const PlaceId buf = out.net.add_place(src_id + "_to_" + dst_id + "_buf", buf_cap, true);
                const TransitionId bridge =
                    out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
                add_post(src_t, buf, 1);
                add_pre(buf, bridge, 1);
                add_post(bridge, dst_p, 1);
            }
            return;
        }

        if (src_is_place && dst_is_trans)
        {
            if (is_zero_interval(interval))
            {
                add_pre(src_sync_p->second, dst_sync_t->second, 1);
            }
            else
            {
                const PlaceId buf = out.net.add_place(src_id + "_to_" + dst_id + "_ready",
                                                      configured.platform.task_place_capacity, true);
                const TransitionId delay =
                    out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
                add_pre(src_sync_p->second, delay, 1);
                add_post(delay, buf, 1);
                add_pre(buf, dst_sync_t->second, 1);
            }
            return;
        }

        if (src_is_place && dst_is_place)
        {
            const PlaceId dst_p = allocate_target_place(dst_id);
            const TransitionId bridge =
                out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
            add_pre(src_sync_p->second, bridge, 1);
            add_post(bridge, dst_p, 1);
            return;
        }

        // Transition -> non-collapsed Fork/Join transition: insert a buffer place.
        const TransitionId src_t =
            (src_task_it != task_records.end()) ? src_task_it->second.completion_transition : src_sync_t->second;
        const TransitionId dst_t = dst_sync_t->second;
        const PlaceId buf =
            out.net.add_place(src_id + "_to_" + dst_id + "_buf", configured.platform.task_place_capacity, true);
        add_post(src_t, buf, 1);
        if (is_zero_interval(interval))
        {
            add_pre(buf, dst_t, 1);
        }
        else
        {
            const PlaceId buf2 =
                out.net.add_place(src_id + "_to_" + dst_id + "_ready", configured.platform.task_place_capacity, true);
            const TransitionId delay =
                out.net.add_transition(src_id + "_to_" + dst_id, interval, 0, kControlCore, false);
            add_pre(buf, delay, 1);
            add_post(delay, buf2, 1);
            add_pre(buf2, dst_t, 1);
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
        const petri::TimeInterval interval = resolve_edge_interval(*edge);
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

    // Stage 2b: Lower non-blocking register dataflow edges (`kind="dataflow"`).
    std::size_t data_edge_idx = 0;
    for (const tdg::EdgeSpec *edge : dataflow_edges)
    {
        const auto src_it = task_records.find(edge->source);
        const auto dst_it = task_records.find(edge->target);
        if (src_it == task_records.end() || dst_it == task_records.end())
        {
            throw std::runtime_error("Dataflow edge endpoints must be tasks: " + edge->source + " -> " + edge->target);
        }
        const petri::TimeInterval interval = resolve_edge_interval(*edge);
        DataEdgeTrace dt;
        dt.source = edge->source;
        dt.target = edge->target;
        dt.delay_min = interval.effective_earliest();
        dt.delay_max = interval.effective_latest();
        dt.payload_bytes = edge->payload_bytes;
        if (!is_zero_interval(interval))
        {
            const std::string tag = edge->source + "_reg_" + edge->target + "_" + std::to_string(data_edge_idx++);
            const PlaceId tx = out.net.add_place(tag + "_tx", 1, /*saturate=*/true);
            const TransitionId commit = out.net.add_transition(tag + "_commit", interval, 0, kControlCore, false);
            add_post(src_it->second.completion_transition, tx, 1);
            add_pre(tx, commit, 1);
            dt.tx_place = tx;
            dt.commit_transition = commit;
        }
        out.trace.data_edges.push_back(std::move(dt));
    }

    // Stage 2c: Lower bounded FIFO dataflow channel edges (`kind="channel"`).
    std::size_t channel_idx = 0;
    std::unordered_map<std::string, std::size_t> direct_channel_slot;
    for (const tdg::EdgeSpec *edge : channel_edges)
    {
        const auto src_it = task_records.find(edge->source);
        const auto dst_it = task_records.find(edge->target);
        if (src_it == task_records.end() || dst_it == task_records.end())
        {
            throw std::runtime_error("Channel edge endpoints must be tasks: " + edge->source + " -> " + edge->target);
        }
        const petri::TimeInterval interval = resolve_edge_interval(*edge);
        const int buf_cap = edge->buffer_size.value_or(1);
        const bool drop_on_full =
            edge->overrun_policy.has_value() && *edge->overrun_policy == tdg::OverrunPolicy::Drop;
        const std::string tag = edge->source + "_ch_" + edge->target + "_" + std::to_string(channel_idx++);

        PlaceId buf_place = kInvalidPlace;
        PlaceId tx_place = kInvalidPlace;
        if (direct_channel_entry_tasks.contains(edge->target))
        {
            const std::size_t slot = direct_channel_slot[edge->target]++;
            buf_place = dst_it->second.entry_places[std::min(slot, dst_it->second.entry_places.size() - 1)];
        }
        else
        {
            buf_place = out.net.add_place(tag, buf_cap, drop_on_full);
            if (edge->initial_tokens > 0)
            {
                out.net.set_initial_marking(buf_place, edge->initial_tokens);
            }
            add_pre(buf_place, dst_it->second.first_transition, 1);
        }

        if (is_zero_interval(interval))
        {
            add_post(src_it->second.completion_transition, buf_place, 1);
        }
        else
        {
            tx_place = out.net.add_place(tag + "_tx", buf_cap, drop_on_full);
            const TransitionId delay = out.net.add_transition(tag + "_delay", interval, 0, kControlCore, false);
            add_post(src_it->second.completion_transition, tx_place, 1);
            add_pre(tx_place, delay, 1);
            add_post(delay, buf_place, 1);
        }

        ChannelTrace ct;
        ct.source = edge->source;
        ct.target = edge->target;
        ct.buffer_place = buf_place;
        ct.tx_place = tx_place;
        ct.buffer_size = buf_cap;
        ct.initial_tokens = edge->initial_tokens;
        ct.delay_min = interval.effective_earliest();
        ct.delay_max = interval.effective_latest();
        ct.drop_on_full = drop_on_full;
        ct.payload_bytes = edge->payload_bytes;
        out.trace.channels.push_back(std::move(ct));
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
                const int existing =
                    ep.index() < out.net.initial_marking().size() ? out.net.initial_marking()[ep.index()] : 0;
                const int cap = out.net.place(ep).capacity;
                out.net.set_initial_marking(ep, std::min(cap, existing + start.tokens));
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
        add_pre(period_place, fire, 1);
        add_post(fire, period_place, 1);
        tr.period_place = period_place;
        tr.periodic_transition = fire;
        tr.release_places.push_back(period_place);
        tr.release_transitions.push_back(fire);

        // Optional jitter stage between release and task entry.
        PlaceId release_target_place = kInvalidPlace;
        if (periodic.jitter > 0 && !periodic.sporadic)
        {
            const int jp_cap = configured.effective_place_capacity(*rec_it->second.spec);
            const PlaceId jp = out.net.add_place(periodic.task + "_jitter_p", jp_cap, true);
            const TransitionId jt = out.net.add_transition(
                periodic.task + "_jitter", petri::TimeInterval(0, periodic.jitter), 0, kControlCore, false);
            add_pre(jp, jt, 1);
            for (const PlaceId ep : rec_it->second.entry_places)
            {
                add_post(jt, ep, 1);
            }
            tr.release_places.push_back(jp);
            tr.release_transitions.push_back(jt);
            add_post(fire, jp, 1);
            release_target_place = jp;
        }
        else
        {
            for (const PlaceId ep : rec_it->second.entry_places)
            {
                add_post(fire, ep, 1);
            }
        }

        if (periodic.offset > 0)
        {
            // Phase-shifted activation:
            //   - Periodic (with or without jitter): _offset_fire fires at exact [offset, offset]
            //     so _period stays phase-locked to offset + k*P, while _jitter [0, J] applies
            //     jitter exactly once to both the first and every subsequent activation.
            //   - Sporadic: first release at [offset, inf).
            out.net.set_initial_marking(period_place, 0);
            const PlaceId op = out.net.add_place(periodic.task + "_offset_p", 1, /*saturate=*/true);
            const int off_max = periodic.sporadic ? kInfTime : periodic.offset;
            const TransitionId ot = out.net.add_transition(
                periodic.task + "_offset_fire", petri::TimeInterval(periodic.offset, off_max), 0, kControlCore, false);
            out.net.set_initial_marking(op, 1);
            add_pre(op, ot, 1);
            add_post(ot, period_place, 1);
            if (release_target_place.is_valid())
            {
                add_post(ot, release_target_place, 1);
            }
            else
            {
                for (const PlaceId ep : rec_it->second.entry_places)
                {
                    add_post(ot, ep, 1);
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
        out.net.set_core_parallelism(cpu, configured.core_capacity_of(cpu));
    }

    const std::set<std::string> all_locks = configured.collect_all_locks();
    for (const std::string &lock_name : all_locks)
    {
        const int lock_cap = configured.lock_capacity_of(lock_name);
        const int lock_init = configured.lock_initial_tokens_of(lock_name);
        const PlaceId lock_place = out.net.add_place(lock_name, lock_cap);
        out.net.set_initial_marking(lock_place, lock_init);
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
                add_pre(lock_it->second, acq, 1);
            }
            for (const TransitionId rel : span.release_transitions)
            {
                add_post(rel, lock_it->second, 1);
            }
        }
    }

    // Single O(T + A) batch CSR assembly instead of O(A^2) per-arc rebuilds.
    out.net.set_arcs(pre_arcs, post_arcs);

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

    // Attach preemption recovery transitions (CRPD) for tasks with effective preemption_cost > 0.
    for (const TaskTrace &tt : out.trace.tasks)
    {
        const int eff_cost = (options.recovery_cost_override.has_value() && *options.recovery_cost_override > 0)
                                 ? *options.recovery_cost_override
                                 : tt.preemption_cost;
        if (eff_cost <= 0)
        {
            continue;
        }
        for (const TransitionId tid : tt.exec_transitions)
        {
            if (!tid.is_valid() || tid.index() >= out.net.num_transitions())
            {
                continue;
            }
            const auto &tr = out.net.transition(tid);
            const int latest = tr.time_interval.effective_latest();
            if (tr.suspendable && (latest == kInfTime || latest > 0))
            {
                out.net.add_recovery_transition(tr.name + "_recover", tid.index(), eff_cost, tr.priority, tr.core);
            }
        }
    }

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
