// ============================================================================
// Module: model/tdg/graph.cpp
// Role:   TDG graph accessors, heterogeneous core timing/speed scaling, and
//         effective per-task capacity/overrun/CRPD/policy resolution.
// Invariants:
//   - Heterogeneous speed scaling is strictly sound: scaled BCET never exceeds
//     exact `min / speed` (exact floor via IEEE-754 FMA), scaled WCET is never
//     below exact `max / speed` (exact ceil via IEEE-754 FMA), and overflow
//     past `kInfTime - 1` throws `std::overflow_error` rather than clamping.
//   - `effective_place_capacity` returns `1` explicitly for both `Drop` and
//     `Abort` overrun policies without falling through to platform queue depth.
// ============================================================================

#include "model/tdg/graph.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ptpn::tdg
{

namespace
{

// Conservatively scales a finite compute interval `[min_v, max_v]` by core `speed > 0`.
// Guarantees `smin <= min_v / speed` and `smax >= max_v / speed` in exact real arithmetic
// (verified via IEEE-754 `std::fma(k, speed, -v)` with zero multiplicative epsilon bias),
// while keeping exact integer quotients (`k * speed == v`) exact.
// Throws `std::overflow_error` if any bound reaches or exceeds `kInfTime`.
std::pair<int, int> scale_compute_bounds(int min_v, int max_v, double speed)
{
    if (!std::isfinite(speed) || speed <= 0.0 || speed == 1.0)
    {
        return {min_v, max_v};
    }
    const double max_finite = static_cast<double>(kInfTime - 1);

    const auto scale_lower = [&](int v) -> int {
        if (v <= 0)
        {
            return 0;
        }
        if (v >= kInfTime)
        {
            throw std::overflow_error("Cannot speed-scale infinite compute lower bound (kInfTime)");
        }
        const double vd = static_cast<double>(v);
        const double q = vd / speed;
        if (!std::isfinite(q) || std::floor(q) > max_finite)
        {
            throw std::overflow_error("Speed-scaled BCET overflows kInfTime");
        }
        double k = std::floor(q);
        // Enforce exact real inequality k * speed <= vd (exact floor).
        while (k > 0.0 && std::fma(k, speed, -vd) > 0.0)
        {
            k -= 1.0;
        }
        while (k + 1.0 <= max_finite && std::fma(k + 1.0, speed, -vd) <= 0.0)
        {
            k += 1.0;
        }
        if (k > max_finite)
        {
            throw std::overflow_error("Speed-scaled BCET overflows kInfTime");
        }
        return static_cast<int>(k);
    };

    const auto scale_upper = [&](int v) -> int {
        if (v <= 0)
        {
            return 0;
        }
        if (v >= kInfTime)
        {
            throw std::overflow_error("Cannot speed-scale infinite compute upper bound (kInfTime)");
        }
        const double vd = static_cast<double>(v);
        const double q = vd / speed;
        if (!std::isfinite(q) || std::ceil(q) > max_finite)
        {
            throw std::overflow_error("Speed-scaled WCET overflows kInfTime");
        }
        double k = std::ceil(q);
        // Enforce exact real inequality k * speed >= vd (exact ceil).
        while (std::fma(k, speed, -vd) < 0.0)
        {
            k += 1.0;
            if (k > max_finite)
            {
                throw std::overflow_error("Speed-scaled WCET overflows kInfTime");
            }
        }
        while (k > 1.0 && std::fma(k - 1.0, speed, -vd) >= 0.0)
        {
            k -= 1.0;
        }
        if (k > max_finite)
        {
            throw std::overflow_error("Speed-scaled WCET overflows kInfTime");
        }
        return std::max(1, static_cast<int>(k));
    };

    const int smin = scale_lower(min_v);
    const int smax = std::max(smin, scale_upper(max_v));
    return {smin, smax};
}

} // namespace

EdgeKind parse_edge_kind(std::string_view kind)
{
    if (kind.empty() || kind == "precedence" || kind == "control" || kind == "event")
    {
        return EdgeKind::Precedence;
    }
    if (kind == "branch" || kind == "xor")
    {
        return EdgeKind::Branch;
    }
    if (kind == "dataflow" || kind == "register" || kind == "blackboard" || kind == "shared_data")
    {
        return EdgeKind::Dataflow;
    }
    if (kind == "channel" || kind == "fifo" || kind == "queue")
    {
        return EdgeKind::Channel;
    }
    return EdgeKind::Unknown;
}

std::string to_string(EdgeKind kind)
{
    switch (kind)
    {
    case EdgeKind::Precedence:
        return "precedence";
    case EdgeKind::Branch:
        return "branch";
    case EdgeKind::Dataflow:
        return "dataflow";
    case EdgeKind::Channel:
        return "channel";
    case EdgeKind::Unknown:
    default:
        return "unknown";
    }
}

long long TaskSpec::compute_bcet() const noexcept
{
    long long total = 0;
    if (uses_explicit_segments())
    {
        for (const TaskSegment &seg : segments)
        {
            if (seg.kind == SegmentKind::Compute)
            {
                total += seg.min;
            }
        }
        return total;
    }
    for (const TimeSegment &seg : time)
    {
        total += seg.min;
    }
    return total;
}

long long TaskSpec::compute_wcet() const noexcept
{
    long long total = 0;
    if (uses_explicit_segments())
    {
        for (const TaskSegment &seg : segments)
        {
            if (seg.kind == SegmentKind::Compute)
            {
                total += seg.max;
            }
        }
        return total;
    }
    for (const TimeSegment &seg : time)
    {
        total += seg.max;
    }
    return total;
}

long long TaskSpec::suspend_min() const noexcept
{
    long long total = 0;
    for (const TaskSegment &seg : segments)
    {
        if (seg.kind == SegmentKind::Suspend)
        {
            total += seg.min;
        }
    }
    return total;
}

long long TaskSpec::suspend_max() const noexcept
{
    long long total = 0;
    for (const TaskSegment &seg : segments)
    {
        if (seg.kind == SegmentKind::Suspend)
        {
            total += seg.max;
        }
    }
    return total;
}

std::size_t TaskSpec::compute_segment_count() const noexcept
{
    if (!uses_explicit_segments())
    {
        return time.size();
    }
    std::size_t count = 0;
    for (const TaskSegment &seg : segments)
    {
        if (seg.kind == SegmentKind::Compute)
        {
            ++count;
        }
    }
    return count;
}

bool TaskSpec::has_suspend_segments() const noexcept
{
    return std::any_of(segments.begin(), segments.end(),
                       [](const TaskSegment &seg) { return seg.kind == SegmentKind::Suspend; });
}

std::vector<std::string> TaskSpec::used_locks() const
{
    if (!uses_explicit_segments())
    {
        return locks;
    }
    std::vector<std::string> out;
    const auto collect = [&](const std::vector<TaskSegment> &segs) {
        for (const TaskSegment &seg : segs)
        {
            if ((seg.kind == SegmentKind::Acquire || seg.kind == SegmentKind::Release) && !seg.lock.empty())
            {
                if (std::find(out.begin(), out.end(), seg.lock) == out.end())
                {
                    out.push_back(seg.lock);
                }
            }
        }
    };
    collect(segments);
    for (const auto &[type, segs] : segments_by_core_type)
    {
        (void)type;
        collect(segs);
    }
    for (const auto &[cid, segs] : segments_by_core)
    {
        (void)cid;
        collect(segs);
    }
    return out;
}

void Graph::add_node(Node node)
{
    const std::size_t idx = nodes_.size();
    nodes_.push_back(std::move(node));
    index_by_id_.try_emplace(node_id(nodes_.back()), idx);
}

void Graph::add_task(TaskSpec task)
{
    add_node(Node{std::move(task)});
}

void Graph::add_sync(SyncNodeSpec sync)
{
    add_node(Node{std::move(sync)});
}

void Graph::erase_node(std::string_view id)
{
    std::erase_if(nodes_, [&](const Node &n) { return node_id(n) == id; });
    rebuild_index();
}

void Graph::clear_nodes()
{
    nodes_.clear();
    index_by_id_.clear();
}

const Node *Graph::find_node(std::string_view id) const
{
    const auto it = index_by_id_.find(std::string(id));
    if (it == index_by_id_.end() || it->second >= nodes_.size())
    {
        return nullptr;
    }
    return &nodes_[it->second];
}

Node *Graph::find_node(std::string_view id)
{
    const auto it = index_by_id_.find(std::string(id));
    if (it == index_by_id_.end() || it->second >= nodes_.size())
    {
        return nullptr;
    }
    return &nodes_[it->second];
}

const TaskSpec *Graph::find_task(std::string_view id) const
{
    const Node *node = find_node(id);
    return node != nullptr ? as_task(*node) : nullptr;
}

TaskSpec *Graph::find_task(std::string_view id)
{
    Node *node = find_node(id);
    return node != nullptr ? as_task(*node) : nullptr;
}

std::vector<const TaskSpec *> Graph::tasks() const
{
    std::vector<const TaskSpec *> result;
    for (const Node &node : nodes_)
    {
        if (const auto *task = as_task(node))
        {
            result.push_back(task);
        }
    }
    return result;
}

int Graph::period_of(std::string_view task_id) const noexcept
{
    for (const PeriodicBinding &binding : periodic_bindings)
    {
        if (binding.task == task_id && binding.period > 0)
        {
            return binding.period;
        }
    }
    return 0;
}

LockKind Graph::lock_kind_of(std::string_view lock_name) const noexcept
{
    for (const ResourceSpec &res : resources)
    {
        if (res.id == lock_name)
        {
            return res.kind;
        }
    }
    return lock_kind_from_name(lock_name);
}

int Graph::lock_capacity_of(std::string_view lock_name) const noexcept
{
    for (const ResourceSpec &res : resources)
    {
        if (res.id == lock_name)
        {
            return std::max(1, res.capacity);
        }
    }
    return 1;
}

int Graph::lock_initial_tokens_of(std::string_view lock_name) const noexcept
{
    for (const ResourceSpec &res : resources)
    {
        if (res.id == lock_name)
        {
            const int cap = std::max(1, res.capacity);
            const int init = res.initial_tokens.value_or(cap);
            return std::clamp(init, 0, cap);
        }
    }
    return 1;
}

bool Graph::lock_disables_irq(std::string_view lock_name) const noexcept
{
    for (const ResourceSpec &res : resources)
    {
        if (res.id == lock_name)
        {
            return res.kind == LockKind::Spin && res.disable_irq;
        }
    }
    return false;
}

const CoreSpec *Graph::core_spec(int core) const noexcept
{
    for (const CoreSpec &spec : platform.cores)
    {
        if (spec.id == core)
        {
            return &spec;
        }
    }
    return nullptr;
}

std::string Graph::core_type_of(int core) const
{
    if (const CoreSpec *spec = core_spec(core))
    {
        return spec->type;
    }
    return {};
}

double Graph::core_speed_of(int core) const noexcept
{
    if (const CoreSpec *spec = core_spec(core))
    {
        return (std::isfinite(spec->speed) && spec->speed > 0.0) ? spec->speed : 1.0;
    }
    return 1.0;
}

int Graph::core_capacity_of(int core) const noexcept
{
    if (const CoreSpec *spec = core_spec(core); spec != nullptr && spec->capacity.has_value())
    {
        return std::max(1, *spec->capacity);
    }
    return std::max(1, platform.cores_per_cpu);
}

bool Graph::is_heterogeneous() const noexcept
{
    if (!platform.cores.empty())
    {
        return true;
    }
    for (const Node &node : nodes_)
    {
        if (const auto *task = as_task(node))
        {
            if (task->has_allowed_core_types || !task->time_by_core_type.empty() || !task->time_by_core.empty() ||
                !task->segments_by_core_type.empty() || !task->segments_by_core.empty())
            {
                return true;
            }
        }
    }
    return false;
}

bool Graph::has_interrupts() const noexcept
{
    return std::any_of(nodes_.begin(), nodes_.end(), [](const Node &n) {
        const auto *task = as_task(n);
        return task != nullptr && task->is_isr;
    });
}

int Graph::effective_irq_priority(const TaskSpec &task) const noexcept
{
    return task.has_irq_priority ? task.irq_priority : task.priority;
}

OverrunPolicy Graph::effective_overrun_policy(const TaskSpec &task) const noexcept
{
    if (task.overrun_policy.has_value())
    {
        return *task.overrun_policy;
    }
    if (task.queue_depth.has_value())
    {
        return *task.queue_depth > 1 ? OverrunPolicy::Queue : OverrunPolicy::Drop;
    }
    if (platform.has_overrun_policy)
    {
        return platform.overrun_policy;
    }
    if (platform.queue_depth.has_value())
    {
        return *platform.queue_depth > 1 ? OverrunPolicy::Queue : OverrunPolicy::Drop;
    }
    if (platform.task_place_capacity > 1)
    {
        return OverrunPolicy::Queue;
    }
    return OverrunPolicy::Drop;
}

int Graph::effective_place_capacity(const TaskSpec &task) const noexcept
{
    if (task.overrun_policy.has_value())
    {
        if (*task.overrun_policy == OverrunPolicy::Drop || *task.overrun_policy == OverrunPolicy::Abort)
        {
            return 1;
        }
        if (*task.overrun_policy == OverrunPolicy::Queue)
        {
            if (task.queue_depth.has_value())
            {
                return std::max(1, *task.queue_depth);
            }
            return std::max(2, platform.queue_depth.value_or(platform.task_place_capacity));
        }
    }
    if (task.queue_depth.has_value())
    {
        return std::max(1, *task.queue_depth);
    }
    if (platform.has_overrun_policy)
    {
        if (platform.overrun_policy == OverrunPolicy::Drop || platform.overrun_policy == OverrunPolicy::Abort)
        {
            return 1;
        }
        if (platform.overrun_policy == OverrunPolicy::Queue)
        {
            return std::max(1, platform.queue_depth.value_or(std::max(2, platform.task_place_capacity)));
        }
    }
    if (platform.queue_depth.has_value())
    {
        return std::max(1, *platform.queue_depth);
    }
    return std::max(1, platform.task_place_capacity);
}

int Graph::effective_preemption_cost(const TaskSpec &task) const noexcept
{
    return effective_preemption_cost(task, task.core);
}

int Graph::effective_preemption_cost(const TaskSpec &task, int core) const noexcept
{
    if (task.preemption_cost.has_value())
    {
        return std::max(0, *task.preemption_cost);
    }
    if (const CoreSpec *spec = core_spec(core); spec != nullptr && spec->preemption_cost.has_value())
    {
        return std::max(0, *spec->preemption_cost);
    }
    return std::max(0, platform.preemption_cost);
}

std::vector<TimeSegment> Graph::effective_time_for_core(const TaskSpec &task, int core) const
{
    if (const auto it = task.time_by_core.find(core); it != task.time_by_core.end())
    {
        return it->second;
    }
    const std::string ctype = core_type_of(core);
    if (!ctype.empty())
    {
        if (const auto it = task.time_by_core_type.find(ctype); it != task.time_by_core_type.end())
        {
            return it->second;
        }
    }
    std::vector<TimeSegment> out = task.time;
    const double speed = core_speed_of(core);
    if (speed != 1.0)
    {
        for (TimeSegment &seg : out)
        {
            const auto [smin, smax] = scale_compute_bounds(seg.min, seg.max, speed);
            seg.min = smin;
            seg.max = smax;
        }
    }
    return out;
}

std::vector<TaskSegment> Graph::effective_segments_for_core(const TaskSpec &task, int core) const
{
    if (const auto it = task.segments_by_core.find(core); it != task.segments_by_core.end())
    {
        return it->second;
    }
    const std::string ctype = core_type_of(core);
    if (!ctype.empty())
    {
        if (const auto it = task.segments_by_core_type.find(ctype); it != task.segments_by_core_type.end())
        {
            return it->second;
        }
    }
    std::vector<TaskSegment> out = task.segments;
    const double speed = core_speed_of(core);
    if (speed != 1.0)
    {
        for (TaskSegment &seg : out)
        {
            if (seg.kind == SegmentKind::Compute)
            {
                const auto [smin, smax] = scale_compute_bounds(seg.min, seg.max, speed);
                seg.min = smin;
                seg.max = smax;
            }
        }
    }
    return out;
}

std::pair<long long, long long> Graph::effective_bcet_wcet_for_core(const TaskSpec &task, int core) const
{
    long long bcet = 0;
    long long wcet = 0;
    if (task.uses_explicit_segments())
    {
        for (const TaskSegment &seg : effective_segments_for_core(task, core))
        {
            if (seg.kind == SegmentKind::Compute)
            {
                bcet += seg.min;
                wcet += seg.max;
            }
        }
        return {bcet, wcet};
    }
    for (const TimeSegment &seg : effective_time_for_core(task, core))
    {
        bcet += seg.min;
        wcet += seg.max;
    }
    return {bcet, wcet};
}

std::vector<std::string> Graph::effective_used_locks(const TaskSpec &task, int core) const
{
    if (!task.uses_explicit_segments())
    {
        return task.locks;
    }
    std::vector<std::string> out;
    for (const TaskSegment &seg : effective_segments_for_core(task, core))
    {
        if ((seg.kind == SegmentKind::Acquire || seg.kind == SegmentKind::Release) && !seg.lock.empty())
        {
            if (std::find(out.begin(), out.end(), seg.lock) == out.end())
            {
                out.push_back(seg.lock);
            }
        }
    }
    return out;
}

bool Graph::effective_has_suspend_segments(const TaskSpec &task, int core) const
{
    if (!task.uses_explicit_segments())
    {
        return false;
    }
    const auto segs = effective_segments_for_core(task, core);
    return std::any_of(segs.begin(), segs.end(),
                       [](const TaskSegment &seg) { return seg.kind == SegmentKind::Suspend; });
}

std::size_t Graph::effective_compute_segment_count(const TaskSpec &task, int core) const
{
    if (!task.uses_explicit_segments())
    {
        return effective_time_for_core(task, core).size();
    }
    std::size_t count = 0;
    for (const TaskSegment &seg : effective_segments_for_core(task, core))
    {
        if (seg.kind == SegmentKind::Compute)
        {
            ++count;
        }
    }
    return count;
}

SchedulePolicy Graph::policy_for_core(int core) const noexcept
{
    const auto it = core_policies.find(core);
    if (it != core_policies.end())
    {
        return it->second;
    }
    if (const CoreSpec *spec = core_spec(core); spec != nullptr && spec->policy.has_value())
    {
        return *spec->policy;
    }
    return policy;
}

std::vector<int> Graph::effective_allowed_cores(const TaskSpec &task) const
{
    std::vector<int> by_type;
    if (task.has_allowed_core_types)
    {
        for (int c = 0; c < platform.num_cpus; ++c)
        {
            const std::string ctype = core_type_of(c);
            if (!ctype.empty() &&
                std::find(task.allowed_core_types.begin(), task.allowed_core_types.end(), ctype) !=
                    task.allowed_core_types.end())
            {
                by_type.push_back(c);
            }
        }
        if (task.has_allowed_cores)
        {
            std::vector<int> intersected;
            for (const int c : task.allowed_cores)
            {
                if (std::find(by_type.begin(), by_type.end(), c) != by_type.end())
                {
                    intersected.push_back(c);
                }
            }
            return intersected;
        }
        return by_type;
    }
    if (task.has_allowed_cores && !task.allowed_cores.empty())
    {
        return task.allowed_cores;
    }
    return {task.core};
}

std::set<std::string> Graph::collect_all_locks() const
{
    std::set<std::string> locks(shared_locks.begin(), shared_locks.end());
    for (const ResourceSpec &res : resources)
    {
        if (!res.id.empty())
        {
            locks.insert(res.id);
        }
    }
    for (const Node &node : nodes_)
    {
        if (const auto *task = as_task(node))
        {
            const auto used = task->used_locks();
            locks.insert(used.begin(), used.end());
        }
    }
    return locks;
}

bool Graph::has_incoming_edge(std::string_view id) const noexcept
{
    return std::any_of(edges.begin(), edges.end(), [&](const EdgeSpec &edge) {
        return !edge.is_non_blocking_dataflow() && !edge.is_dashed() && edge.enters(id);
    });
}

bool Graph::has_outgoing_edge(std::string_view id) const noexcept
{
    return std::any_of(edges.begin(), edges.end(), [&](const EdgeSpec &edge) {
        return !edge.is_non_blocking_dataflow() && !edge.is_dashed() && edge.leaves(id);
    });
}

void Graph::rebuild_index()
{
    index_by_id_.clear();
    index_by_id_.reserve(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i)
    {
        index_by_id_.try_emplace(node_id(nodes_[i]), i);
    }
}

} // namespace ptpn::tdg
