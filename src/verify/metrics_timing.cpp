#include "verify/metrics.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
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

struct WindowEvalResult {
  bool reachable = false;
  bool infinite = false;
  bool exact = true;
  long long value = 0;
  std::vector<std::string> witness_path;
};

constexpr std::size_t kMaxLpQueriesPerObjective = 4096;

}  // namespace

MetricsAnalyzer::CompletionObservation MetricsAnalyzer::observe_completions(
    const TaskTopology& task, int cap) const {
  CompletionObservation result;
  for (std::size_t v = 0; v < num_vertices_; ++v) {
    for (const Edge& e : out_edges_[v]) {
      if (!edge_completes_task(task, v, e)) {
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
        if (edge_completes_task(task, v, e)) {
          DPResult cand;
          cand.reachable = true;
          if (is_inf(w)) {
            cand.infinite = true;
          } else {
            cand.value = w;
          }
          best = maximize ? combine_max(best, cand) : combine_min(best, cand);
        } else if (task_pending(task, e.target)) {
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

  bool has_zones = num_vertices_ > 0;
  for (std::size_t sid = 0; sid < num_vertices_ && has_zones; ++sid) {
    if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0) {
      has_zones = false;
    }
  }

  auto evaluate_window_lp =
      [&](const std::vector<const TaskTopology*>& stage_tasks,
          const std::vector<std::size_t>& starts,
          const std::function<double(std::size_t, const Edge&)>& weight_fn,
          const std::function<int(std::size_t, const Edge&)>& ub_fn,
          const std::function<int(std::size_t, const Edge&)>& lb_fn,
          bool maximize, bool track_witness) -> WindowEvalResult {
    WindowEvalResult res;
    if (starts.empty() || stage_tasks.empty() || num_vertices_ == 0) {
      return res;
    }

    const std::size_t k = stage_tasks.size();
    const std::size_t total_states = num_vertices_ * k;
    auto enc = [&](std::size_t v, std::size_t stage) { return v * k + stage; };

    struct TransEdge {
      std::size_t next_state = 0;
      bool completes = false;
      Edge edge;
      int ub = 0;
      int lb = 0;
      double weight = 0.0;
    };

    // Forward BFS over active states (v, stage) from (start, 0).
    std::vector<char> active(total_states, 0);
    std::vector<std::size_t> order;
    std::vector<std::vector<TransEdge>> adj(total_states);
    std::vector<std::vector<std::size_t>> rev_adj(total_states);
    std::vector<char> has_direct_comp(total_states, 0);

    std::queue<std::size_t> bfs;
    for (std::size_t s : starts) {
      if (s < num_vertices_) {
        const std::size_t st = enc(s, 0);
        if (!active[st]) {
          active[st] = 1;
          bfs.push(st);
        }
      }
    }
    while (!bfs.empty()) {
      const std::size_t st = bfs.front();
      bfs.pop();
      order.push_back(st);
      const std::size_t v = st / k;
      const std::size_t s = st % k;
      for (const Edge& e : out_edges_[v]) {
        const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
        if (s + 1 == k && completes_stage) {
          TransEdge te;
          te.completes = true;
          te.edge = e;
          te.ub = ub_fn(v, e);
          te.lb = lb_fn(v, e);
          te.weight = weight_fn(v, e);
          adj[st].push_back(te);
          has_direct_comp[st] = 1;
          continue;
        }
        const std::size_t next_s = (completes_stage && s + 1 < k) ? (s + 1) : s;
        if (next_s == 0 && !task_pending(*stage_tasks[0], e.target)) {
          continue;
        }
        const std::size_t next_st = enc(e.target, next_s);
        TransEdge te;
        te.next_state = next_st;
        te.completes = false;
        te.edge = e;
        te.ub = ub_fn(v, e);
        te.lb = lb_fn(v, e);
        te.weight = weight_fn(v, e);
        adj[st].push_back(te);
        rev_adj[next_st].push_back(st);
        if (!active[next_st]) {
          active[next_st] = 1;
          bfs.push(next_st);
        }
      }
    }

    // Backward reachability to completion.
    std::vector<char> can_reach_comp(total_states, 0);
    std::queue<std::size_t> rbfs;
    for (std::size_t st : order) {
      if (has_direct_comp[st]) {
        can_reach_comp[st] = 1;
        rbfs.push(st);
      }
    }
    while (!rbfs.empty()) {
      const std::size_t st = rbfs.front();
      rbfs.pop();
      for (std::size_t prev : rev_adj[st]) {
        if (!can_reach_comp[prev]) {
          can_reach_comp[prev] = 1;
          rbfs.push(prev);
        }
      }
    }

    // Compute remaining bounds rem_ub (for max) and rem_lb (for min).
    // rem_ub is finite on DAG states, or kInfTime on states that can reach any positive-ub cycle.
    std::vector<int> color(total_states, 0);
    std::vector<long long> rem_ub(total_states, -1);
    constexpr long long kInfBound = std::numeric_limits<long long>::max() / 4;
    std::function<long long(std::size_t)> calc_ub = [&](std::size_t st) -> long long {
      if (!can_reach_comp[st]) {
        return -1;
      }
      if (color[st] == 2) {
        return rem_ub[st];
      }
      if (color[st] == 1) {
        return kInfBound;
      }
      color[st] = 1;
      long long best = -1;
      for (const TransEdge& te : adj[st]) {
        if (te.completes) {
          const long long cand = is_inf(te.ub) ? kInfBound : static_cast<long long>(te.ub);
          best = std::max(best, cand);
        } else if (can_reach_comp[te.next_state]) {
          const long long sub = calc_ub(te.next_state);
          if (sub >= 0) {
            if (is_inf(te.ub) || sub >= kInfBound) {
              best = kInfBound;
            } else {
              best = std::max(best, static_cast<long long>(te.ub) + sub);
            }
          }
        }
      }
      color[st] = 2;
      rem_ub[st] = best;
      return best;
    };
    if (maximize) {
      for (std::size_t st : order) {
        if (can_reach_comp[st] && color[st] == 0) {
          calc_ub(st);
        }
      }
    }

    // Dijkstra-like backward shortest remaining lb for minimization.
    std::vector<long long> rem_lb(total_states, kInfBound);
    if (!maximize) {
      using P = std::pair<long long, std::size_t>;
      std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
      for (std::size_t st : order) {
        for (const TransEdge& te : adj[st]) {
          if (te.completes && !is_inf(te.lb)) {
            const long long w = static_cast<long long>(std::max(0, te.lb));
            if (w < rem_lb[st]) {
              rem_lb[st] = w;
            }
          }
        }
        if (rem_lb[st] < kInfBound) {
          pq.emplace(rem_lb[st], st);
        }
      }
      while (!pq.empty()) {
        const auto [d, st] = pq.top();
        pq.pop();
        if (d > rem_lb[st]) {
          continue;
        }
        for (std::size_t prev : rev_adj[st]) {
          for (const TransEdge& te : adj[prev]) {
            if (!te.completes && te.next_state == st && !is_inf(te.lb)) {
              const long long nd = d + static_cast<long long>(std::max(0, te.lb));
              if (nd < rem_lb[prev]) {
                rem_lb[prev] = nd;
                pq.emplace(nd, prev);
              }
            }
          }
        }
      }
    }

    bool has_best = false;
    double best_obj = maximize ? -1.0 : std::numeric_limits<double>::infinity();
    std::vector<ScgPathStep> best_steps;
    std::size_t lp_queries = 0;
    bool budget_exceeded = false;

    std::vector<ScgPathStep> path_steps;
    std::vector<double> path_weights;
    std::vector<long long> stack_prefix_ub;
    std::vector<long long> stack_prefix_lb;
    std::unordered_map<std::size_t, std::size_t> stack_pos;

    auto name_steps = [&](const std::vector<ScgPathStep>& steps) {
      std::vector<std::string> names;
      names.reserve(steps.size());
      for (const ScgPathStep& step : steps) {
        names.push_back(step.transition_id < net_.num_transitions()
                            ? net_.transition(TransitionId{step.transition_id}).name
                            : std::string("T") + std::to_string(step.transition_id));
      }
      return names;
    };

    std::size_t current_start_vertex = 0;

    std::function<void(std::size_t, long long, long long)> dfs =
        [&](std::size_t st, long long prefix_ub, long long prefix_lb) {
          if (budget_exceeded || (maximize && res.infinite)) {
            return;
          }
          if (has_best) {
            if (maximize) {
              if (can_reach_comp[st] && rem_ub[st] >= 0 && rem_ub[st] < kInfBound &&
                  prefix_ub < kInfBound &&
                  static_cast<double>(prefix_ub + rem_ub[st]) <= best_obj + 1e-6) {
                return;
              }
            } else {
              if (can_reach_comp[st] && rem_lb[st] < kInfBound &&
                  static_cast<double>(prefix_lb + rem_lb[st]) >= best_obj - 1e-6) {
                return;
              }
            }
          }

          // Order branches best-first to tighten B&B bound immediately.
          std::vector<const TransEdge*> branches;
          branches.reserve(adj[st].size());
          for (const TransEdge& te : adj[st]) {
            branches.push_back(&te);
          }
          if (maximize) {
            std::stable_sort(branches.begin(), branches.end(),
                             [&](const TransEdge* a, const TransEdge* b) {
                               auto score = [&](const TransEdge* te) -> long long {
                                 if (te->completes) {
                                   return is_inf(te->ub) ? kInfBound : te->ub;
                                 }
                                 if (!can_reach_comp[te->next_state]) {
                                   return -1;
                                 }
                                 const long long rem = rem_ub[te->next_state];
                                 if (is_inf(te->ub) || rem >= kInfBound) {
                                   return kInfBound;
                                 }
                                 return rem < 0 ? -1 : static_cast<long long>(te->ub) + rem;
                               };
                               if (a->completes != b->completes &&
                                   (score(a) == score(b))) {
                                 return a->completes;
                               }
                               return score(a) > score(b);
                             });
          } else {
            std::stable_sort(branches.begin(), branches.end(),
                             [&](const TransEdge* a, const TransEdge* b) {
                               auto score = [&](const TransEdge* te) -> long long {
                                 if (te->completes) {
                                   return is_inf(te->lb) ? kInfBound : te->lb;
                                 }
                                 if (!can_reach_comp[te->next_state]) {
                                   return kInfBound;
                                 }
                                 const long long rem = rem_lb[te->next_state];
                                 if (is_inf(te->lb) || rem >= kInfBound) {
                                   return kInfBound;
                                 }
                                 return static_cast<long long>(te->lb) + rem;
                               };
                               return score(a) < score(b);
                             });
          }

          for (const TransEdge* te : branches) {
            if (budget_exceeded || (maximize && res.infinite)) {
              return;
            }
            const ScgPathStep step{st / k, te->edge.target,
                                   static_cast<std::size_t>(te->edge.transition_id)};

            if (te->completes) {
              const long long leaf_ub =
                  (is_inf(te->ub) || prefix_ub >= kInfBound)
                      ? kInfBound
                      : prefix_ub + static_cast<long long>(te->ub);
              const long long leaf_lb =
                  (is_inf(te->lb) || prefix_lb >= kInfBound)
                      ? kInfBound
                      : prefix_lb + static_cast<long long>(te->lb);
              if (has_best) {
                if (maximize && leaf_ub < kInfBound &&
                    static_cast<double>(leaf_ub) <= best_obj + 1e-6) {
                  continue;
                }
                if (!maximize && leaf_lb < kInfBound &&
                    static_cast<double>(leaf_lb) >= best_obj - 1e-6) {
                  continue;
                }
              }

              if (lp_queries >= kMaxLpQueriesPerObjective) {
                budget_exceeded = true;
                return;
              }
              path_steps.push_back(step);
              path_weights.push_back(te->weight);
              ++lp_queries;
              const PathTimingResult lp = solve_scg_window_lp(
                  net_, graph_, trace_, current_start_vertex, path_steps, 0, path_weights,
                  !maximize, maximize);
              if (lp.feasible) {
                res.reachable = true;
                if (maximize) {
                  if (lp.unbounded) {
                    res.infinite = true;
                    if (track_witness) {
                      res.witness_path = name_steps(path_steps);
                    }
                    path_steps.pop_back();
                    path_weights.pop_back();
                    return;
                  }
                  if (!has_best || lp.max_response > best_obj) {
                    has_best = true;
                    best_obj = lp.max_response;
                    if (track_witness) {
                      best_steps = path_steps;
                    }
                  }
                } else {
                  if (!has_best || lp.min_response < best_obj) {
                    has_best = true;
                    best_obj = lp.min_response;
                  }
                }
              }
              path_steps.pop_back();
              path_weights.pop_back();
              continue;
            }

            // Internal edge to te->next_state.
            const auto sit = stack_pos.find(te->next_state);
            if (sit != stack_pos.end()) {
              // Cycle detected inside in-flight subgraph!
              if (!maximize) {
                continue;
              }
              const std::size_t cyc_start = sit->second;
              // Check if cycle can contribute positive objective weight.
              bool has_pos_ub = !is_inf(te->ub) ? (te->ub > 0) : true;
              if (!has_pos_ub) {
                for (std::size_t j = cyc_start; j < path_weights.size(); ++j) {
                  if (path_weights[j] > 0.0) {
                    has_pos_ub = true;
                    break;
                  }
                }
              }
              if (!has_pos_ub) {
                continue;
              }
              if (lp_queries >= kMaxLpQueriesPerObjective) {
                budget_exceeded = true;
                return;
              }
              std::vector<ScgPathStep> cyc_test = path_steps;
              cyc_test.push_back(step);
              std::vector<double> cyc_weights(cyc_test.size(), 0.0);
              for (std::size_t j = cyc_start; j < path_weights.size(); ++j) {
                cyc_weights[j] = path_weights[j];
              }
              cyc_weights.back() = te->weight;

              ++lp_queries;
              const PathTimingResult lp1 = solve_scg_window_lp(
                  net_, graph_, trace_, current_start_vertex, cyc_test, 0, cyc_weights, false,
                  true);
              if (lp1.feasible && (lp1.unbounded || lp1.max_response > 1e-6)) {
                // Verify second unroll of the cycle is also feasible with positive duration.
                const std::size_t cyc_len = cyc_test.size() - cyc_start;
                std::vector<ScgPathStep> cyc2 = cyc_test;
                std::vector<double> cyc2_weights(cyc_test.size() + cyc_len, 0.0);
                for (std::size_t j = 0; j < cyc_len; ++j) {
                  cyc2.push_back(cyc_test[cyc_start + j]);
                  cyc2_weights[cyc_test.size() + j] = cyc_weights[cyc_start + j];
                }
                ++lp_queries;
                const PathTimingResult lp2 = solve_scg_window_lp(
                    net_, graph_, trace_, current_start_vertex, cyc2, 0, cyc2_weights, false, true);
                if (lp2.feasible && (lp2.unbounded || lp2.max_response > 1e-6)) {
                  res.reachable = true;
                  res.infinite = true;
                  if (track_witness) {
                    res.witness_path = name_steps(cyc_test);
                  }
                  return;
                }
              }
              continue;
            }

            // If we're minimizing or no cycle was requested here, prune states that cannot reach completion.
            if (!can_reach_comp[te->next_state] && !maximize) {
              continue;
            }
            // Note: even when maximize is true, if !can_reach_comp[te->next_state], the branch can only
            // matter if it leads to a starvation cycle; if it ends in a dead-end with no cycle,
            // exploring active edges catches any starvation cycle.
            const long long next_ub =
                (is_inf(te->ub) || prefix_ub >= kInfBound)
                    ? kInfBound
                    : prefix_ub + static_cast<long long>(te->ub);
            const long long next_lb =
                (is_inf(te->lb) || prefix_lb >= kInfBound)
                    ? kInfBound
                    : prefix_lb + static_cast<long long>(te->lb);

            const std::size_t pos = path_steps.size();
            path_steps.push_back(step);
            path_weights.push_back(te->weight);
            stack_pos[te->next_state] = pos + 1;
            dfs(te->next_state, next_ub, next_lb);
            stack_pos.erase(te->next_state);
            path_steps.pop_back();
            path_weights.pop_back();
          }
        };

    for (std::size_t s : starts) {
      if (s >= num_vertices_ || (maximize && res.infinite) || budget_exceeded) {
        break;
      }
      current_start_vertex = s;
      const std::size_t start_st = enc(s, 0);
      stack_pos.clear();
      path_steps.clear();
      path_weights.clear();
      stack_pos[start_st] = 0;
      dfs(start_st, 0, 0);
      stack_pos.erase(start_st);
    }

    res.exact = !budget_exceeded;
    if (res.infinite) {
      return res;
    }
    if (has_best) {
      res.value = maximize ? static_cast<long long>(std::ceil(best_obj - 1e-6))
                           : static_cast<long long>(std::floor(best_obj + 1e-6));
      if (res.value < 0) {
        res.value = 0;
      }
      if (track_witness && res.witness_path.empty()) {
        res.witness_path = name_steps(best_steps);
      }
    }
    return res;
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
    if (task.has_entry || !task.entry_places.empty()) {
      std::set<std::size_t> uniq;
      bool released_at_zero = false;
      for (engine::SCVertex initial : initial_vertices_) {
        const std::size_t v = graph_.compact_vertex(initial).id;
        if (v >= discrete_of_.size() || discrete_of_[v] == nullptr) {
          continue;
        }
        if (task_at_entry(task, v)) {
          uniq.insert(v);
          released_at_zero = true;
        }
      }
      if (released_at_zero) {
        tm.activations++;
      }
      for (std::size_t v = 0; v < num_vertices_; ++v) {
        for (const Edge& e : out_edges_[v]) {
          if (edge_releases_task(task, v, e)) {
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
      bool scg_lp_used = false;
      bool scg_lp_exact = true;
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
      } else if (exact_wcrt_ && has_zones && wcrt_lb_valid_) {
        scg_lp_used = true;
        const auto unit_w = [](std::size_t, const Edge&) { return 1.0; };
        const WindowEvalResult wcrt_res = evaluate_window_lp(
            {&task}, release_states, unit_w, w_dwell_max, w_dwell_min, true, true);
        scg_lp_exact = wcrt_res.exact;
        if (!wcrt_res.reachable || wcrt_res.infinite) {
          tm.wcrt.infinite = true;
          tm.wcrt_lb.infinite = true;
          infinite_proven = graph_complete();
          tm.worst_case_path = wcrt_res.witness_path;
        } else {
          tm.wcrt.value = wcrt_res.value;
          tm.wcrt_lb.value = wcrt_res.value;
          tm.worst_case_path = wcrt_res.witness_path;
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
      if (observation_used) {
        tm.wcrt_exact = !capped && !tm.wcrt.infinite && exact_;
      } else if (scg_lp_used) {
        tm.wcrt_exact = !tm.wcrt.infinite && exact_ && scg_lp_exact;
      } else {
        tm.wcrt_exact = tm.wcrt_interval_tight && exact_;
      }

      if (scg_lp_used) {
        const auto unit_w = [](std::size_t, const Edge&) { return 1.0; };
        const WindowEvalResult bcrt_res = evaluate_window_lp(
            {&task}, release_states, unit_w, w_dwell_max, w_dwell_min, false, false);
        if (!bcrt_res.reachable || bcrt_res.infinite) {
          tm.bcrt.infinite = true;
        } else {
          tm.bcrt.value = bcrt_res.value;
        }

        const auto interf_w = [&](std::size_t v, const Edge&) {
          return task_suspended(task, v) ? 1.0 : 0.0;
        };
        const auto zero_lb = [](std::size_t, const Edge&) { return 0; };
        const WindowEvalResult interf_res = evaluate_window_lp(
            {&task}, release_states, interf_w, w_interf, zero_lb, true, false);
        if (interf_res.infinite) {
          tm.worst_interference.infinite = true;
        } else if (interf_res.reachable) {
          tm.worst_interference.value = interf_res.value;
        }

        const auto block_w = [&](std::size_t v, const Edge&) {
          return task_blocked_by_lower(task, v) ? 1.0 : 0.0;
        };
        const WindowEvalResult block_res = evaluate_window_lp(
            {&task}, release_states, block_w, w_block, zero_lb, true, false);
        if (block_res.infinite) {
          tm.worst_blocking.infinite = true;
        } else if (block_res.reachable) {
          tm.worst_blocking.value = block_res.value;
        }
      } else {
        tm.bcrt = to_time(run_dp(task, w_dwell_min, false, release_states));
        tm.worst_interference = to_time(run_dp(task, w_interf, true, release_states));
        tm.worst_blocking = to_time(run_dp(task, w_block, true, release_states));
      }

      if (!tm.bcrt.infinite && tm.bcet > tm.bcrt.value) {
        tm.bcrt.value = tm.bcet;
      }
      tm.jitter.infinite = tm.wcrt.infinite;
      if (!tm.wcrt.infinite && !tm.bcrt.infinite) {
        tm.jitter.value = std::max<long long>(0, tm.wcrt.value - tm.bcrt.value);
      }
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

void MetricsAnalyzer::compute_chain_timing(MetricsReport& report) {
  if (trace_ == nullptr || trace_->chains.empty()) {
    return;
  }

  std::unordered_map<std::string, const TaskTopology*> topo_by_name;
  for (const TaskTopology& topo : tasks_) {
    topo_by_name.emplace(topo.name, &topo);
  }

  bool has_zones = num_vertices_ > 0;
  for (std::size_t sid = 0; sid < num_vertices_ && has_zones; ++sid) {
    if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0) {
      has_zones = false;
    }
  }

  for (const lower::ChainTrace& chain : trace_->chains) {
    ChainMetrics cm;
    cm.id = chain.id;
    cm.tasks = chain.tasks;
    cm.deadline = chain.deadline;
    cm.has_deadline = chain.has_deadline;

    std::vector<const TaskTopology*> stage_tasks;
    stage_tasks.reserve(chain.tasks.size());
    bool valid = !chain.tasks.empty();
    for (const std::string& tname : chain.tasks) {
      const auto it = topo_by_name.find(tname);
      if (it == topo_by_name.end()) {
        valid = false;
        break;
      }
      stage_tasks.push_back(it->second);
    }
    if (!valid) {
      report.chains.push_back(std::move(cm));
      continue;
    }

    const TaskTopology& first_task = *stage_tasks.front();
    std::vector<std::size_t> release_states;
    if (first_task.has_entry || !first_task.entry_places.empty()) {
      std::set<std::size_t> uniq;
      for (engine::SCVertex initial : initial_vertices_) {
        const std::size_t v = graph_.compact_vertex(initial).id;
        if (v < discrete_of_.size() && discrete_of_[v] != nullptr &&
            task_at_entry(first_task, v)) {
          uniq.insert(v);
        }
      }
      for (std::size_t v = 0; v < num_vertices_; ++v) {
        for (const Edge& e : out_edges_[v]) {
          if (edge_releases_task(first_task, v, e)) {
            uniq.insert(e.target);
          }
        }
      }
      release_states.assign(uniq.begin(), uniq.end());
    }
    cm.observed = !release_states.empty();
    if (!cm.observed) {
      report.chains.push_back(std::move(cm));
      continue;
    }

    const std::size_t k = stage_tasks.size();
    const bool use_lp = exact_wcrt_ && has_zones && wcrt_lb_valid_;

    auto run_chain_dp = [&](bool maximize, bool use_min_dwell) -> DPResult {
      const std::size_t total_states = num_vertices_ * k;
      std::vector<DPResult> memo(total_states);
      std::vector<char> color(total_states, 0);
      std::function<DPResult(std::size_t, std::size_t)> dfs = [&](std::size_t v,
                                                                  std::size_t s) -> DPResult {
        const std::size_t st = v * k + s;
        if (color[st] == 2) {
          return memo[st];
        }
        if (color[st] == 1) {
          DPResult r;
          if (maximize) {
            r.reachable = true;
            r.infinite = true;
          }
          return r;
        }
        color[st] = 1;
        DPResult best;
        for (const Edge& e : out_edges_[v]) {
          const int w = use_min_dwell ? e.dwell_min : e.dwell_max;
          const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
          if (s + 1 == k && completes_stage) {
            DPResult cand;
            cand.reachable = true;
            if (is_inf(w)) {
              cand.infinite = true;
            } else {
              cand.value = w;
            }
            best = maximize ? combine_max(best, cand) : combine_min(best, cand);
          } else {
            const std::size_t next_s = (completes_stage && s + 1 < k) ? (s + 1) : s;
            if (next_s == 0 && !task_pending(*stage_tasks[0], e.target)) {
              continue;
            }
            const DPResult sub = dfs(e.target, next_s);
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
        color[st] = 2;
        memo[st] = best;
        return best;
      };
      DPResult overall;
      for (std::size_t s : release_states) {
        const DPResult r = dfs(s, 0);
        if (r.reachable) {
          overall = maximize ? combine_max(overall, r) : combine_min(overall, r);
        }
      }
      return overall;
    };

    if (use_lp) {
      // Reuse multi-stage SCG-LP B&B over `(v, stage)`.
      auto enc = [&](std::size_t v, std::size_t stage) { return v * k + stage; };
      const std::size_t total_states = num_vertices_ * k;
      struct ChainEdge {
        std::size_t next_state = 0;
        bool completes = false;
        Edge edge;
      };
      std::vector<char> active(total_states, 0);
      std::vector<std::size_t> order;
      std::vector<std::vector<ChainEdge>> adj(total_states);
      std::vector<std::vector<std::size_t>> rev_adj(total_states);
      std::vector<char> has_comp(total_states, 0);
      std::queue<std::size_t> bfs;
      for (std::size_t s : release_states) {
        const std::size_t st = enc(s, 0);
        if (!active[st]) {
          active[st] = 1;
          bfs.push(st);
        }
      }
      while (!bfs.empty()) {
        const std::size_t st = bfs.front();
        bfs.pop();
        order.push_back(st);
        const std::size_t v = st / k;
        const std::size_t s = st % k;
        for (const Edge& e : out_edges_[v]) {
          const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
          if (s + 1 == k && completes_stage) {
            adj[st].push_back({0, true, e});
            has_comp[st] = 1;
            continue;
          }
          const std::size_t next_s = (completes_stage && s + 1 < k) ? (s + 1) : s;
          if (next_s == 0 && !task_pending(*stage_tasks[0], e.target)) {
            continue;
          }
          const std::size_t nst = enc(e.target, next_s);
          adj[st].push_back({nst, false, e});
          rev_adj[nst].push_back(st);
          if (!active[nst]) {
            active[nst] = 1;
            bfs.push(nst);
          }
        }
      }
      std::vector<char> can_reach(total_states, 0);
      std::queue<std::size_t> rbfs;
      for (std::size_t st : order) {
        if (has_comp[st]) {
          can_reach[st] = 1;
          rbfs.push(st);
        }
      }
      while (!rbfs.empty()) {
        const std::size_t st = rbfs.front();
        rbfs.pop();
        for (std::size_t prev : rev_adj[st]) {
          if (!can_reach[prev]) {
            can_reach[prev] = 1;
            rbfs.push(prev);
          }
        }
      }

      constexpr long long kInfBound = std::numeric_limits<long long>::max() / 4;
      std::vector<int> color(total_states, 0);
      std::vector<long long> rem_ub(total_states, -1);
      std::function<long long(std::size_t)> calc_ub = [&](std::size_t st) -> long long {
        if (!can_reach[st]) {
          return -1;
        }
        if (color[st] == 2) {
          return rem_ub[st];
        }
        if (color[st] == 1) {
          return kInfBound;
        }
        color[st] = 1;
        long long best = -1;
        for (const ChainEdge& ce : adj[st]) {
          if (ce.completes) {
            best = std::max(best, is_inf(ce.edge.dwell_max)
                                      ? kInfBound
                                      : static_cast<long long>(ce.edge.dwell_max));
          } else if (can_reach[ce.next_state]) {
            const long long sub = calc_ub(ce.next_state);
            if (sub >= 0) {
              best = (is_inf(ce.edge.dwell_max) || sub >= kInfBound)
                         ? kInfBound
                         : std::max(best, static_cast<long long>(ce.edge.dwell_max) + sub);
            }
          }
        }
        color[st] = 2;
        rem_ub[st] = best;
        return best;
      };
      for (std::size_t st : order) {
        if (can_reach[st] && color[st] == 0) {
          calc_ub(st);
        }
      }

      std::vector<long long> rem_lb(total_states, kInfBound);
      {
        using P = std::pair<long long, std::size_t>;
        std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
        for (std::size_t st : order) {
          for (const ChainEdge& ce : adj[st]) {
            if (ce.completes && !is_inf(ce.edge.dwell_min)) {
              rem_lb[st] = std::min(rem_lb[st], static_cast<long long>(std::max(0, ce.edge.dwell_min)));
            }
          }
          if (rem_lb[st] < kInfBound) {
            pq.emplace(rem_lb[st], st);
          }
        }
        while (!pq.empty()) {
          const auto [d, st] = pq.top();
          pq.pop();
          if (d > rem_lb[st]) {
            continue;
          }
          for (std::size_t prev : rev_adj[st]) {
            for (const ChainEdge& ce : adj[prev]) {
              if (!ce.completes && ce.next_state == st && !is_inf(ce.edge.dwell_min)) {
                const long long nd = d + static_cast<long long>(std::max(0, ce.edge.dwell_min));
                if (nd < rem_lb[prev]) {
                  rem_lb[prev] = nd;
                  pq.emplace(nd, prev);
                }
              }
            }
          }
        }
      }

      auto run_chain_lp = [&](bool maximize) -> WindowEvalResult {
        WindowEvalResult out;
        bool has_best = false;
        double best_obj = maximize ? -1.0 : std::numeric_limits<double>::infinity();
        std::vector<ScgPathStep> best_steps;
        std::size_t queries = 0;
        bool budget_exceeded = false;
        std::size_t start_v = 0;
        std::vector<ScgPathStep> steps;
        std::unordered_map<std::size_t, std::size_t> on_stack;

        auto name_steps = [&](const std::vector<ScgPathStep>& vec) {
          std::vector<std::string> names;
          names.reserve(vec.size());
          for (const ScgPathStep& step : vec) {
            names.push_back(step.transition_id < net_.num_transitions()
                                ? net_.transition(TransitionId{step.transition_id}).name
                                : std::string("T") + std::to_string(step.transition_id));
          }
          return names;
        };

        std::function<void(std::size_t, long long, long long)> dfs =
            [&](std::size_t st, long long pub, long long plb) {
              if (budget_exceeded || (maximize && out.infinite)) {
                return;
              }
              if (has_best) {
                if (maximize && can_reach[st] && rem_ub[st] >= 0 && rem_ub[st] < kInfBound &&
                    pub < kInfBound &&
                    static_cast<double>(pub + rem_ub[st]) <= best_obj + 1e-6) {
                  return;
                }
                if (!maximize && can_reach[st] && rem_lb[st] < kInfBound &&
                    static_cast<double>(plb + rem_lb[st]) >= best_obj - 1e-6) {
                  return;
                }
              }
              std::vector<const ChainEdge*> branches;
              branches.reserve(adj[st].size());
              for (const ChainEdge& ce : adj[st]) {
                branches.push_back(&ce);
              }
              if (maximize) {
                std::stable_sort(branches.begin(), branches.end(),
                                 [&](const ChainEdge* a, const ChainEdge* b) {
                                   auto sc = [&](const ChainEdge* ce) -> long long {
                                     if (ce->completes) {
                                       return is_inf(ce->edge.dwell_max) ? kInfBound : ce->edge.dwell_max;
                                     }
                                     if (!can_reach[ce->next_state]) {
                                       return -1;
                                     }
                                     const long long r = rem_ub[ce->next_state];
                                     return (is_inf(ce->edge.dwell_max) || r >= kInfBound)
                                                ? kInfBound
                                                : (r < 0 ? -1 : ce->edge.dwell_max + r);
                                   };
                                   return sc(a) > sc(b);
                                 });
              } else {
                std::stable_sort(branches.begin(), branches.end(),
                                 [&](const ChainEdge* a, const ChainEdge* b) {
                                   auto sc = [&](const ChainEdge* ce) -> long long {
                                     if (ce->completes) {
                                       return is_inf(ce->edge.dwell_min) ? kInfBound : ce->edge.dwell_min;
                                     }
                                     if (!can_reach[ce->next_state]) {
                                       return kInfBound;
                                     }
                                     const long long r = rem_lb[ce->next_state];
                                     return (is_inf(ce->edge.dwell_min) || r >= kInfBound)
                                                ? kInfBound
                                                : ce->edge.dwell_min + r;
                                   };
                                   return sc(a) < sc(b);
                                 });
              }

              for (const ChainEdge* ce : branches) {
                if (budget_exceeded || (maximize && out.infinite)) {
                  return;
                }
                const ScgPathStep step{st / k, ce->edge.target,
                                       static_cast<std::size_t>(ce->edge.transition_id)};
                if (ce->completes) {
                  if (queries >= kMaxLpQueriesPerObjective) {
                    budget_exceeded = true;
                    return;
                  }
                  steps.push_back(step);
                  ++queries;
                  const PathTimingResult lp = solve_scg_window_lp(
                      net_, graph_, trace_, start_v, steps, 0, {}, !maximize, maximize);
                  if (lp.feasible) {
                    out.reachable = true;
                    if (maximize) {
                      if (lp.unbounded) {
                        out.infinite = true;
                        out.witness_path = name_steps(steps);
                        steps.pop_back();
                        return;
                      }
                      if (!has_best || lp.max_response > best_obj) {
                        has_best = true;
                        best_obj = lp.max_response;
                        best_steps = steps;
                      }
                    } else if (!has_best || lp.min_response < best_obj) {
                      has_best = true;
                      best_obj = lp.min_response;
                    }
                  }
                  steps.pop_back();
                  continue;
                }
                const auto it = on_stack.find(ce->next_state);
                if (it != on_stack.end()) {
                  if (!maximize) {
                    continue;
                  }
                  if (queries >= kMaxLpQueriesPerObjective) {
                    budget_exceeded = true;
                    return;
                  }
                  const std::size_t cstart = it->second;
                  std::vector<ScgPathStep> cyc = steps;
                  cyc.push_back(step);
                  std::vector<double> w1(cyc.size(), 0.0);
                  for (std::size_t j = cstart; j < w1.size(); ++j) {
                    w1[j] = 1.0;
                  }
                  ++queries;
                  const PathTimingResult lp1 =
                      solve_scg_window_lp(net_, graph_, trace_, start_v, cyc, 0, w1, false, true);
                  if (lp1.feasible && (lp1.unbounded || lp1.max_response > 1e-6)) {
                    const std::size_t clen = cyc.size() - cstart;
                    std::vector<ScgPathStep> cyc2 = cyc;
                    std::vector<double> w2(cyc.size() + clen, 0.0);
                    for (std::size_t j = 0; j < clen; ++j) {
                      cyc2.push_back(cyc[cstart + j]);
                      w2[cyc.size() + j] = 1.0;
                    }
                    ++queries;
                    const PathTimingResult lp2 = solve_scg_window_lp(
                        net_, graph_, trace_, start_v, cyc2, 0, w2, false, true);
                    if (lp2.feasible && (lp2.unbounded || lp2.max_response > 1e-6)) {
                      out.reachable = true;
                      out.infinite = true;
                      out.witness_path = name_steps(cyc);
                      return;
                    }
                  }
                  continue;
                }
                if (!can_reach[ce->next_state] && !maximize) {
                  continue;
                }
                const long long nub = (is_inf(ce->edge.dwell_max) || pub >= kInfBound)
                                          ? kInfBound
                                          : pub + ce->edge.dwell_max;
                const long long nlb = (is_inf(ce->edge.dwell_min) || plb >= kInfBound)
                                          ? kInfBound
                                          : plb + ce->edge.dwell_min;
                const std::size_t pos = steps.size();
                steps.push_back(step);
                on_stack[ce->next_state] = pos + 1;
                dfs(ce->next_state, nub, nlb);
                on_stack.erase(ce->next_state);
                steps.pop_back();
              }
            };

        for (std::size_t s : release_states) {
          if ((maximize && out.infinite) || budget_exceeded) {
            break;
          }
          start_v = s;
          on_stack.clear();
          steps.clear();
          on_stack[enc(s, 0)] = 0;
          dfs(enc(s, 0), 0, 0);
        }
        out.exact = !budget_exceeded;
        if (!out.infinite && has_best) {
          out.value = maximize ? static_cast<long long>(std::ceil(best_obj - 1e-6))
                               : static_cast<long long>(std::floor(best_obj + 1e-6));
          out.value = std::max<long long>(0, out.value);
          out.witness_path = name_steps(best_steps);
        }
        return out;
      };

      const WindowEvalResult max_res = run_chain_lp(true);
      const WindowEvalResult min_res = run_chain_lp(false);
      if (!max_res.reachable || max_res.infinite) {
        cm.wcrt.infinite = true;
        cm.wcrt_lb.infinite = true;
      } else {
        cm.wcrt.value = max_res.value;
        cm.wcrt_lb.value = max_res.value;
      }
      cm.worst_case_path = max_res.witness_path;
      if (!min_res.reachable || min_res.infinite) {
        cm.bcrt.infinite = true;
      } else {
        cm.bcrt.value = min_res.value;
      }
      cm.wcrt_interval_tight = !cm.wcrt.infinite;
      cm.wcrt_exact = exact_ && !cm.wcrt.infinite && max_res.exact;
    } else {
      cm.wcrt = to_time(run_chain_dp(true, false));
      if (wcrt_lb_valid_) {
        cm.wcrt_lb = to_time(run_chain_dp(true, true));
      }
      cm.bcrt = to_time(run_chain_dp(false, true));
      cm.wcrt_interval_tight =
          wcrt_lb_valid_ && !cm.wcrt.infinite && !cm.wcrt_lb.infinite &&
          cm.wcrt.value == cm.wcrt_lb.value;
      cm.wcrt_exact = cm.wcrt_interval_tight && exact_;
    }

    cm.jitter.infinite = cm.wcrt.infinite;
    if (!cm.wcrt.infinite && !cm.bcrt.infinite) {
      cm.jitter.value = std::max<long long>(0, cm.wcrt.value - cm.bcrt.value);
    }

    if (cm.has_deadline) {
      if ((wcrt_lb_valid_ && !cm.wcrt_lb.infinite && cm.wcrt_lb.value > cm.deadline) ||
          (cm.wcrt.infinite && graph_complete())) {
        cm.verdict = DeadlineVerdict::Misses;
      } else if (!cm.wcrt.infinite && cm.wcrt.value <= cm.deadline && graph_complete()) {
        cm.verdict = DeadlineVerdict::Meets;
      } else {
        cm.verdict = DeadlineVerdict::Unknown;
      }
      cm.deadline_missed = cm.verdict == DeadlineVerdict::Misses;
      cm.slack.infinite = cm.wcrt.infinite;
      if (!cm.wcrt.infinite) {
        cm.slack.value = static_cast<long long>(cm.deadline) - cm.wcrt.value;
      }
    }

    report.chains.push_back(std::move(cm));
  }
}

}  // namespace ptpn::verify
