#include "app/describe.h"

#include <algorithm>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/common.h"
#include "app/input.h"
#include "lower/tdg2pn/policy_priorities.h"
#include "model/tdg.h"
#include "model/types.h"
#include "parse/json.h"

namespace app {

namespace {

const char* task_kind_name(TaskType type) {
  switch (type) {
    case TaskType::PERIOD:
      return "periodic";
    case TaskType::APERIOD:
      return "aperiodic";
    case TaskType::INTERRUPT:
      return "interrupt";
    case TaskType::NORMAL:
    default:
      return "normal (one-shot)";
  }
}

std::string join(const std::vector<std::string>& values, const std::string& separator) {
  std::string out;
  for (const std::string& value : values) {
    if (!out.empty()) {
      out += separator;
    }
    out += value;
  }
  return out;
}

std::string describe_segments(const TaskNode& task) {
  // The lowering rule is 2*lock_count+1 intervals: pre-critical, then for each
  // lock a critical section followed by the next pre/post segment.
  std::ostringstream out;
  const size_t locks = task.lock.size();
  for (size_t i = 0; i < task.time.size(); ++i) {
    if (i) {
      out << " | ";
    }
    if (locks > 0 && i % 2 == 1 && (i - 1) / 2 < locks) {
      out << task.lock[(i - 1) / 2] << " critical section ";
    } else if (locks > 0 && i > 0 && i == 2 * locks) {
      out << "post-critical ";
    } else if (locks > 0 && i % 2 == 0 && i > 0) {
      out << "between locks ";
    } else if (locks > 0) {
      out << "pre-critical ";
    }
    out << "[" << task.time[i].first << ", " << task.time[i].second << "]";
  }
  return out.str();
}

bool is_sync_node(const tdg::TDG& tdg, const std::string& name) {
  const auto it = tdg.nodes_type.find(name);
  if (it == tdg.nodes_type.end()) {
    return false;
  }
  return is_fork_or_join(it->second);
}

bool is_fork_node(const tdg::TDG& tdg, const std::string& name) {
  const auto it = tdg.nodes_type.find(name);
  return it != tdg.nodes_type.end() && std::holds_alternative<ForkTask>(it->second);
}

struct SyncNodeLinks {
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
};

SyncNodeLinks sync_node_links(const tdg::TDG& tdg, const std::string& node) {
  SyncNodeLinks links;
  for (const TdgEdge& edge : tdg.tdg_edges) {
    if (edge.target == node && !is_sync_node(tdg, edge.source)) {
      links.inputs.push_back(edge.source);
    }
    if (edge.source == node && !is_sync_node(tdg, edge.target)) {
      links.outputs.push_back(edge.target);
    }
  }
  return links;
}

bool periodic_of_task(const tdg::TDG& tdg, const std::string& name) {
  return std::any_of(tdg.periodic_tasks.begin(), tdg.periodic_tasks.end(),
                     [&](const PeriodicBinding& binding) { return binding.task == name; });
}

}  // namespace

std::string build_model_description(const tdg::TDG& tdg, const ptpn::Diagnostics& validation,
                                    const DescribeOptions& options) {
  std::ostringstream out;
  const std::string policy =
      options.policy_override.empty() ? schedule_policy_to_string(tdg.policy)
                                      : options.policy_override;
  out << "model: " << tdg.num_cpus << " core(s), cores_per_cpu " << tdg.cores_per_cpu
      << ", policy " << policy << ", tie " << options.tie_mode << "\n";
  out << "  priority semantics: higher value = higher priority; tasks without an explicit "
         "priority use 100\n";
  out << "  deadline semantics: relative to each job's release (a response-time budget)\n";

  // RM/DM recompute priorities during lowering; show the effective ranks.
  std::unordered_map<std::string, int> computed;
  if (tdg.policy == SchedulePolicy::RM || tdg.policy == SchedulePolicy::DM) {
    computed = converter::detail::compute_policy_priorities(tdg);
  }

  out << "\ntasks\n";
  for (const NodeType& node : tdg.all_task) {
    const TaskNode* task = as_task_node(node);
    if (task == nullptr) {
      continue;
    }
    const std::string kind = periodic_of_task(tdg, task->name) ? "periodic"
                                                               : task_kind_name(task->task_type);
    out << "  " << task->name << ": " << kind << ", core " << task->core;
    if (const auto allowed_it = tdg.task_allowed_cores.find(task->name);
        allowed_it != tdg.task_allowed_cores.end() && allowed_it->second.size() > 1) {
      std::vector<std::string> allowed;
      allowed.reserve(allowed_it->second.size());
      for (int core_id : allowed_it->second) {
        allowed.push_back(std::to_string(core_id));
      }
      out << " (allowed {" << join(allowed, ", ") << "})";
    }
    const auto computed_it = computed.find(task->name);
    if (computed_it != computed.end()) {
      out << ", priority " << task->priority << " (the " << policy << " policy computes "
          << computed_it->second << " during lowering)";
    } else {
      out << ", priority " << task->priority;
    }
    out << "\n";
    if (task->deadline > 0) {
      out << "    deadline " << task->deadline << " (relative to release)\n";
    }
    out << "    execution: " << describe_segments(*task) << " (" << task->time.size()
        << (task->time.size() == 1 ? " segment" : " segments") << ")\n";
  }

  const auto periodic_of = [&](const std::string& name) -> const PeriodicBinding* {
    const auto it = std::find_if(tdg.periodic_tasks.begin(), tdg.periodic_tasks.end(),
                                 [&](const PeriodicBinding& binding) {
                                   return binding.task == name;
                                 });
    return it == tdg.periodic_tasks.end() ? nullptr : &*it;
  };
  const auto is_started = [&](const std::string& name) {
    return std::any_of(tdg.start_tasks.begin(), tdg.start_tasks.end(),
                       [&](const StartBinding& binding) { return binding.task == name; });
  };

  out << "\nreleases\n";
  for (const NodeType& node : tdg.all_task) {
    const TaskNode* task = as_task_node(node);
    if (task == nullptr) {
      continue;
    }
    std::vector<std::string> sources;
    if (is_started(task->name)) {
      sources.push_back("t=0 (start binding)");
    }
    if (const PeriodicBinding* periodic = periodic_of(task->name); periodic != nullptr) {
      sources.push_back("every " + std::to_string(periodic->period) +
                        " engine ticks (first release at " + std::to_string(periodic->period) +
                        (is_started(task->name) ? "; the start binding adds t=0)" : ")"));
    }
    for (const TdgEdge& edge : tdg.tdg_edges) {
      if (edge.target != task->name || edge.source == task->name) {
        continue;
      }
      if (is_sync_node(tdg, edge.source)) {
        const SyncNodeLinks links = sync_node_links(tdg, edge.source);
        const bool fork = is_fork_node(tdg, edge.source);
        sources.push_back(std::string(fork ? "when " : "when all of ") + join(links.inputs, ", ") +
                          (fork ? " completes (through the fork " : " complete (through the join ") +
                          edge.source + ")");
      } else {
        sources.push_back("when " + edge.source + " completes");
      }
    }
    if (sources.empty()) {
      out << "  " << task->name << ": never released (no start binding, no period, no edge)\n";
      continue;
    }
    out << "  " << task->name << ": " << join(sources, "; ") << "\n";
  }

  out << "\ndependencies\n";
  std::vector<std::string> plain;
  std::set<std::string> reported_sync;
  std::unordered_map<std::string, std::vector<std::string>> plain_targets_by_source;
  std::unordered_map<std::string, std::vector<std::string>> plain_sources_by_target;
  std::vector<std::string> source_order;
  std::vector<std::string> target_order;

  for (const TdgEdge& edge : tdg.tdg_edges) {
    if (is_sync_node(tdg, edge.source) || is_sync_node(tdg, edge.target)) {
      const std::string node = is_sync_node(tdg, edge.source) ? edge.source : edge.target;
      if (!reported_sync.insert(node).second) {
        continue;
      }
      const SyncNodeLinks links = sync_node_links(tdg, node);
      if (is_fork_node(tdg, node)) {
        out << "  {" << join(links.inputs, ", ") << "} -> {" << join(links.outputs, ", ")
            << "}: AND fork (" << node << "): every target is released when the source "
               "completes\n";
      } else {
        out << "  {" << join(links.inputs, ", ") << "} -> {" << join(links.outputs, ", ")
            << "}: AND join (" << node << "): the target waits for every source\n";
      }
      continue;
    }
    if (edge.source == edge.target) {
      out << "  " << edge.source << " -> " << edge.target
          << ": self-loop annotation (no release)\n";
      continue;
    }
    plain.push_back("  " + edge.source + " -> " + edge.target +
                    (edge.label.empty() ? std::string() : " (label " + edge.label + ")"));
    if (plain_targets_by_source.find(edge.source) == plain_targets_by_source.end()) {
      source_order.push_back(edge.source);
    }
    plain_targets_by_source[edge.source].push_back(edge.target);
    if (plain_sources_by_target.find(edge.target) == plain_sources_by_target.end()) {
      target_order.push_back(edge.target);
    }
    plain_sources_by_target[edge.target].push_back(edge.source);
  }
  for (const std::string& line : plain) {
    out << line << "\n";
  }
  for (const std::string& source : source_order) {
    const auto& targets = plain_targets_by_source.at(source);
    if (targets.size() >= 2) {
      out << "  choice: " << source << " -> " << join(targets, " | ")
          << ": token-consuming alternative, not an AND fork: only one target is released per "
             "completion\n";
    }
  }
  for (const std::string& target : target_order) {
    const auto& sources = plain_sources_by_target.at(target);
    if (sources.size() >= 2) {
      out << "  choice: " << join(sources, " | ") << " -> " << target
          << ": token-consuming alternative, not an AND join: the target is released by whichever "
             "source completes first\n";
    }
  }

  if (!tdg.lock_set.empty()) {
    out << "\nlocks\n";
    for (const std::string& lock : tdg.lock_set) {
      std::vector<std::string> users;
      for (const auto& [task, locks] : tdg.task_locks_map) {
        if (std::find(locks.begin(), locks.end(), lock) != locks.end()) {
          users.push_back(task);
        }
      }
      std::sort(users.begin(), users.end());
      out << "  " << lock << ": used by " << join(users, ", ")
          << " (critical sections are the odd-indexed execution segments)\n";
    }
  }

  std::vector<const ptpn::Diagnostic*> notes;
  for (const ptpn::Diagnostic& diagnostic : validation.entries()) {
    if (diagnostic.severity == "hint" || diagnostic.severity == "warning") {
      notes.push_back(&diagnostic);
    }
  }
  if (!notes.empty()) {
    out << "\nnotes (from validation; they do not block the analysis)\n";
    for (const ptpn::Diagnostic* note : notes) {
      out << "  " << note->code << " " << (note->subject.has_value() ? *note->subject : "") << ": "
          << note->message << "\n";
    }
  }

  out << "\nsummary: " << tdg.all_task.size() << " task(s), " << tdg.tdg_edges.size()
      << " edge(s), " << tdg.lock_set.size() << " lock(s)\n";
  return out.str();
}

int run_tdg_describe(const DescribeOptions& options, ptpn::Diagnostics* diagnostics) {
  ptpn::Diagnostics local;
  ptpn::Diagnostics& collector = diagnostics != nullptr ? *diagnostics : local;

  parse::Parser parser;
  const auto parse_result = parser.parse_file(options.input_file);
  if (!parse_result.success) {
    collector.append(parser.diagnostics());
    if (diagnostics == nullptr) {
      std::cerr << "ERROR: Failed to parse JSON file: " << parse_result.error_message << '\n';
      return 1;
    }
    return collector.exit_code();
  }

  const auto validation = parser.validate(/*allow_pending_time=*/true);
  collector.append(parser.diagnostics());
  if (!validation.success) {
    if (diagnostics == nullptr) {
      print_legacy_diagnostics(collector);
      return 1;
    }
    return collector.exit_code();
  }

  // A pending task (`wcet_kind: "pending"` with empty `time`) cannot be
  // lowered; report the pending list instead of guessing semantics.
  const nlohmann::json pending = parser.collect_pending_measurements();
  if (!pending.empty()) {
    std::ostringstream out;
    out << "model: " << options.input_file << "\n";
    out << "pending measurements: fill each task's `time` array before describing the "
           "semantics\n";
    for (const nlohmann::json& entry : pending) {
      out << "  " << entry.at("task").get<std::string>() << ": needs "
          << entry.at("expected_segments").get<int>() << " interval(s)\n";
    }
    const std::string text = out.str();
    if (diagnostics != nullptr) {
      collector.set_result(nlohmann::json{{"description", text}});
      if (diagnostics->exit_code() != 0) {
        return diagnostics->exit_code();
      }
    }
    std::cout << text;
    return 0;
  }

  tdg::TDG tdg(parser.get_num_cpus(), parser.get_cores_per_cpu());
  parse::load_tdg(parser, tdg, /*log_nodes=*/false);
  if (!options.policy_override.empty()) {
    const SchedulePolicy policy = parse_schedule_policy(options.policy_override);
    if (policy != SchedulePolicy::UNKNOWN) {
      tdg.policy = policy;
    }
  }

  const std::string text = build_model_description(tdg, collector, options);
  if (diagnostics != nullptr) {
    collector.set_result(nlohmann::json{{"description", text}});
    if (collector.exit_code() != 0) {
      return collector.exit_code();
    }
  }
  std::cout << text;
  return 0;
}

}  // namespace app
