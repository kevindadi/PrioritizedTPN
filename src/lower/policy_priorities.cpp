#include "lower/policy_priorities.h"

#include <algorithm>
#include <map>
#include <vector>

namespace ptpn::lower {

namespace {

bool computes_priorities(tdg::SchedulePolicy policy) noexcept {
  return policy == tdg::SchedulePolicy::Rm || policy == tdg::SchedulePolicy::Dm;
}

int priority_key(tdg::SchedulePolicy policy, const tdg::TaskSpec& task, int period) noexcept {
  if (policy == tdg::SchedulePolicy::Rm) {
    return period;
  }
  return task.deadline > 0 ? task.deadline : period;
}

}  // namespace

std::unordered_map<std::string, int> compute_effective_priorities(const tdg::Graph& graph) {
  const auto task_list = graph.tasks();
  if (!computes_priorities(graph.policy)) {
    std::unordered_map<std::string, int> current;
    current.reserve(task_list.size());
    for (const tdg::TaskSpec* task : task_list) {
      current.emplace(task->id, task->priority);
    }
    return current;
  }

  std::map<std::string, int> key_of;
  std::vector<int> distinct_keys;
  for (const tdg::TaskSpec* task : task_list) {
    const int key = priority_key(graph.policy, *task, graph.period_of(task->id));
    key_of.emplace(task->id, key);
    if (key > 0) {
      distinct_keys.push_back(key);
    }
  }

  std::sort(distinct_keys.begin(), distinct_keys.end());
  distinct_keys.erase(std::unique(distinct_keys.begin(), distinct_keys.end()), distinct_keys.end());

  std::map<int, int> rank_of_key;
  for (std::size_t i = 0; i < distinct_keys.size(); ++i) {
    rank_of_key.emplace(distinct_keys[i], static_cast<int>(distinct_keys.size() - i));
  }

  std::unordered_map<std::string, int> priorities;
  priorities.reserve(key_of.size());
  for (const auto& [name, key] : key_of) {
    priorities.emplace(name, key > 0 ? rank_of_key.at(key) : 0);
  }
  return priorities;
}

tdg::Graph resolve_policy_priorities(const tdg::Graph& graph) {
  if (!computes_priorities(graph.policy)) {
    return graph;
  }
  tdg::Graph resolved = graph;
  const auto priorities = compute_effective_priorities(resolved);
  for (tdg::Node& node : resolved.nodes_mut()) {
    if (auto* task = tdg::as_task(node)) {
      if (const auto it = priorities.find(task->id); it != priorities.end()) {
        task->priority = it->second;
      }
    }
  }
  return resolved;
}

}  // namespace ptpn::lower
