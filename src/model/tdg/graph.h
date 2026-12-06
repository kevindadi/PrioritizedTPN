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
/// optional segment-level preemption override.
struct TimeSegment
{
    int min = 0;
    int max = 0;
    std::optional<bool> preemptible;
    std::optional<int> priority;

    auto operator<=>(const TimeSegment &) const = default;
};

/// Input trigger semantics when a task has multiple incoming precedence edges.
enum class JoinPolicy
{
    Or,
    And
};

/// Dependency edge semantics: `Precedence` (AND-broadcast) or `Branch` (XOR choice).
enum class EdgeKind
{
    Precedence,
    Branch
};

/// Explicit resource declaration distinguishing suspendable mutexes from spinlocks.
struct ResourceSpec
{
    std::string id;
    LockKind kind = LockKind::Mutex;
    std::string raw_kind;
};

/// End-to-end task sequence tracked for aggregate latency and deadline verification.
struct EndToEndChain
{
    std::string id;
    std::vector<std::string> tasks;
    int deadline = 0;
    bool has_deadline = false;
};

/// Metadata describing how a task's execution bounds were obtained.
struct WcetProvenance
{
    std::string kind = "model";
    std::string method;
    std::string artifact;

    auto operator<=>(const WcetProvenance &) const = default;
};

/// Task node specification in a TDG. A task with `k` locks must declare `2*k + 1`
/// execution segments (pre-CS, CS, post-CS) unless its WCET kind is `"pending"`.
struct TaskSpec
{
    std::string id;
    int core = 0;
    bool has_core = false;
    int priority = 100;
    bool has_priority = false;
    // Absolute deadline; 0 means unspecified (defaults to period when periodic).
    int deadline = 0;
    bool has_deadline = false;
    // Explicit allowed_cores domain; empty when omitted (effective domain {core}).
    std::vector<int> allowed_cores;
    bool has_allowed_cores = false;
    std::optional<bool> preemptible;
    JoinPolicy join_policy = JoinPolicy::Or;
    std::vector<TimeSegment> time;
    std::vector<std::string> locks;
    WcetProvenance wcet;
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

/// Directed edge connecting two TDG nodes with an optional `[min, max]` delay label.
struct EdgeSpec
{
    std::string source;
    std::string target;
    std::string label;
    std::string style;
    EdgeKind kind = EdgeKind::Precedence;
    std::string raw_kind;

    [[nodiscard]] bool is_self_loop() const noexcept
    {
        return source == target;
    }

    [[nodiscard]] bool is_dashed() const noexcept
    {
        return style.find("dashed") != std::string::npos;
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

/// Target hardware and Petri-net place saturation configuration.
struct PlatformConfig
{
    int num_cpus = 1;
    int cores_per_cpu = 1;
    int task_place_capacity = 1;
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
