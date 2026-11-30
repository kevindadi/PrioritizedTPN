#include "verify/metrics.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "verify/path_witness_lp.h"

namespace ptpn::verify {

namespace {

struct DPResult {
  bool reachable = false;
  bool infinite = false;
  long long value = 0;
};

DPResult combine_max(const DPResult& a, const DPResult& b) {
  if (!a.reachable) {
    return b;
  }
  if (!b.reachable) {
    return a;
  }
  DPResult r;
  r.reachable = true;
  if (a.infinite || b.infinite) {
    r.infinite = true;
  } else {
    r.value = std::max(a.value, b.value);
  }
  return r;
}

DPResult combine_min(const DPResult& a, const DPResult& b) {
  if (!a.reachable) {
    return b;
  }
  if (!b.reachable) {
    return a;
  }
  DPResult r;
  r.reachable = true;
  if (a.infinite && b.infinite) {
    r.infinite = true;
  } else if (a.infinite) {
    r = b;
  } else if (b.infinite) {
    r = a;
  } else {
    r.value = std::min(a.value, b.value);
  }
  return r;
}

TimeValue to_time(const DPResult& r) {
  TimeValue t;
  t.infinite = r.infinite;
  t.value = r.value;
  return t;
}

}  // namespace

MetricsAnalyzer::CompletionObservation MetricsAnalyzer::observe_completions(
    const TaskTopology& task, int cap) const {
  CompletionObservation result;
  if (!task.has_end) {
    return result;
  }
  for (std::size_t v = 0; v < num_vertices_; ++v) {
    const std::vector<int>& source_marking = discrete_of_[v]->marking;
    if (task.end_place >= source_marking.size()) {
      continue;
    }
    for (const Edge& e : out_edges_[v]) {
      const std::vector<int>& target_marking = discrete_of_[e.target]->marking;
      if (task.end_place >= target_marking.size()) {
        continue;
      }
      if (target_marking[task.end_place] <= source_marking[task.end_place]) {
        continue;
      }
      result.has_completion = true;
      if (is_inf(e.observed_response)) {
        if (!is_inf(cap)) {
          result.capped = true;
          if (result.value < cap) {
            result.value = cap;
            result.witness_target = e.target;
            result.witness_transition = static_cast<std::size_t>(e.transition_id);
          }
        }
        result.infinite = true;
        continue;
      }
      if (!is_inf(cap) && e.observed_response >= cap) {
        result.capped = true;
      }
      if (e.observed_response > result.value) {
        result.value = e.observed_response;
        result.witness_target = e.target;
        result.witness_transition = static_cast<std::size_t>(e.transition_id);
      }
    }
  }
  return result;
}

std::vector<std::string> MetricsAnalyzer::build_witness_path(
    const std::vector<std::size_t>& release_states, std::size_t target_vertex) const {
  std::vector<std::string> path;
  if (target_vertex >= num_vertices_) {
    return path;
  }
  constexpr std::size_t kNoParent = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> parent(num_vertices_, kNoParent);
  std::vector<std::size_t> parent_transition(num_vertices_, 0);
  std::vector<std::size_t> queue;
  queue.reserve(num_vertices_);
  for (std::size_t start : release_states) {
    if (start < num_vertices_ && parent[start] == kNoParent) {
      parent[start] = start;
      queue.push_back(start);
    }
  }
  bool found = false;
  for (std::size_t head = 0; head < queue.size(); ++head) {
    const std::size_t v = queue[head];
    if (v == target_vertex) {
      found = true;
      break;
    }
    for (const Edge& e : out_edges_[v]) {
      if (parent[e.target] != kNoParent) {
        continue;
      }
      parent[e.target] = v;
      parent_transition[e.target] = static_cast<std::size_t>(e.transition_id);
      queue.push_back(e.target);
    }
  }
  if (!found) {
    return path;
  }
  std::vector<std::string> reversed;
  for (std::size_t v = target_vertex; parent[v] != v; v = parent[v]) {
    const std::size_t t = parent_transition[v];
    reversed.push_back(t < net_.num_transitions()
                           ? net_.transition(TransitionId{t}).name
                           : std::string("T") + std::to_string(t));
  }
  std::reverse(reversed.begin(), reversed.end());
  return reversed;
}

void MetricsAnalyzer::compute_task_timing(MetricsReport& report) {
  auto run_dp = [&](const TaskTopology& task,
                    const std::function<int(std::size_t, const Edge&)>& weight, bool maximize,
                    const std::vector<std::size_t>& starts) {
    std::vector<DPResult> memo(num_vertices_);
    std::vector<char> color(num_vertices_, 0);

    std::function<DPResult(std::size_t)> dfs = [&](std::size_t v) -> DPResult {
      if (color[v] == 2) {
        return memo[v];
      }
      if (color[v] == 1) {
        DPResult r;
        if (maximize) {
          r.reachable = true;
          r.infinite = true;
        }
        return r;
      }
      color[v] = 1;
      DPResult best;
      for (const Edge& e : out_edges_[v]) {
        const int w = weight(v, e);
        const bool completes =
            task.has_end && task.end_place < discrete_of_[e.target]->marking.size() &&
            task.end_place < discrete_of_[v]->marking.size() &&
            discrete_of_[e.target]->marking[task.end_place] >
                discrete_of_[v]->marking[task.end_place];
        if (completes) {
          DPResult cand;
          cand.reachable = true;
          if (is_inf(w)) {
            cand.infinite = true;
          } else {
            cand.value = w;
          }
          best = maximize ? combine_max(best, cand) : combine_min(best, cand);
        } else if (task_in_flight(task, e.target)) {
          const DPResult sub = dfs(e.target);
          if (!sub.reachable) {
            continue;
          }
          DPResult cand;
          cand.reachable = true;
          if (is_inf(w) || sub.infinite) {
            cand.infinite = true;
          } else {
            cand.value = static_cast<long long>(w) + sub.value;
          }
          best = maximize ? combine_max(best, cand) : combine_min(best, cand);
        }
      }
      color[v] = 2;
      memo[v] = best;
      return best;
    };

    DPResult overall;
    for (std::size_t s : starts) {
      const DPResult r = dfs(s);
      if (!r.reachable) {
        continue;
      }
      overall = maximize ? combine_max(overall, r) : combine_min(overall, r);
    }
    return overall;
  };

  for (const TaskTopology& task : tasks_) {
    TaskMetrics tm;
    tm.name = task.name;
    tm.core = task.core;
    tm.priority = task.priority;
    tm.wcet = task.wcet;
    tm.bcet = task.bcet;
    tm.period = task.period;
    tm.deadline = task.deadline;
    tm.has_deadline = task.deadline > 0;

    bool observation_usable = observation_;
    if (observation_usable) {
      for (std::size_t v = 0; v < num_vertices_ && observation_usable; ++v) {
        int in_flight = 0;
        for (std::size_t p : task.in_flight_places) {
          if (p < discrete_of_[v]->marking.size()) {
            in_flight += discrete_of_[v]->marking[p];
          }
        }
        observation_usable = in_flight <= 1;
      }
    }

    std::vector<std::size_t> release_states;
    if (task.has_entry) {
      std::set<std::size_t> uniq;
      bool released_at_zero = false;
      for (engine::SCVertex initial : initial_vertices_) {
        const std::size_t v = graph_.compact_vertex(initial).id;
        if (v >= discrete_of_.size() || discrete_of_[v] == nullptr) {
          continue;
        }
        if (task.entry_place < discrete_of_[v]->marking.size() &&
            discrete_of_[v]->marking[task.entry_place] > 0) {
          uniq.insert(v);
          released_at_zero = true;
        }
      }
      if (released_at_zero) {
        tm.activations++;
      }
      for (std::size_t v = 0; v < num_vertices_; ++v) {
        for (const Edge& e : out_edges_[v]) {
          if (task.entry_place < discrete_of_[e.target]->marking.size() &&
              task.entry_place < discrete_of_[v]->marking.size() &&
              discrete_of_[e.target]->marking[task.entry_place] >
                  discrete_of_[v]->marking[task.entry_place]) {
            uniq.insert(e.target);
            tm.activations++;
          }
        }
      }
      release_states.assign(uniq.begin(), uniq.end());
    }
    tm.observed = !release_states.empty();

    for (std::size_t v = 0; v < num_vertices_; ++v) {
      int sum = 0;
      for (std::size_t p : task.all_places) {
        if (p < discrete_of_[v]->marking.size()) {
          sum += discrete_of_[v]->marking[p];
        }
      }
      tm.max_in_flight = std::max(tm.max_in_flight, sum);
    }

    if (tm.observed) {
      const auto w_dwell_max = [&](std::size_t, const Edge& e) { return e.dwell_max; };
      const auto w_dwell_min = [&](std::size_t, const Edge& e) { return e.dwell_min; };
      const auto w_interf = [&](std::size_t v, const Edge& e) {
        return task_suspended(task, v) ? e.dwell_max : 0;
      };
      const auto w_block = [&](std::size_t v, const Edge& e) {
        return task_blocked_by_lower(task, v) ? e.dwell_max : 0;
      };
      const auto w_preempt = [&](std::size_t v, const Edge& e) {
        return (task_active(task, v) && task_suspended(task, e.target)) ? 1 : 0;
      };

      bool observation_used = false;
      bool capped = false;
      bool infinite_proven = false;
      if (observation_usable) {
        int cap = kInfTime;
        if (saturate_observation_) {
          cap = engine::task_observation_cap(tm.deadline, tm.period);
          if (is_inf(cap)) {
            cap = engine::fallback_observation_cap(net_, probes_);
          }
        }
        const CompletionObservation obs = observe_completions(task, cap);
        observation_used = true;
        if (!obs.has_completion) {
          tm.wcrt.infinite = true;
          infinite_proven = graph_complete();
        } else if (obs.infinite) {
          tm.wcrt.infinite = true;
          infinite_proven = true;
          if (obs.capped) {
            capped = true;
            tm.wcrt_capped = true;
            tm.wcrt.value = obs.value;
          }
          if (tm.has_deadline && obs.capped) {
            tm.worst_case_path = build_witness_path(release_states, obs.witness_target);
          }
        } else {
          tm.wcrt.value = obs.value;
          if (obs.capped) {
            capped = true;
            tm.wcrt_capped = true;
            tm.wcrt.infinite = true;
            infinite_proven = wcrt_lb_valid_;
          }
          if (tm.has_deadline && (obs.capped || obs.value > tm.deadline)) {
            tm.worst_case_path = build_witness_path(release_states, obs.witness_target);
            if (!exact_ && !tm.worst_case_path.empty() && trace_ != nullptr &&
                (trace_->policy == tdg::SchedulePolicy::Fixed ||
                 trace_->policy == tdg::SchedulePolicy::FixedResume)) {
              std::vector<std::size_t> seq;
              seq.reserve(tm.worst_case_path.size());
              for (const std::string& tname : tm.worst_case_path) {
                for (std::size_t tid = 0; tid < net_.num_transitions(); ++tid) {
                  if (net_.transition(TransitionId{tid}).name == tname) {
                    seq.push_back(tid);
                    break;
                  }
                }
              }
              if (seq.size() == tm.worst_case_path.size()) {
                const auto lp_res = verify_path_timing_lp(net_, seq);
                if (!lp_res.feasible) {
                  tm.worst_case_path.clear();
                }
              }
            }
          }
        }
        if (wcrt_lb_valid_) {
          if (capped || !tm.wcrt.infinite) {
            tm.wcrt_lb.value = tm.wcrt.value;
            tm.wcrt_lb.infinite = false;
          } else {
            tm.wcrt_lb.infinite = true;
          }
        }
      } else {
        tm.wcrt = to_time(run_dp(task, w_dwell_max, true, release_states));
        if (wcrt_lb_valid_) {
          tm.wcrt_lb = to_time(run_dp(task, w_dwell_min, true, release_states));
        }
        infinite_proven = tm.wcrt.infinite;
      }

      tm.wcrt_interval_tight = wcrt_lb_valid_ && !tm.wcrt.infinite && !tm.wcrt_lb.infinite &&
                               tm.wcrt.value == tm.wcrt_lb.value;
      tm.wcrt_exact = observation_used ? (!capped && !tm.wcrt.infinite && exact_)
                                       : tm.wcrt_interval_tight;

      tm.bcrt = to_time(run_dp(task, w_dwell_min, false, release_states));
      if (!tm.bcrt.infinite && tm.bcet > tm.bcrt.value) {
        tm.bcrt.value = tm.bcet;
      }
      tm.jitter.infinite = tm.wcrt.infinite;
      if (!tm.wcrt.infinite && !tm.bcrt.infinite) {
        tm.jitter.value = std::max<long long>(0, tm.wcrt.value - tm.bcrt.value);
      }
      tm.worst_interference = to_time(run_dp(task, w_interf, true, release_states));
      tm.worst_blocking = to_time(run_dp(task, w_block, true, release_states));
      const DPResult preempt = run_dp(task, w_preempt, true, release_states);
      tm.max_preemptions = preempt.infinite ? -1 : static_cast<int>(preempt.value);

      if (tm.has_deadline) {
        tm.verdict = deadline_verdict_from_bounds(tm, graph_complete(), wcrt_lb_valid_,
                                                  infinite_proven);
        tm.deadline_missed = tm.verdict == DeadlineVerdict::Misses;
        tm.slack.infinite = tm.wcrt.infinite;
        if (!tm.wcrt.infinite) {
          tm.slack.value = static_cast<long long>(tm.deadline) - tm.wcrt.value;
        }
      }
    }

    report.tasks.push_back(std::move(tm));
  }
}

}  // namespace ptpn::verify
