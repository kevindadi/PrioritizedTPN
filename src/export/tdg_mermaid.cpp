#include "export/tdg_mermaid.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "common/checked_output.h"
#include "model/tdg.h"

namespace {

bool is_mermaid_reserved_id(const std::string& id) {
  static const std::unordered_set<std::string> kReserved = {
      "end",      "subgraph", "direction", "flowchart", "graph",  "style",
      "classDef", "class",    "click",     "linkStyle", "default"};
  if (kReserved.count(id) > 0) {
    return true;
  }
  std::string lower;
  lower.reserve(id.size());
  for (unsigned char ch : id) {
    lower.push_back(static_cast<char>(std::tolower(ch)));
  }
  return lower == "end";
}

std::string mermaid_node_id(const std::string& raw) {
  std::string sanitized;
  sanitized.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (std::isalnum(ch) || ch == '_') {
      sanitized.push_back(static_cast<char>(ch));
    } else {
      sanitized.push_back('_');
    }
  }
  if (sanitized.empty() || std::isdigit(static_cast<unsigned char>(sanitized.front())) ||
      is_mermaid_reserved_id(sanitized)) {
    return "node_" + sanitized;
  }
  return sanitized;
}

std::string escape_mermaid_label(const std::string& text) {
  std::string escaped;
  escaped.reserve(text.size());
  for (char ch : text) {
    if (ch == '"') {
      escaped += "#quot;";
    } else if (ch == '\r') {
      continue;
    } else if (ch == '\n') {
      escaped += "\\n";
    } else {
      escaped.push_back(ch);
    }
  }
  return escaped;
}

std::string format_segment_label(int index, const std::vector<std::string>& locks) {
  const int lock_count = static_cast<int>(locks.size());
  if (lock_count == 0) {
    return "exec";
  }
  if (lock_count == 1) {
    switch (index) {
      case 0:
        return "pre";
      case 1:
        return "cs:" + locks[0];
      case 2:
        return "post";
      default:
        return "seg" + std::to_string(index);
    }
  }
  if (index < lock_count) {
    return index == 0 ? "pre:" + locks[0] : "cs:" + locks[index - 1];
  }
  if (index == lock_count) {
    return "cs:" + locks[lock_count - 1];
  }
  return "post" + std::to_string(index - lock_count);
}

std::string lock_type_tag(const std::string& lock_name) {
  switch (get_lock_type(lock_name)) {
    case LockType::MUTEX:
      return "[M]";
    case LockType::SPIN:
      return "[S]";
    case LockType::UNKNOWN:
    default:
      return "[?]";
  }
}

std::string format_locks(const std::vector<std::string>& locks) {
  std::ostringstream oss;
  for (size_t i = 0; i < locks.size(); ++i) {
    if (i > 0) {
      oss << ' ';
    }
    oss << lock_type_tag(locks[i]) << locks[i];
  }
  return oss.str();
}

std::string build_task_label(
    const TaskNode& task, const tdg::TDG& tdg, const std::set<std::string>& start_names,
    const std::set<std::string>& end_names,
    const std::unordered_map<std::string, int>& periodic_map) {
  std::ostringstream line1;
  line1 << task.name;
  if (start_names.count(task.name) > 0) {
    line1 << " [start]";
  }
  if (end_names.count(task.name) > 0) {
    line1 << " [end]";
  }

  std::ostringstream line2;
  line2 << "prio=" << task.priority;
  if (const auto pit = periodic_map.find(task.name); pit != periodic_map.end()) {
    line2 << " period=" << pit->second;
  }
  if (task.deadline > 0) {
    line2 << " dl=" << task.deadline;
  }
  if (const auto ait = tdg.task_allowed_cores.find(task.name);
      ait != tdg.task_allowed_cores.end() && ait->second.size() > 1) {
    line2 << " cores={";
    for (size_t i = 0; i < ait->second.size(); ++i) {
      if (i > 0) {
        line2 << ',';
      }
      line2 << ait->second[i];
    }
    line2 << '}';
  }

  std::ostringstream line3;
  if (task.time.empty()) {
    line3 << "time=pending";
  } else {
    for (size_t i = 0; i < task.time.size(); ++i) {
      if (i > 0) {
        line3 << ", ";
      }
      line3 << format_segment_label(static_cast<int>(i), task.lock) << '='
            << format_time_range(task.time[i]);
    }
  }

  std::string label = escape_mermaid_label(line1.str()) + "\\n" +
                      escape_mermaid_label(line2.str()) + "\\n" +
                      escape_mermaid_label(line3.str());
  if (!task.lock.empty()) {
    label += "\\n" + escape_mermaid_label("locks=" + format_locks(task.lock));
  }
  return label;
}

void write_node_declaration(
    std::ostringstream& oss, const std::string& indent, const NodeType& node, const tdg::TDG& tdg,
    const std::set<std::string>& start_names, const std::set<std::string>& end_names,
    const std::unordered_map<std::string, int>& periodic_map) {
  visit_node(node, [&](const auto& typed_node) {
    using Node = std::decay_t<decltype(typed_node)>;
    const std::string id = mermaid_node_id(typed_node.name);
    if constexpr (std::is_same_v<Node, TaskNode>) {
      oss << indent << id << "[\""
          << build_task_label(typed_node, tdg, start_names, end_names, periodic_map) << "\"]\n";
    } else if constexpr (std::is_same_v<Node, ForkTask>) {
      oss << indent << id << "{{\"" << escape_mermaid_label(typed_node.name) << "\\nfork\"}}\n";
    } else if constexpr (std::is_same_v<Node, JoinTask>) {
      oss << indent << id << "{{\"" << escape_mermaid_label(typed_node.name) << "\\njoin\"}}\n";
    } else {
      oss << indent << id << "([\"" << escape_mermaid_label(typed_node.name) << "\\nempty\"])\n";
    }
  });
}

int node_core_group(const NodeType& node) {
  return visit_node(node, [](const auto& typed_node) -> int {
    using Node = std::decay_t<decltype(typed_node)>;
    if constexpr (std::is_same_v<Node, TaskNode>) {
      return typed_node.core;
    } else if constexpr (std::is_same_v<Node, ForkTask> || std::is_same_v<Node, JoinTask>) {
      return typed_node.core >= 0 ? typed_node.core : -1;
    } else {
      return -1;
    }
  });
}

}  // namespace

namespace tdg {

std::string to_mermaid_string(const TDG& tdg) {
  std::set<std::string> start_names;
  for (const auto& binding : tdg.start_tasks) {
    if (binding.tokens > 0) {
      start_names.insert(binding.task);
    }
  }
  std::set<std::string> end_names(tdg.end_tasks.begin(), tdg.end_tasks.end());
  std::unordered_map<std::string, int> periodic_map;
  for (const auto& binding : tdg.periodic_tasks) {
    periodic_map[binding.task] = binding.period;
  }

  std::map<int, std::vector<std::pair<std::string, const NodeType*>>> core_groups;
  std::vector<std::pair<std::string, const NodeType*>> unpinned_nodes;

  for (const auto& [name, node] : tdg.nodes_type) {
    const int core = node_core_group(node);
    if (core >= 0) {
      core_groups[core].emplace_back(name, &node);
    } else {
      unpinned_nodes.emplace_back(name, &node);
    }
  }

  const auto by_name = [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; };
  for (auto& [core, nodes] : core_groups) {
    (void)core;
    std::sort(nodes.begin(), nodes.end(), by_name);
  }
  std::sort(unpinned_nodes.begin(), unpinned_nodes.end(), by_name);

  std::ostringstream oss;
  oss << "flowchart LR\n";

  for (const auto& [core, nodes] : core_groups) {
    oss << "  subgraph core_" << core << "[\"Core " << core << "\"]\n";
    for (const auto& [name, node] : nodes) {
      (void)name;
      write_node_declaration(oss, "    ", *node, tdg, start_names, end_names, periodic_map);
    }
    oss << "  end\n";
  }

  for (const auto& [name, node] : unpinned_nodes) {
    (void)name;
    write_node_declaration(oss, "  ", *node, tdg, start_names, end_names, periodic_map);
  }

  std::vector<const TdgEdge*> edges;
  edges.reserve(tdg.tdg_edges.size());
  for (const auto& edge : tdg.tdg_edges) {
    edges.push_back(&edge);
  }
  std::sort(edges.begin(), edges.end(), [](const TdgEdge* lhs, const TdgEdge* rhs) {
    if (lhs->source != rhs->source) {
      return lhs->source < rhs->source;
    }
    if (lhs->target != rhs->target) {
      return lhs->target < rhs->target;
    }
    if (lhs->label != rhs->label) {
      return lhs->label < rhs->label;
    }
    return lhs->style < rhs->style;
  });

  for (const TdgEdge* edge : edges) {
    const std::string src = mermaid_node_id(edge->source);
    const std::string dst = mermaid_node_id(edge->target);
    oss << "  " << src << ' ';
    if (edge->is_dashed()) {
      if (edge->label.empty()) {
        oss << "-.->";
      } else {
        oss << "-. \"" << escape_mermaid_label(edge->label) << "\" .->";
      }
    } else {
      if (edge->label.empty()) {
        oss << "-->";
      } else {
        oss << "-- \"" << escape_mermaid_label(edge->label) << "\" -->";
      }
    }
    oss << ' ' << dst << '\n';
  }

  return oss.str();
}

bool export_to_mermaid(const TDG& tdg, const std::string& output_path) {
  spdlog::info("[MERMAID] Exporting to: {}", output_path);

  std::ofstream file(output_path);
  if (!file.is_open()) {
    spdlog::error("[MERMAID] Failed to create file: {}", output_path);
    return false;
  }

  file << to_mermaid_string(tdg);
  // Flush and close before logging success so delayed write errors (for
  // example ENOSPC on /dev/full) are observed.
  if (!ptpn::finish_output(file)) {
    spdlog::error("[MERMAID] Failed to write file: {}", output_path);
    return false;
  }

  spdlog::info("[MERMAID] Exported {} nodes, {} edges to {}", tdg.nodes_type.size(),
               tdg.tdg_edges.size(), output_path);
  return true;
}

}  // namespace tdg
