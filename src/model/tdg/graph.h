// ============================================================================
// Module: model/tdg/graph.h
// Role:   Single-source-of-truth Task Dependency Graph (TDG) intermediate
//         representation covering tasks, ISRs, sync vertices, heterogeneous
//         cores, shared resources, edges, release bindings, and chains.
// Invariants:
//   - Nodes live in deterministic insertion order in `Graph::nodes_`, indexed
//     by `Graph::index_by_id_` (kept in sync via `rebuild_index()`).
//   - `TaskSpec::compute_bcet()` / `compute_wcet()` / `suspend_*()` inspect
//     only the default `time`/`segments` profiles; heterogeneous callers MUST
//     use `Graph::effective_*_for_core(task, core)`.
// ============================================================================

#ifndef PTPN_MODEL_TDG_GRAPH_H
#define PTPN_MODEL_TDG_GRAPH_H

#include <compare>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "common/ids.h"
#include "model/tdg/policy.h"

namespace ptpn::tdg
{

/// Closed execution-time interval `[min, max]` for one task segment, with an
/// optional segment-level preemption/priority override and IRQ-mask flag.
struct TimeSegment
{
    int min = 0;
    int max = 0;
    std::optional<bool> preemptible;
    std::optional<int> priority;
    bool disable_irq = false;

    auto operator<=>(const TimeSegment &) const = default;
};

/// Step kind inside an explicit `TaskSpec::segments` sequence.
enum class SegmentKind
{
    Compute,
    Suspend,
    Acquire,
    Release,
    Unknown
};

/// One explicit execution, self-suspension, or lock acquire/release step inside a task.
struct TaskSegment
{
    SegmentKind kind = SegmentKind::Compute;
    std::string raw_kind;
    int min = 0;
    int max = 0;
    std::optional<bool> preemptible;
    std::optional<int> priority;
    std::string lock;
    bool disable_irq = false;

    auto operator<=>(const TaskSegment &) const = default;
};

/// Input trigger semantics when a task has multiple incoming precedence edges.
enum class JoinPolicy
{
    Or,
    And
};

/// Dependency edge semantics:
/// - `Precedence`: event-triggered AND-broadcast edge (0-delay or `[a,b]` delay)
/// - `Branch`: mutually exclusive XOR choice
/// - `Dataflow`: non-blocking overwrite shared register / blackboard communication
/// - `Channel`: bounded FIFO message-passing channel with capacity and optional initial tokens
enum class EdgeKind
{
    Precedence,
    Branch,
    Dataflow,
    Channel,
    Unknown
};

/// Parses an edge kind identifier (`"precedence"`, `"branch"`, `"dataflow"`/`"register"`, `"channel"`/`"fifo"`).
EdgeKind parse_edge_kind(std::string_view kind);

/// Formats an `EdgeKind` into its canonical JSON/CLI identifier.
std::string to_string(EdgeKind kind);

/// Explicit resource declaration distinguishing mutexes, spinlocks, and counting semaphores.
struct ResourceSpec
{
    std::string id;
    LockKind kind = LockKind::Mutex;
    std::string raw_kind;
    int capacity = 1;
    std::optional<int> initial_tokens;
    bool disable_irq = false;
};

/// End-to-end task sequence tracked for aggregate latency, data age, or reaction time.
struct EndToEndChain
{
    std::string id;
    std::vector<std::string> tasks;
    int deadline = 0;
    bool has_deadline = false;
    ChainSemantics semantics = ChainSemantics::Precedence;
    std::string raw_semantics;
};

/// Metadata describing how a task's execution bounds were obtained.
struct WcetProvenance
{
    std::string kind = "model";
    std::string method;
    std::string artifact;

    auto operator<=>(const WcetProvenance &) const = default;
};

/// Task node specification in a TDG. Either declares legacy nested-LIFO `locks`
/// with `2*k + 1` intervals in `time`, or an explicit ordered `segments` list
/// supporting sequential/non-nested locks and off-CPU self-suspension segments.
struct TaskSpec
{
    std::string id;
    int core = 0;
    bool has_core = false;
    int priority = 100;
    bool has_priority = false;
    // Relative deadline (from job release); 0 means unspecified (defaults to period when periodic).
    int deadline = 0;
    bool has_deadline = false;
    // Explicit allowed_cores domain; empty when omitted (effective domain {core}).
    std::vector<int> allowed_cores;
    bool has_allowed_cores = false;
    // Heterogeneous core-type affinity (e.g. ["big", "little"]); intersected with allowed_cores if both set.
    std::vector<std::string> allowed_core_types;
    bool has_allowed_core_types = false;
    std::optional<bool> preemptible;
    JoinPolicy join_policy = JoinPolicy::Or;
    std::vector<TimeSegment> time;
    std::vector<std::string> locks;
    std::vector<TaskSegment> segments;
    // Heterogeneous per-core-type and per-core execution timing overrides.
    std::unordered_map<std::string, std::vector<TimeSegment>> time_by_core_type;
    std::unordered_map<int, std::vector<TimeSegment>> time_by_core;
    std::unordered_map<std::string, std::vector<TaskSegment>> segments_by_core_type;
    std::unordered_map<int, std::vector<TaskSegment>> segments_by_core;
    // Hardware interrupt (ISR) specification.
    bool is_isr = false;
    int irq_priority = 0;
    bool has_irq_priority = false;
    bool maskable = true;
    bool nested = false;
    std::optional<int> preemption_cost;
    std::optional<int> max_response_jitter;
    std::optional<double> max_suspension;
    std::optional<OverrunPolicy> overrun_policy;
    std::string raw_overrun_policy;
    std::optional<int> queue_depth;
    WcetProvenance wcet;

    [[nodiscard]] bool uses_explicit_segments() const noexcept
    {
        return !segments.empty() || !segments_by_core_type.empty() || !segments_by_core.empty();
    }

    /// Sums default `time` or `segments` compute lower bounds (ignores core-type/core-id
    /// overrides and heterogeneous speed scaling; use `Graph::effective_bcet_wcet_for_core`
    /// on heterogeneous graphs).
    [[nodiscard]] long long compute_bcet() const noexcept;
    /// Sums default `time` or `segments` compute upper bounds (ignores core-type/core-id
    /// overrides and heterogeneous speed scaling; use `Graph::effective_bcet_wcet_for_core`
    /// on heterogeneous graphs).
    [[nodiscard]] long long compute_wcet() const noexcept;
    /// Sums default `segments` off-CPU suspension lower bounds (ignores core-type/core-id
    /// overrides; use `Graph::effective_segments_for_core` on heterogeneous graphs).
    [[nodiscard]] long long suspend_min() const noexcept;
    /// Sums default `segments` off-CPU suspension upper bounds (ignores core-type/core-id
    /// overrides; use `Graph::effective_segments_for_core` on heterogeneous graphs).
    [[nodiscard]] long long suspend_max() const noexcept;
    /// Counts compute segments in the default `time`/`segments` profile (use
    /// `Graph::effective_compute_segment_count` on heterogeneous graphs).
    [[nodiscard]] std::size_t compute_segment_count() const noexcept;
    /// Returns true if the default `segments` profile contains any `Suspend` step (use
    /// `Graph::effective_has_suspend_segments` on heterogeneous graphs).
    [[nodiscard]] bool has_suspend_segments() const noexcept;
    /// Collects all lock IDs referenced across default, per-core-type, and per-core profiles.
    [[nodiscard]] std::vector<std::string> used_locks() const;
};

/// Control synchronization vertex (`fork`, `join`, or `empty` buffer).
struct SyncNodeSpec
{
    enum class Kind
    {
        Fork,
        Join,
        Empty,
        Unknown
    };

    std::string id;
    Kind kind = Kind::Empty;
    std::string raw_type;
    TimeSegment time{0, 0, std::nullopt, std::nullopt};
    int core = kControlCore;
    bool has_core = false;
    int priority = 0;
    bool has_priority = false;
    std::vector<std::string> locks;
    std::size_t parsed_time_count = 0;
};

using Node = std::variant<TaskSpec, SyncNodeSpec>;

/// Initial token marking binding for a root or pre-populated task.
struct StartBinding
{
    std::string task;
    int tokens = 1;
};

/// Periodic or sporadic release generator attached to a task.
struct PeriodicBinding
{
    std::string task;
    int period = 0; // min_inter_arrival when sporadic == true
    int offset = 0;
    int jitter = 0;
    bool sporadic = false;
};

/// Directed edge connecting two TDG nodes with control, branch, register-dataflow,
/// or bounded FIFO channel semantics.
struct EdgeSpec
{
    std::string source;
    std::string target;
    std::string label;
    std::string style;
    EdgeKind kind = EdgeKind::Precedence;
    std::string raw_kind;
    std::optional<int> delay_min;
    std::optional<int> delay_max;
    std::optional<int> buffer_size;
    int initial_tokens = 0;
    std::optional<OverrunPolicy> overrun_policy;
    std::string raw_overrun_policy;
    std::optional<int> payload_bytes;

    [[nodiscard]] bool is_self_loop() const noexcept
    {
        return source == target;
    }

    [[nodiscard]] bool is_dashed() const noexcept
    {
        return style.find("dashed") != std::string::npos;
    }

    [[nodiscard]] bool is_non_blocking_dataflow() const noexcept
    {
        return kind == EdgeKind::Dataflow;
    }

    [[nodiscard]] bool leaves(std::string_view node) const noexcept
    {
        return source == node && target != node;
    }

    [[nodiscard]] bool enters(std::string_view node) const noexcept
    {
        return target == node && source != node;
    }
};

/// Per-core heterogeneous hardware descriptor (type, speed multiplier, capacity, CRPD, policy).
struct CoreSpec
{
    int id = 0;
    std::string type;
    double speed = 1.0;
    std::optional<int> capacity;
    std::optional<int> preemption_cost;
    std::optional<SchedulePolicy> policy;
    std::string raw_policy;
};

/// Target hardware, heterogeneous cores, overrun/queueing, CRPD, tie-breaking, and time-unit configuration.
struct PlatformConfig
{
    int num_cpus = 1;
    int cores_per_cpu = 1;
    std::vector<CoreSpec> cores;
    int task_place_capacity = 1;
    bool has_task_place_capacity = false;
    OverrunPolicy overrun_policy = OverrunPolicy::Drop;
    bool has_overrun_policy = false;
    std::string raw_overrun_policy;
    std::optional<int> queue_depth;
    int preemption_cost = 0;
    std::optional<TdgTieMode> tie_mode;
    std::string raw_tie_mode;
    std::string time_unit;
};

[[nodiscard]] inline const std::string &node_id(const Node &node) noexcept
{
    return std::visit([](const auto &spec) -> const std::string & { return spec.id; }, node);
}

[[nodiscard]] inline const TaskSpec *as_task(const Node &node) noexcept
{
    return std::get_if<TaskSpec>(&node);
}

[[nodiscard]] inline TaskSpec *as_task(Node &node) noexcept
{
    return std::get_if<TaskSpec>(&node);
}

[[nodiscard]] inline const SyncNodeSpec *as_sync(const Node &node) noexcept
{
    return std::get_if<SyncNodeSpec>(&node);
}

[[nodiscard]] inline bool is_fork_or_join(const Node &node) noexcept
{
    if (const auto *sync = as_sync(node))
    {
        return sync->kind == SyncNodeSpec::Kind::Fork || sync->kind == SyncNodeSpec::Kind::Join;
    }
    return false;
}

// Single-source-of-truth Task Dependency Graph.
// Nodes live in deterministic insertion order; lookup maps are derived or
// maintained cleanly without duplicating task attributes.
class Graph
{
  public:
    std::string name = "G";
    PlatformConfig platform;
    SchedulePolicy policy = SchedulePolicy::Fixed;
    bool has_policy = false;
    std::string raw_policy;
    std::vector<std::string> shared_locks;
    std::vector<ResourceSpec> resources;
    std::vector<EndToEndChain> chains;
    std::unordered_map<int, SchedulePolicy> core_policies;
    std::unordered_map<int, std::string> raw_core_policies;

    std::vector<StartBinding> start_bindings;
    std::vector<std::string> end_tasks;
    std::vector<PeriodicBinding> periodic_bindings;
    std::vector<EdgeSpec> edges;

    void add_node(Node node);
    void add_task(TaskSpec task);
    void add_sync(SyncNodeSpec sync);
    void erase_node(std::string_view id);
    void clear_nodes();

    [[nodiscard]] const std::vector<Node> &nodes() const noexcept
    {
        return nodes_;
    }

    [[nodiscard]] std::vector<Node> &nodes_mut() noexcept
    {
        return nodes_;
    }

    [[nodiscard]] const Node *find_node(std::string_view id) const;
    [[nodiscard]] Node *find_node(std::string_view id);
    [[nodiscard]] const TaskSpec *find_task(std::string_view id) const;
    [[nodiscard]] TaskSpec *find_task(std::string_view id);

    [[nodiscard]] std::vector<const TaskSpec *> tasks() const;
    [[nodiscard]] int period_of(std::string_view task_id) const noexcept;
    [[nodiscard]] LockKind lock_kind_of(std::string_view lock_name) const noexcept;
    [[nodiscard]] int lock_capacity_of(std::string_view lock_name) const noexcept;
    [[nodiscard]] int lock_initial_tokens_of(std::string_view lock_name) const noexcept;
    [[nodiscard]] bool lock_disables_irq(std::string_view lock_name) const noexcept;
    [[nodiscard]] const CoreSpec *core_spec(int core) const noexcept;
    [[nodiscard]] std::string core_type_of(int core) const;
    [[nodiscard]] double core_speed_of(int core) const noexcept;
    [[nodiscard]] int core_capacity_of(int core) const noexcept;
    [[nodiscard]] bool is_heterogeneous() const noexcept;
    [[nodiscard]] bool has_interrupts() const noexcept;
    [[nodiscard]] int effective_irq_priority(const TaskSpec &task) const noexcept;
    [[nodiscard]] int effective_place_capacity(const TaskSpec &task) const noexcept;
    [[nodiscard]] OverrunPolicy effective_overrun_policy(const TaskSpec &task) const noexcept;
    [[nodiscard]] int effective_preemption_cost(const TaskSpec &task) const noexcept;
    [[nodiscard]] int effective_preemption_cost(const TaskSpec &task, int core) const noexcept;
    [[nodiscard]] std::vector<TimeSegment> effective_time_for_core(const TaskSpec &task, int core) const;
    [[nodiscard]] std::vector<TaskSegment> effective_segments_for_core(const TaskSpec &task, int core) const;
    [[nodiscard]] std::pair<long long, long long> effective_bcet_wcet_for_core(const TaskSpec &task, int core) const;
    [[nodiscard]] std::vector<std::string> effective_used_locks(const TaskSpec &task, int core) const;
    [[nodiscard]] bool effective_has_suspend_segments(const TaskSpec &task, int core) const;
    [[nodiscard]] std::size_t effective_compute_segment_count(const TaskSpec &task, int core) const;
    [[nodiscard]] SchedulePolicy policy_for_core(int core) const noexcept;
    [[nodiscard]] std::vector<int> effective_allowed_cores(const TaskSpec &task) const;
    [[nodiscard]] std::set<std::string> collect_all_locks() const;
    [[nodiscard]] bool has_incoming_edge(std::string_view id) const noexcept;
    [[nodiscard]] bool has_outgoing_edge(std::string_view id) const noexcept;

    void rebuild_index();

  private:
    std::vector<Node> nodes_;
    std::unordered_map<std::string, std::size_t> index_by_id_;
};

} // namespace ptpn::tdg

#endif // PTPN_MODEL_TDG_GRAPH_H
