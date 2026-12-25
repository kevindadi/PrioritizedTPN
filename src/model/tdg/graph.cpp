#include "model/tdg/graph.h"

#include <algorithm>

namespace ptpn::tdg
{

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
    for (const TaskSegment &seg : segments)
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
        if (*task.overrun_policy == OverrunPolicy::Drop)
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
        if (platform.overrun_policy == OverrunPolicy::Drop)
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
    if (task.preemption_cost.has_value())
    {
        return std::max(0, *task.preemption_cost);
    }
    return std::max(0, platform.preemption_cost);
}

SchedulePolicy Graph::policy_for_core(int core) const noexcept
{
    const auto it = core_policies.find(core);
    return it == core_policies.end() ? policy : it->second;
}

std::vector<int> Graph::effective_allowed_cores(const TaskSpec &task) const
{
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
    return std::any_of(edges.begin(), edges.end(), [&](const EdgeSpec &edge) { return edge.enters(id); });
}

bool Graph::has_outgoing_edge(std::string_view id) const noexcept
{
    return std::any_of(edges.begin(), edges.end(), [&](const EdgeSpec &edge) { return edge.leaves(id); });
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
