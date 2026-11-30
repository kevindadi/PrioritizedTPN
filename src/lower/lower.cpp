#include "lower/lower.h"

#include <algorithm>
#include <map>
#include <set>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lower/policy_priorities.h"

namespace ptpn::lower {

namespace {

petri::TimeInterval immediate_interval() {
  return petri::TimeInterval(0, 0);
}

struct SupportedClassFeatures {
  bool independent_tasks = false;
  bool requires_deadline_or_period = false;
  bool requires_deterministic_segments = false;
  bool single_job_chain = false;
};

const SupportedClassFeatures* supported_class_features(tdg::SchedulePolicy policy) {
  static const std::map<tdg::SchedulePolicy, SupportedClassFeatures> table = [] {
    SupportedClassFeatures edf;
    edf.independent_tasks = true;
    edf.requires_deadline_or_period = true;

    SupportedClassFeatures fifo;
    fifo.independent_tasks = true;

    SupportedClassFeatures llf = edf;
    llf.requires_deterministic_segments = true;

    SupportedClassFeatures locks;
    locks.single_job_chain = true;

    return std::map<tdg::SchedulePolicy, SupportedClassFeatures>{
        {tdg::SchedulePolicy::Edf, edf},   {tdg::SchedulePolicy::Fifo, fifo},
        {tdg::SchedulePolicy::Llf, llf},   {tdg::SchedulePolicy::Pip, locks},
        {tdg::SchedulePolicy::Pcp, locks}, {tdg::SchedulePolicy::Srp, locks}};
  }();
  const auto it = table.find(policy);
  return it == table.end() ? nullptr : &it->second;
}

void validate_independent_tasks(const tdg::Graph& graph, const std::string& name,
                                const SupportedClassFeatures& features) {
  if (graph.platform.num_cpus < 1) {
    throw UnsupportedClassError(
        name + " requires num_cpus >= 1; configuration has num_cpus = " +
            std::to_string(graph.platform.num_cpus),
        "config:num_cpus");
  }
  if (graph.platform.cores_per_cpu != 1) {
    throw UnsupportedClassError(
        name + " requires cores_per_cpu == 1 (one running job per real core), got " +
            std::to_string(graph.platform.cores_per_cpu),
        "config:cores_per_cpu");
  }
  if (graph.platform.task_place_capacity != 1) {
    throw UnsupportedClassError(
        name + " requires task_place_capacity == 1 (one in-flight job per task), got " +
            std::to_string(graph.platform.task_place_capacity),
        "config:task_place_capacity");
  }

  std::map<std::string, int> period_of;
  for (const tdg::PeriodicBinding& binding : graph.periodic_bindings) {
    if (binding.period <= 0) {
      throw UnsupportedClassError(
          name + " requires a positive period for periodic task '" + binding.task + "', got " +
              std::to_string(binding.period),
          "task:" + binding.task);
    }
    period_of[binding.task] = binding.period;
  }

  std::set<std::string> started;
  for (const tdg::StartBinding& start : graph.start_bindings) {
    if (start.tokens < 0 || start.tokens > 1) {
      throw UnsupportedClassError(
          name + " requires at most one initial job per task; start binding for '" + start.task +
              "' requests " + std::to_string(start.tokens) + " tokens",
          "task:" + start.task);
    }
    if (start.tokens == 1) {
      started.insert(start.task);
    }
  }

  for (const tdg::Node& node : graph.nodes()) {
    if (tdg::is_fork_or_join(node)) {
      throw UnsupportedClassError(
          name + " supported class does not include fork/join nodes: " + tdg::node_id(node),
          "node:" + tdg::node_id(node));
    }
    const auto* task = tdg::as_task(node);
    if (task == nullptr) {
      continue;
    }
    if (task->core < 0 || task->core >= graph.platform.num_cpus) {
      throw UnsupportedClassError(
          name + " task '" + task->id + "' is bound to core " + std::to_string(task->core) +
              " outside [0, " + std::to_string(graph.platform.num_cpus) + ")",
          "task:" + task->id);
    }
    if (!task->locks.empty()) {
      throw UnsupportedClassError(
          name + " supported class does not include locks; task '" + task->id + "' declares locks",
          "task:" + task->id);
    }
    const auto period_it = period_of.find(task->id);
    const int period = period_it == period_of.end() ? 0 : period_it->second;
    if (features.requires_deadline_or_period && task->deadline <= 0 && period <= 0) {
      throw UnsupportedClassError(
          name + " requires a positive absolute deadline or period for task '" + task->id + "'",
          "task:" + task->id);
    }
    if (period <= 0 && !started.contains(task->id)) {
      throw UnsupportedClassError(
          name + " task '" + task->id +
              "' is neither periodic (released by _fire) nor started at time 0",
          "task:" + task->id);
    }
    if (!features.requires_deterministic_segments) {
      continue;
    }
    if (task->time.empty()) {
      throw UnsupportedClassError(name + " task '" + task->id + "' has no execution segments",
                                  "task:" + task->id);
    }
    for (const tdg::TimeSegment& seg : task->time) {
      if (seg.min != seg.max) {
        throw UnsupportedClassError(
            name + " supports only deterministic execution segments (earliest == latest); task '" +
                task->id + "' has an interval [" + std::to_string(seg.min) + ", " +
                std::to_string(seg.max) + "]",
            "task:" + task->id);
      }
      if (seg.min < 0) {
        throw UnsupportedClassError(
            name + " requires non-negative execution times; task '" + task->id + "' has segment [" +
                std::to_string(seg.min) + ", " + std::to_string(seg.max) + "]",
            "task:" + task->id);
      }
    }
  }

  for (const tdg::EdgeSpec& edge : graph.edges) {
    if (edge.is_self_loop() || edge.is_dashed()) {
      continue;
    }
    const tdg::Node* src = graph.find_node(edge.source);
    const tdg::Node* dst = graph.find_node(edge.target);
    if (src != nullptr && dst != nullptr && tdg::as_task(*src) != nullptr &&
        tdg::as_task(*dst) != nullptr) {
      throw UnsupportedClassError(
          name + " supported class does not include dependency-driven releases: edge " +
              edge.source + " -> " + edge.target +
              " connects two tasks (independent periodic/one-shot tasks only)",
          "edge:" + edge.source + "->" + edge.target);
    }
  }
}

void validate_supported_class(const tdg::Graph& graph, tdg::SchedulePolicy policy,
                              const SupportedClassFeatures& features) {
  const std::string name = tdg::to_string(policy);
  if (features.independent_tasks) {
    validate_independent_tasks(graph, name, features);
  }
  if (features.single_job_chain) {
    if (graph.platform.task_place_capacity != 1) {
      throw UnsupportedClassError(
          name + " requires task_place_capacity == 1 (one in-flight job per task), got " +
              std::to_string(graph.platform.task_place_capacity),
          "config:task_place_capacity");
    }
    for (const tdg::StartBinding& start : graph.start_bindings) {
      if (start.tokens < 0 || start.tokens > 1) {
        throw UnsupportedClassError(
            name + " requires at most one initial job per task; start binding for '" + start.task +
                "' requests " + std::to_string(start.tokens) + " tokens",
            "task:" + start.task);
      }
    }
  }
}

std::string trim(std::string_view text) {
  const auto begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string_view::npos) {
    return {};
  }
  const auto end = text.find_last_not_of(" \t\r\n");
  return std::string(text.substr(begin, end - begin + 1));
}

bool parse_time_bound(std::string_view token, int& out) {
  const std::string value = trim(token);
  if (value.empty()) {
    return false;
  }
  if (value == "inf" || value == "+inf" || value == "∞" || value == "*") {
    out = kInfTime;
    return true;
  }
  try {
    std::size_t consumed = 0;
    const long parsed = std::stol(value, &consumed);
    if (consumed != value.size() || parsed < 0) {
      return false;
    }
    out = static_cast<int>(parsed);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

petri::TimeInterval parse_edge_interval(std::string_view label, std::string_view source_name,
                                        std::string_view target_name) {
  std::string body = trim(label);
  if (!body.empty() && (body.front() == '[' || body.front() == '(') &&
      (body.back() == ']' || body.back() == ')')) {
    body = trim(std::string_view(body).substr(1, body.size() - 2));
  }
  if (body.empty()) {
    return immediate_interval();
  }

  const auto comma = body.find(',');
  int earliest = 0;
  int latest = 0;
  bool ok = false;
  if (comma == std::string::npos) {
    ok = parse_time_bound(body, earliest);
    latest = earliest;
  } else {
    ok = parse_time_bound(std::string_view(body).substr(0, comma), earliest) &&
         parse_time_bound(std::string_view(body).substr(comma + 1), latest);
  }

  if (!ok || earliest == kInfTime || (latest != kInfTime && latest < earliest)) {
    spdlog::warn("[LOWER] Invalid time label '{}' on edge {} -> {}; using [0, 0]", label,
                 source_name, target_name);
    return immediate_interval();
  }
  return petri::TimeInterval(earliest, latest);
}

// Private lowering structure for one task chain, used strictly inside this TU
// to wire resources and restart-preemption arcs and populate TaskTrace.
struct TaskChainInternal {
  const tdg::TaskSpec* spec = nullptr;
  std::vector<NetNodeRef> chain;
  std::vector<TransitionId> exec_transitions;
  std::vector<std::size_t> exec_chain_indices;
  TaskTrace trace;
};

TaskChainInternal lower_task_chain(petri::Net& net, const tdg::TaskSpec& task, bool resume_mode,
                                   int task_place_capacity, int period) {
  if (task.time.empty()) {
    throw std::runtime_error("Task has no execution segments: " + task.id);
  }

  TaskChainInternal record;
  record.spec = &task;

  TaskTrace& tr = record.trace;
  tr.name = task.id;
  tr.core = task.core;
  tr.priority = task.priority;
  tr.period = period;
  tr.deadline = task.deadline > 0 ? task.deadline : period;
  tr.locks = task.locks;

  const int capacity = task_place_capacity;
  const bool saturate = true;

  const PlaceId entry = net.add_place(task.id + "entry", capacity, saturate);
  const TransitionId get_core =
      net.add_transition(task.id + "get_core", immediate_interval(), task.priority, task.core,
                         /*suspendable=*/false);
  const PlaceId ready = net.add_place(task.id + "ready", capacity, saturate);

  net.set_pre_arc(entry, get_core, 1);
  net.set_post_arc(get_core, ready, 1);

  tr.entry_place = entry;
  tr.all_places.push_back(entry);
  tr.all_places.push_back(ready);
  tr.in_flight_places.push_back(entry);
  tr.in_flight_places.push_back(ready);
  tr.admitted_places.push_back(ready);
  tr.all_transitions.push_back(get_core);

  record.chain.push_back(NetNodeRef::of(entry));
  record.chain.push_back(NetNodeRef::of(get_core));
  record.chain.push_back(NetNodeRef::of(ready));

  PlaceId current_place = ready;

  for (std::size_t seg_idx = 0; seg_idx < task.time.size(); ++seg_idx) {
    const tdg::TimeSegment& seg = task.time[seg_idx];
    tr.bcet += seg.min;
    tr.wcet += seg.max;

    const std::string exec_name =
        task.time.size() == 1 ? task.id + "exec" : task.id + "_exec_" + std::to_string(seg_idx + 1);
    record.exec_chain_indices.push_back(record.chain.size());
    const TransitionId exec =
        net.add_transition(exec_name, petri::TimeInterval(seg.min, seg.max), task.priority,
                           task.core, resume_mode);
    record.exec_transitions.push_back(exec);
    tr.exec_transitions.push_back(exec);
    tr.all_transitions.push_back(exec);

    const bool is_last = (seg_idx + 1 == task.time.size());
    const std::string next_name =
        is_last ? task.id + "exit" : task.id + "_seg_" + std::to_string(seg_idx + 1) + "_done";
    const PlaceId next_place = net.add_place(next_name, capacity, saturate);

    net.set_pre_arc(current_place, exec, 1);
    net.set_post_arc(exec, next_place, 1);

    tr.all_places.push_back(next_place);
    tr.admitted_places.push_back(next_place);
    if (!is_last) {
      tr.in_flight_places.push_back(next_place);
    } else {
      tr.exit_place = next_place;
      tr.completion_transitions.push_back(exec);
    }

    record.chain.push_back(NetNodeRef::of(exec));
    record.chain.push_back(NetNodeRef::of(next_place));
    current_place = next_place;

    if (seg_idx < task.locks.size()) {
      const std::string lock_name = task.id + "_lock_" + std::to_string(seg_idx + 1);
      const TransitionId lock_trans =
          net.add_transition(lock_name, immediate_interval(), task.priority, task.core,
                             /*suspendable=*/false);
      const PlaceId hold_place =
          net.add_place(task.id + "_hold_" + std::to_string(seg_idx + 1), capacity, saturate);

      net.set_pre_arc(current_place, lock_trans, 1);
      net.set_post_arc(lock_trans, hold_place, 1);

      tr.all_transitions.push_back(lock_trans);
      tr.all_places.push_back(hold_place);
      tr.in_flight_places.push_back(hold_place);
      tr.admitted_places.push_back(hold_place);

      record.chain.push_back(NetNodeRef::of(lock_trans));
      record.chain.push_back(NetNodeRef::of(hold_place));
      current_place = hold_place;
    }
  }

  // Build semantic lock spans and mark spin-lock critical sections non-suspendable.
  const std::size_t chain_len = record.chain.size();
  for (std::size_t lock_idx = 0; lock_idx < task.locks.size(); ++lock_idx) {
    const std::size_t acquire_pos = 5 + 4 * lock_idx;
    const std::size_t release_pos = chain_len - 4 - 2 * lock_idx;
    if (acquire_pos >= chain_len || release_pos >= chain_len || release_pos <= acquire_pos + 1) {
      throw std::runtime_error("Task chain layout does not match lock structure for: " + task.id);
    }

    const PlaceId req_place = record.chain[acquire_pos - 1].as_place();
    const TransitionId acq_trans = record.chain[acquire_pos].as_transition();
    const TransitionId rel_trans = record.chain[release_pos].as_transition();

    LockSpanTrace span;
    span.lock_name = task.locks[lock_idx];
    span.request_places.push_back(req_place);
    span.acquire_transitions.push_back(acq_trans);
    span.release_transitions.push_back(rel_trans);

    for (std::size_t pos = acquire_pos + 1; pos < release_pos; ++pos) {
      if (record.chain[pos].is_place()) {
        span.hold_places.push_back(record.chain[pos].as_place());
      }
    }
    tr.lock_spans.push_back(std::move(span));

    if (tdg::lock_kind_from_name(task.locks[lock_idx]) == tdg::LockKind::Spin) {
      for (std::size_t seg_idx = 0; seg_idx < record.exec_chain_indices.size(); ++seg_idx) {
        const std::size_t exec_pos = record.exec_chain_indices[seg_idx];
        if (exec_pos > acquire_pos && exec_pos <= release_pos) {
          net.set_suspendable(record.exec_transitions[seg_idx], false);
        }
      }
    }
  }

  return record;
}

void apply_restart_preemption(petri::Net& net, const tdg::Graph& graph,
                              std::unordered_map<std::string, TaskChainInternal>& chains,
                              std::size_t& node_index) {
  std::map<int, std::vector<const tdg::TaskSpec*>> by_core;
  for (const tdg::TaskSpec* task : graph.tasks()) {
    by_core[task->core].push_back(task);
  }

  for (auto& [core_id, tasks] : by_core) {
    std::sort(tasks.begin(), tasks.end(),
              [](const tdg::TaskSpec* a, const tdg::TaskSpec* b) {
                return a->priority > b->priority;
              });
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      const tdg::TaskSpec* high = tasks[i];
      const auto h_it = chains.find(high->id);
      if (h_it == chains.end() || h_it->second.chain.size() < 5) {
        continue;
      }
      const auto& h_chain = h_it->second.chain;
      const PlaceId h_entry = h_chain[0].as_place();
      const PlaceId h_ready = h_chain[2].as_place();

      for (std::size_t j = i + 1; j < tasks.size(); ++j) {
        const tdg::TaskSpec* low = tasks[j];
        if (low->priority >= high->priority) {
          continue;
        }
        const auto l_it = chains.find(low->id);
        if (l_it == chains.end() || l_it->second.chain.size() < 5) {
          continue;
        }
        const auto& l_chain = l_it->second.chain;
        net.set_suspendable(l_chain[3].as_transition(), true);

        const PlaceId l_entry = l_chain[0].as_place();
        const PlaceId l_ready = l_chain[2].as_place();
        const int preempt_prio = high->priority;

        const std::string preempt_name =
            high->id + "_restart_preempt_" + low->id + "_" + std::to_string(node_index++);
        const TransitionId preempt_trans =
            net.add_transition(preempt_name, immediate_interval(), preempt_prio, high->core, false);
        net.set_pre_arc(h_entry, preempt_trans, 1);
        net.set_pre_arc(l_ready, preempt_trans, 1);
        net.set_post_arc(preempt_trans, h_ready, 1);
        net.set_post_arc(preempt_trans, l_entry, 1);

        if (!low->locks.empty() && l_chain.size() >= 9) {
          for (std::size_t lock_idx = 0; lock_idx < low->locks.size(); ++lock_idx) {
            if (tdg::lock_kind_from_name(low->locks[lock_idx]) == tdg::LockKind::Spin) {
              break;
            }
            const std::size_t exec_idx = l_chain.size() - 2 - 2 * (lock_idx + 1);
            net.set_suspendable(l_chain[exec_idx].as_transition(), true);
            const PlaceId lock_preempt_place = l_chain[exec_idx - 1].as_place();
            const std::string lock_preempt_name = high->id + "_restart_lock_preempt_" + low->id +
                                                  "_" + std::to_string(node_index++);
            const TransitionId lock_preempt_trans = net.add_transition(
                lock_preempt_name, immediate_interval(), preempt_prio, high->core, false);
            net.set_pre_arc(h_entry, lock_preempt_trans, 1);
            net.set_pre_arc(lock_preempt_place, lock_preempt_trans, 1);
            net.set_post_arc(lock_preempt_trans, h_ready, 1);
            net.set_post_arc(lock_preempt_trans, l_entry, 1);
          }
        }
      }
    }
  }
}

std::optional<std::string> unsupported_subject(const std::string& message,
                                               tdg::SchedulePolicy policy) {
  const auto quoted_after = [&](std::string_view marker) -> std::optional<std::string> {
    const auto pos = message.find(marker);
    if (pos == std::string::npos) {
      return std::nullopt;
    }
    const auto start = pos + marker.size();
    const auto end = message.find('\'', start);
    if (end == std::string::npos) {
      return std::nullopt;
    }
    return message.substr(start, end - start);
  };

  if (auto task = quoted_after("task '"); task.has_value()) {
    return "task:" + *task;
  }
  if (auto task = quoted_after("start binding for '"); task.has_value()) {
    return "task:" + *task;
  }
  const std::string_view fork_marker = "fork/join nodes: ";
  if (const auto pos = message.find(fork_marker); pos != std::string::npos) {
    return "node:" + message.substr(pos + fork_marker.size());
  }
  const std::string_view edge_marker = "releases: edge ";
  if (const auto pos = message.find(edge_marker); pos != std::string::npos) {
    std::string edge = message.substr(pos + edge_marker.size());
    if (const auto stop = edge.find(" connects"); stop != std::string::npos) {
      edge = edge.substr(0, stop);
    }
    std::erase(edge, ' ');
    return "edge:" + edge;
  }
  return "policy:" + tdg::to_string(policy);
}

}  // namespace

LoweredSystem lower_tdg(const tdg::Graph& graph, const LowerOptions& options) {
  tdg::Graph configured = graph;
  if (options.policy_override.has_value()) {
    configured.policy = *options.policy_override;
  }
  configured = resolve_policy_priorities(configured);

  if (const SupportedClassFeatures* supported = supported_class_features(configured.policy);
      supported != nullptr) {
    validate_supported_class(configured, configured.policy, *supported);
  }

  LoweredSystem out;
  out.net.set_tie_mode(options.tie_mode);
  out.trace.policy = configured.policy;

  const bool resume_mode = tdg::is_resume_policy(configured.policy);
  std::size_t node_index = 0;
  std::unordered_map<std::string, TaskChainInternal> task_chains;

  // Stage 1: Lower vertices in deterministic declaration order.
  for (const tdg::Node& node : configured.nodes()) {
    if (const auto* task = tdg::as_task(node)) {
      TaskChainInternal record =
          lower_task_chain(out.net, *task, resume_mode, configured.platform.task_place_capacity,
                           configured.period_of(task->id));
      out.trace.node_spans.emplace(
          task->id, std::make_pair(record.chain.front(), record.chain.back()));
      task_chains.emplace(task->id, std::move(record));
    } else {
      const auto& sync = std::get<tdg::SyncNodeSpec>(node);
      if (sync.kind == tdg::SyncNodeSpec::Kind::Fork) {
        const TransitionId t = out.net.add_transition(
            "Fork" + std::to_string(node_index++),
            petri::TimeInterval(sync.time.min, sync.time.max), sync.priority, sync.core, false);
        const NetNodeRef ref = NetNodeRef::of(t);
        out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
      } else if (sync.kind == tdg::SyncNodeSpec::Kind::Join) {
        const TransitionId t = out.net.add_transition(
            "Join" + std::to_string(node_index++),
            petri::TimeInterval(sync.time.min, sync.time.max), sync.priority, sync.core, false);
        const NetNodeRef ref = NetNodeRef::of(t);
        out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
      } else {
        const PlaceId p = out.net.add_place("Empty" + std::to_string(node_index++), 1);
        const NetNodeRef ref = NetNodeRef::of(p);
        out.trace.node_spans.emplace(sync.id, std::make_pair(ref, ref));
      }
    }
  }

  // Stage 2: Lower directed non-dashed non-self edges.
  for (const tdg::EdgeSpec& edge : configured.edges) {
    if (edge.is_self_loop() || edge.is_dashed()) {
      continue;
    }
    const auto src_span_it = out.trace.node_spans.find(edge.source);
    const auto dst_span_it = out.trace.node_spans.find(edge.target);
    const tdg::Node* src_node = configured.find_node(edge.source);
    const tdg::Node* dst_node = configured.find_node(edge.target);
    if (src_span_it == out.trace.node_spans.end() || dst_span_it == out.trace.node_spans.end() ||
        src_node == nullptr || dst_node == nullptr) {
      throw std::runtime_error("Node mapping not found for edge: " + edge.source + " -> " +
                               edge.target);
    }

    const bool src_ctrl = tdg::is_fork_or_join(*src_node);
    const bool dst_ctrl = tdg::is_fork_or_join(*dst_node);
    if (src_ctrl && dst_ctrl) {
      throw std::runtime_error("Invalid TDG edge between transition nodes: " + edge.source +
                               " -> " + edge.target);
    }

    const NetNodeRef src_exit = src_span_it->second.second;
    const NetNodeRef dst_entry = dst_span_it->second.first;
    if (src_ctrl) {
      if (!src_exit.is_transition() || !dst_entry.is_place()) {
        throw std::runtime_error("Incompatible node kinds for edge: " + edge.source + " -> " +
                                 edge.target);
      }
      out.net.set_post_arc(src_exit.as_transition(), dst_entry.as_place(), 1);
    } else if (dst_ctrl) {
      if (!src_exit.is_place() || !dst_entry.is_transition()) {
        throw std::runtime_error("Incompatible node kinds for edge: " + edge.source + " -> " +
                                 edge.target);
      }
      out.net.set_pre_arc(src_exit.as_place(), dst_entry.as_transition(), 1);
    } else {
      if (!src_exit.is_place() || !dst_entry.is_place()) {
        throw std::runtime_error("Incompatible node kinds for edge: " + edge.source + " -> " +
                                 edge.target);
      }
      const petri::TimeInterval interval = parse_edge_interval(edge.label, edge.source, edge.target);
      const TransitionId bridge = out.net.add_transition(
          edge.source + "_to_" + edge.target, interval, 0, kControlCore, false);
      out.net.set_pre_arc(src_exit.as_place(), bridge, 1);
      out.net.set_post_arc(bridge, dst_entry.as_place(), 1);
    }
  }

  // Stage 3: Bindings (start markings, periodic releases, sink consumers).
  for (const tdg::StartBinding& start : configured.start_bindings) {
    const auto span_it = out.trace.node_spans.find(start.task);
    if (span_it == out.trace.node_spans.end()) {
      spdlog::warn("[LOWER] Start task not found in node map: {}", start.task);
      continue;
    }
    if (start.tokens > 0 && span_it->second.first.is_place()) {
      out.net.set_initial_marking(span_it->second.first.as_place(), start.tokens);
    }
  }

  for (const tdg::PeriodicBinding& periodic : configured.periodic_bindings) {
    const auto chain_it = task_chains.find(periodic.task);
    if (chain_it == task_chains.end()) {
      spdlog::warn("[LOWER] Periodic task not found: {}", periodic.task);
      continue;
    }
    const PlaceId period_place =
        out.net.add_place(periodic.task + "_period", 1, /*saturate=*/true);
    const TransitionId fire = out.net.add_transition(
        periodic.task + "_fire", petri::TimeInterval(periodic.period, periodic.period), 0,
        kControlCore, false);
    out.net.set_initial_marking(period_place, 1);
    out.net.set_pre_arc(period_place, fire, 1);
    out.net.set_post_arc(fire, period_place, 1);
    out.net.set_post_arc(fire, chain_it->second.trace.entry_place, 1);
    chain_it->second.trace.period_place = period_place;
    chain_it->second.trace.periodic_transition = fire;
  }

  std::set<std::string> consume_tasks;
  for (const tdg::Node& node : configured.nodes()) {
    if (const auto* task = tdg::as_task(node)) {
      if (!configured.has_outgoing_edge(task->id)) {
        consume_tasks.insert(task->id);
      }
    }
  }
  consume_tasks.insert(configured.end_tasks.begin(), configured.end_tasks.end());
  for (const std::string& task_name : consume_tasks) {
    const auto span_it = out.trace.node_spans.find(task_name);
    if (span_it == out.trace.node_spans.end() || !span_it->second.second.is_place()) {
      continue;
    }
    const TransitionId consume =
        out.net.add_transition(task_name + "_consume", immediate_interval(), 0, kControlCore, false);
    out.net.set_pre_arc(span_it->second.second.as_place(), consume, 1);
  }

  // Stage 4: Preemption strategy (only FixedRestart adds structural preempt arcs).
  if (configured.policy == tdg::SchedulePolicy::FixedRestart) {
    apply_restart_preemption(out.net, configured, task_chains, node_index);
  }

  // Stage 5: Resources (CPU places for non-resume policies, lock places for all).
  if (!resume_mode) {
    for (int core = 0; core < configured.platform.num_cpus; ++core) {
      const PlaceId cpu_place =
          out.net.add_place("core" + std::to_string(core), configured.platform.cores_per_cpu);
      out.net.set_initial_marking(cpu_place, configured.platform.cores_per_cpu);
      out.trace.cpu_places.push_back(cpu_place);
    }
    for (const tdg::TaskSpec* task : graph.tasks()) {
      const auto chain_it = task_chains.find(task->id);
      if (chain_it == task_chains.end() || chain_it->second.chain.size() < 5) {
        continue;
      }
      const auto& chain = chain_it->second.chain;
      const PlaceId cpu_place = out.trace.cpu_places[static_cast<std::size_t>(task->core)];
      out.net.set_pre_arc(cpu_place, chain[1].as_transition(), 1);
      out.net.set_post_arc(chain[chain.size() - 2].as_transition(), cpu_place, 1);
    }
  } else {
    for (int cpu = 0; cpu < configured.platform.num_cpus; ++cpu) {
      out.net.set_core_parallelism(cpu, 1);
    }
  }

  const std::set<std::string> all_locks = configured.collect_all_locks();
  for (const std::string& lock_name : all_locks) {
    const PlaceId lock_place = out.net.add_place(lock_name, 1);
    out.net.set_initial_marking(lock_place, 1);
    out.trace.lock_places.emplace(lock_name, lock_place);
  }

  for (auto& [task_name, record] : task_chains) {
    for (LockSpanTrace& span : record.trace.lock_spans) {
      const auto lock_it = out.trace.lock_places.find(span.lock_name);
      if (lock_it == out.trace.lock_places.end()) {
        throw std::runtime_error("Lock place not found: " + span.lock_name);
      }
      span.lock_place = lock_it->second;
      for (TransitionId acq : span.acquire_transitions) {
        out.net.set_pre_arc(lock_it->second, acq, 1);
      }
      for (TransitionId rel : span.release_transitions) {
        out.net.set_post_arc(rel, lock_it->second, 1);
      }
    }
  }

  // Finalize LoweringTrace in deterministic task-name order.
  out.trace.tasks.reserve(task_chains.size());
  for (auto& [name, record] : task_chains) {
    out.trace.tasks.push_back(std::move(record.trace));
  }
  std::sort(out.trace.tasks.begin(), out.trace.tasks.end(),
            [](const TaskTrace& a, const TaskTrace& b) { return a.name < b.name; });
  out.trace.rebuild_index();

  if (options.verify_structure && !out.net.verify_structure()) {
    spdlog::warn("[LOWER] Structure verification failed, continuing anyway");
  }

  return out;
}

Result<LoweredSystem> try_lower_tdg(const tdg::Graph& graph, const LowerOptions& options,
                                    Diagnostics* diagnostics) {
  const tdg::SchedulePolicy effective_policy = options.policy_override.value_or(graph.policy);
  try {
    return Result<LoweredSystem>::success(lower_tdg(graph, options));
  } catch (const UnsupportedClassError& error) {
    spdlog::error("[LOWER] TDG lowering rejected by supported class: {}", error.what());
    if (diagnostics != nullptr) {
      const std::optional<std::string> subject =
          error.subject().has_value() ? error.subject()
                                      : unsupported_subject(error.what(), effective_policy);
      diagnostics->add("E-UNS-001", error.what(), subject, std::nullopt,
                       "simplify the model or choose a supported scheduling policy");
    }
    return Result<LoweredSystem>::failure(error.what());
  } catch (const std::exception& error) {
    spdlog::error("[LOWER] TDG lowering failed: {}", error.what());
    if (diagnostics != nullptr) {
      diagnostics->add("E-INT-003", error.what(), "policy:" + tdg::to_string(effective_policy),
                       std::nullopt, "this is an internal lowering failure; report it");
    }
    return Result<LoweredSystem>::failure(error.what());
  }
}

}  // namespace ptpn::lower
