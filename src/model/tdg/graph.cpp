#include "model/tdg/graph.h"

#include <algorithm>

namespace ptpn::tdg
{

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
            locks.insert(task->locks.begin(), task->locks.end());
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
