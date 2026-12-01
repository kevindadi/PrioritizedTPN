#include "verify/path_witness_lp.h"

#include <algorithm>
#include <limits>
#include <unordered_map>

#include "common/ids.h"
#include "engine/state_class.h"
#include "verify/lp_solver.h"

namespace ptpn::verify {

namespace {

struct ClockExpr {
  int init_col = -1;
  double init_const = 0.0;
  std::vector<int> step_cols;
  bool active_expr = false;
};

void append_clock_expr(const ClockExpr& expr, SparseRow& row, double sign = 1.0) {
  if (expr.init_col >= 0) {
    row.cols.push_back(expr.init_col);
    row.coeffs.push_back(sign);
  }
  for (const int col : expr.step_cols) {
    row.cols.push_back(col);
    row.coeffs.push_back(sign);
  }
}

void add_diff_row(LinearProgram& lp, const ClockExpr& lhs, const ClockExpr& rhs, double upper_rhs) {
  // lhs - rhs <= upper_rhs
  // Combine duplicate column coefficients cleanly for HiGHS.
  std::unordered_map<int, double> acc;
  if (lhs.init_col >= 0) {
    acc[lhs.init_col] += 1.0;
  }
  for (const int col : lhs.step_cols) {
    acc[col] += 1.0;
  }
  if (rhs.init_col >= 0) {
    acc[rhs.init_col] -= 1.0;
  }
  for (const int col : rhs.step_cols) {
    acc[col] -= 1.0;
  }
  const double rhs_const = upper_rhs - lhs.init_const + rhs.init_const;
  SparseRow row;
  row.cols.reserve(acc.size());
  row.coeffs.reserve(acc.size());
  for (const auto& [c, coeff] : acc) {
    if (coeff != 0.0) {
      row.cols.push_back(c);
      row.coeffs.push_back(coeff);
    }
  }
  if (row.cols.empty()) {
    // Purely constant inequality: enforce via infeasible dummy if violated.
    if (0.0 > rhs_const + 1e-9) {
      row.cols.push_back(0);
      row.coeffs.push_back(0.0);
      row.lower = 1.0;
      lp.rows.push_back(std::move(row));
    }
    return;
  }
  row.upper = rhs_const;
  lp.rows.push_back(std::move(row));
}

bool contains_sorted(const std::vector<std::size_t>& sorted, std::size_t val) noexcept {
  return std::binary_search(sorted.begin(), sorted.end(), val);
}

bool task_is_in_flight_marking(const lower::TaskTrace& task, std::span<const int> marking) {
  if (task.entry_places.size() > 1) {
    bool all_entries = true;
    for (const PlaceId ep : task.entry_places) {
      if (!ep.is_valid() || ep.index() >= marking.size() || marking[ep.index()] <= 0) {
        all_entries = false;
        break;
      }
    }
    if (all_entries) {
      return true;
    }
    for (const PlaceId ap : task.admitted_places) {
      if (ap.is_valid() && ap.index() < marking.size() && marking[ap.index()] > 0) {
        return true;
      }
    }
    return false;
  }
  for (const PlaceId p : task.in_flight_places) {
    if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

PathTimingResult verify_path_timing_lp(const petri::Net& net,
                                       const std::vector<std::size_t>& firing_sequence,
                                       std::optional<std::size_t> release_step,
                                       std::optional<std::size_t> completion_step) {
  PathTimingResult result;
  const std::size_t steps = firing_sequence.size();
  if (steps == 0) {
    result.feasible = true;
    return result;
  }
  if (release_step.has_value() && completion_step.has_value() &&
      (*completion_step >= steps || *release_step > *completion_step)) {
    return result;
  }

  const std::size_t n_trans = net.num_transitions();
  petri::Marking marking = net.initial_marking();
  std::vector<std::vector<int>> active_steps(n_trans);

  LinearProgram base;
  base.num_vars = steps;
  base.col_lower.assign(steps, 0.0);
  base.col_upper.assign(steps, std::numeric_limits<double>::infinity());

  for (std::size_t step = 0; step < steps; ++step) {
    const std::size_t fired = firing_sequence[step];
    if (fired >= n_trans || !net.is_enabled(marking, TransitionId{fired})) {
      return result;  // structurally infeasible sequence
    }

    // Collect structurally enabled transitions and highest priority per core.
    std::vector<std::size_t> enabled;
    std::unordered_map<int, int> max_prio_on_core;
    for (std::size_t t = 0; t < n_trans; ++t) {
      if (!net.is_enabled(marking, TransitionId{t})) {
        continue;
      }
      enabled.push_back(t);
      const auto& tr = net.transition(TransitionId{t});
      auto it = max_prio_on_core.find(tr.core);
      if (it == max_prio_on_core.end() || tr.priority > it->second) {
        max_prio_on_core[tr.core] = tr.priority;
      }
    }

    const int fired_core = net.transition(TransitionId{fired}).core;
    const int fired_prio = net.transition(TransitionId{fired}).priority;
    if (fired_prio < max_prio_on_core[fired_core]) {
      return result;  // blocked by strictly higher-priority transition on its core
    }

    // Determine active transitions during `step`: one top-priority transition per
    // core (on `fired_core`, the fired transition itself holds the core).
    std::unordered_map<int, std::size_t> winner_on_core;
    winner_on_core[fired_core] = fired;
    for (std::size_t t : enabled) {
      const auto& tr = net.transition(TransitionId{t});
      if (tr.core == fired_core || tr.priority != max_prio_on_core[tr.core]) {
        continue;
      }
      if (winner_on_core.find(tr.core) == winner_on_core.end()) {
        winner_on_core[tr.core] = t;
      }
    }

    for (const auto& [core, active_t] : winner_on_core) {
      (void)core;
      active_steps[active_t].push_back(static_cast<int>(step));
    }

    // Strong time semantics: no active transition can overshoot its static latest bound.
    for (const auto& [core, active_t] : winner_on_core) {
      (void)core;
      const int up = net.transition(TransitionId{active_t}).time_interval.effective_latest();
      if (up != kInfTime && active_t != fired) {
        SparseRow cap_row;
        cap_row.cols = active_steps[active_t];
        cap_row.coeffs.assign(cap_row.cols.size(), 1.0);
        cap_row.upper = static_cast<double>(up);
        base.rows.push_back(std::move(cap_row));
      }
    }

    // Firing guard for `fired`: accumulated active time in [earliest, latest].
    const auto& interval = net.transition(TransitionId{fired}).time_interval;
    const int earliest = interval.effective_earliest();
    const int latest = interval.effective_latest();
    SparseRow fire_row;
    fire_row.cols = active_steps[fired];
    fire_row.coeffs.assign(fire_row.cols.size(), 1.0);
    fire_row.lower = static_cast<double>(std::max(0, earliest));
    if (latest != kInfTime) {
      fire_row.upper = static_cast<double>(latest);
    }
    base.rows.push_back(std::move(fire_row));

    // Fire transition and update clock persistence.
    const petri::Marking next_marking = net.fire(marking, TransitionId{fired});
    active_steps[fired].clear();
    for (std::size_t t = 0; t < n_trans; ++t) {
      if (t == fired) {
        continue;
      }
      if (!net.is_enabled(next_marking, TransitionId{t})) {
        active_steps[t].clear();
      }
    }
    marking = next_marking;
  }

  // Objective: sum of step durations in the response window.
  const std::size_t obj_start = release_step.has_value() ? (*release_step + 1) : 0;
  const std::size_t obj_end = completion_step.has_value() ? (*completion_step + 1) : steps;
  base.obj.assign(steps, 0.0);
  for (std::size_t s = obj_start; s < obj_end; ++s) {
    base.obj[s] = 1.0;
  }

  base.maximize = false;
  const SolveResult min_sol = solve_linear_program(base);
  if (!min_sol.optimal) {
    return result;
  }
  result.feasible = true;
  result.min_response = min_sol.objective;

  base.maximize = true;
  const SolveResult max_sol = solve_linear_program(base);
  if (max_sol.optimal) {
    result.max_response = max_sol.objective;
    result.step_durations = max_sol.primal;
  } else {
    result.unbounded = max_sol.unbounded;
    result.max_response = std::numeric_limits<double>::infinity();
    result.step_durations = min_sol.primal;
  }
  return result;
}

PathTimingResult solve_scg_window_lp(
    const petri::Net& net, const engine::ZoneGraph& graph, const lower::LoweringTrace* trace,
    std::size_t start_compact_id, const std::vector<ScgPathStep>& steps,
    std::size_t window_start, const std::vector<double>& step_weights,
    bool solve_min, bool solve_max) {
  PathTimingResult result;
  const std::size_t n_steps = steps.size();
  if (n_steps == 0) {
    result.feasible = true;
    return result;
  }
  if (!step_weights.empty() && step_weights.size() != n_steps) {
    return result;
  }

  // Build compact_id -> vertex index map once per call (usually small; graph.num_vertices() <= 1e5).
  std::vector<engine::SCVertex> compact_to_vertex(graph.num_vertices(), 0);
  for (std::size_t v = 0; v < graph.num_vertices(); ++v) {
    const std::size_t cid = graph.compact_vertex(v).id;
    if (cid < compact_to_vertex.size()) {
      compact_to_vertex[cid] = static_cast<engine::SCVertex>(v);
    }
  }
  if (start_compact_id >= compact_to_vertex.size()) {
    return result;
  }

  const engine::StateClass start_state = graph.vertex(compact_to_vertex[start_compact_id]);
  const std::size_t n_clocks = start_state.clock_vars.size();
  const std::size_t init_clock_vars = n_clocks > 1 ? (n_clocks - 1) : 0;
  const std::size_t total_vars = n_steps + init_clock_vars;

  LinearProgram base;
  base.num_vars = total_vars;
  base.col_lower.assign(total_vars, 0.0);
  base.col_upper.assign(total_vars, std::numeric_limits<double>::infinity());

  // Constrain initial clock variables c_1, ..., c_{K-1} by start_state.zone.
  for (std::size_t idx = 1; idx < n_clocks; ++idx) {
    const int col = static_cast<int>(n_steps + idx - 1);
    const auto& cv = start_state.clock_vars[idx];
    if (cv.kind == engine::ClockKind::Laxity) {
      base.col_lower[static_cast<std::size_t>(col)] = -std::numeric_limits<double>::infinity();
    }
    const int low_raw = start_state.zone.get_constraint(0, idx);
    if (low_raw != engine::INF_TIME) {
      const double lb = static_cast<double>(-low_raw);
      base.col_lower[static_cast<std::size_t>(col)] =
          std::max(base.col_lower[static_cast<std::size_t>(col)], lb);
    }
    const int high_raw = start_state.zone.get_constraint(idx, 0);
    if (high_raw != engine::INF_TIME) {
      base.col_upper[static_cast<std::size_t>(col)] = static_cast<double>(high_raw);
    }
  }
  for (std::size_t i = 1; i < n_clocks; ++i) {
    for (std::size_t j = 1; j < n_clocks; ++j) {
      if (i == j) {
        continue;
      }
      const int diff = start_state.zone.get_constraint(i, j);
      if (diff == engine::INF_TIME) {
        continue;
      }
      SparseRow diff_row;
      diff_row.cols = {static_cast<int>(n_steps + i - 1), static_cast<int>(n_steps + j - 1)};
      diff_row.coeffs = {1.0, -1.0};
      diff_row.upper = static_cast<double>(diff);
      base.rows.push_back(std::move(diff_row));
    }
  }

  const std::size_t n_trans = net.num_transitions();
  std::vector<ClockExpr> exec_expr(n_trans);
  for (std::size_t t = 0; t < n_trans; ++t) {
    const int cidx = start_state.exec_index(t);
    if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks) {
      exec_expr[t].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
      exec_expr[t].active_expr = true;
    } else if (contains_sorted(start_state.struct_enabled, t)) {
      exec_expr[t].active_expr = true;
    }
  }

  // Optional dynamic job-clock tracking for EDF / LLF cores.
  const std::size_t n_tasks = trace != nullptr ? trace->tasks.size() : 0;
  std::vector<int> task_of_trans(n_trans, -1);
  bool has_edf = false;
  bool has_llf = false;
  if (trace != nullptr) {
    for (std::size_t ti = 0; ti < n_tasks; ++ti) {
      const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
      if (cp == tdg::SchedulePolicy::Edf) {
        has_edf = true;
      } else if (cp == tdg::SchedulePolicy::Llf) {
        has_llf = true;
      }
      for (const TransitionId tid : trace->tasks[ti].all_transitions) {
        if (tid.index() < n_trans) {
          task_of_trans[tid.index()] = static_cast<int>(ti);
        }
      }
    }
  }
  std::vector<ClockExpr> job_expr(n_tasks);
  if (has_edf || has_llf) {
    for (std::size_t ti = 0; ti < n_tasks; ++ti) {
      const int cidx = has_llf ? start_state.laxity_index(ti) : start_state.release_index(ti);
      if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks) {
        job_expr[ti].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
        job_expr[ti].active_expr = true;
      } else if (task_is_in_flight_marking(trace->tasks[ti], start_state.marking)) {
        job_expr[ti].active_expr = true;
        if (has_llf) {
          job_expr[ti].init_const =
              static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
        }
      }
    }
  }

  for (std::size_t step = 0; step < n_steps; ++step) {
    const ScgPathStep& st = steps[step];
    if (st.source_compact_id >= compact_to_vertex.size() ||
        st.target_compact_id >= compact_to_vertex.size() || st.transition_id >= n_trans) {
      return result;
    }
    const auto& src_disc = graph.discrete(compact_to_vertex[st.source_compact_id]);
    const auto& dst_disc = graph.discrete(compact_to_vertex[st.target_compact_id]);
    const std::size_t fired = st.transition_id;
    const int step_col = static_cast<int>(step);

    // Dynamic scheduler branch guards before time elapse / firing.
    if (has_edf || has_llf) {
      std::unordered_map<int, std::size_t> winner_task_on_core;
      std::unordered_map<int, std::vector<std::size_t>> in_flight_on_core;
      for (const std::size_t active_t : src_disc.priority_enabled) {
        const int ti = task_of_trans[active_t];
        if (ti >= 0) {
          winner_task_on_core[trace->tasks[static_cast<std::size_t>(ti)].core] =
              static_cast<std::size_t>(ti);
        }
      }
      for (std::size_t ti = 0; ti < n_tasks; ++ti) {
        if (task_is_in_flight_marking(trace->tasks[ti], src_disc.marking)) {
          in_flight_on_core[trace->tasks[ti].core].push_back(ti);
        }
      }
      for (const auto& [core, winner_ti] : winner_task_on_core) {
        const tdg::SchedulePolicy cp = trace->policy_for_core(core);
        if (cp != tdg::SchedulePolicy::Edf && cp != tdg::SchedulePolicy::Llf) {
          continue;
        }
        const auto it = in_flight_on_core.find(core);
        if (it == in_flight_on_core.end()) {
          continue;
        }
        for (const std::size_t other_ti : it->second) {
          if (other_ti == winner_ti) {
            continue;
          }
          if (cp == tdg::SchedulePolicy::Edf) {
            const double bound = static_cast<double>(trace->tasks[other_ti].deadline -
                                                     trace->tasks[winner_ti].deadline);
            add_diff_row(base, job_expr[other_ti], job_expr[winner_ti], bound);
          } else {
            // LLF: l_other - l_winner <= 0 (winner has >= chi).
            add_diff_row(base, job_expr[other_ti], job_expr[winner_ti], 0.0);
          }
        }
      }
    }

    // Advance active execution clocks during step.
    for (const std::size_t act_t : src_disc.priority_enabled) {
      exec_expr[act_t].step_cols.push_back(step_col);
      exec_expr[act_t].active_expr = true;
    }

    // Advance job clocks (EDF release clocks advance unconditionally; LLF laxity
    // clocks advance only when the task is NOT executing on its core).
    if (has_edf || has_llf) {
      std::vector<bool> executing_task(n_tasks, false);
      if (has_llf) {
        for (const std::size_t act_t : src_disc.priority_enabled) {
          const int ti = task_of_trans[act_t];
          if (ti >= 0) {
            executing_task[static_cast<std::size_t>(ti)] = true;
          }
        }
      }
      for (std::size_t ti = 0; ti < n_tasks; ++ti) {
        if (!job_expr[ti].active_expr) {
          continue;
        }
        const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
        if (cp == tdg::SchedulePolicy::Edf || (cp == tdg::SchedulePolicy::Llf && !executing_task[ti])) {
          job_expr[ti].step_cols.push_back(step_col);
        }
      }
    }

    // Strong time urgency: active transitions != fired cannot exceed latest bound.
    for (const std::size_t act_t : src_disc.priority_enabled) {
      if (act_t == fired) {
        continue;
      }
      const int up = net.transition(TransitionId{act_t}).time_interval.effective_latest();
      if (up != kInfTime) {
        SparseRow cap_row;
        append_clock_expr(exec_expr[act_t], cap_row, 1.0);
        if (!cap_row.cols.empty()) {
          cap_row.upper = static_cast<double>(up);
          base.rows.push_back(std::move(cap_row));
        }
      }
    }

    // Firing guard for `fired`.
    const auto& interval = net.transition(TransitionId{fired}).time_interval;
    const int earliest = interval.effective_earliest();
    const int latest = interval.effective_latest();
    SparseRow fire_row;
    append_clock_expr(exec_expr[fired], fire_row, 1.0);
    if (!fire_row.cols.empty()) {
      fire_row.lower = static_cast<double>(std::max(0, earliest));
      if (latest != kInfTime) {
        fire_row.upper = static_cast<double>(latest);
      }
      base.rows.push_back(std::move(fire_row));
    } else if (earliest > 0) {
      return result;
    }

    // Update clock expressions across the firing transition into dst_disc.
    exec_expr[fired] = ClockExpr{};
    if (contains_sorted(dst_disc.struct_enabled, fired)) {
      exec_expr[fired].active_expr = true;
    }
    for (std::size_t u = 0; u < n_trans; ++u) {
      if (u == fired) {
        continue;
      }
      if (!contains_sorted(dst_disc.struct_enabled, u)) {
        exec_expr[u] = ClockExpr{};
        continue;
      }
      bool reset_restart = false;
      if (trace != nullptr && net.transition(TransitionId{u}).suspendable &&
          !contains_sorted(dst_disc.priority_enabled, u)) {
        const tdg::SchedulePolicy eff_pol = trace->policy_for_core(net.transition(TransitionId{u}).core);
        if (eff_pol == tdg::SchedulePolicy::FixedRestart) {
          reset_restart = true;
        }
      }
      if (reset_restart) {
        exec_expr[u] = ClockExpr{};
        exec_expr[u].active_expr = true;
      }
    }

    if (has_edf || has_llf) {
      for (std::size_t ti = 0; ti < n_tasks; ++ti) {
        const bool was_in = task_is_in_flight_marking(trace->tasks[ti], src_disc.marking);
        const bool now_in = task_is_in_flight_marking(trace->tasks[ti], dst_disc.marking);
        if (!now_in) {
          job_expr[ti] = ClockExpr{};
        } else if (!was_in ||
                   (trace->tasks[ti].periodic_transition.has_value() &&
                    trace->tasks[ti].periodic_transition->index() == fired)) {
          job_expr[ti] = ClockExpr{};
          job_expr[ti].active_expr = true;
          if (has_llf) {
            job_expr[ti].init_const =
                static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
          }
        }
      }
    }
  }

  base.obj.assign(total_vars, 0.0);
  if (!step_weights.empty()) {
    for (std::size_t s = 0; s < n_steps; ++s) {
      base.obj[s] = step_weights[s];
    }
  } else {
    for (std::size_t s = window_start; s < n_steps; ++s) {
      base.obj[s] = 1.0;
    }
  }

  if (solve_min) {
    base.maximize = false;
    const SolveResult min_sol = solve_linear_program(base);
    if (!min_sol.optimal) {
      return result;
    }
    result.feasible = true;
    result.min_response = min_sol.objective;
    result.step_durations.assign(min_sol.primal.begin(), min_sol.primal.begin() + n_steps);
  }
  if (solve_max) {
    base.maximize = true;
    const SolveResult max_sol = solve_linear_program(base);
    if (max_sol.optimal) {
      result.feasible = true;
      result.max_response = max_sol.objective;
      result.step_durations.assign(max_sol.primal.begin(), max_sol.primal.begin() + n_steps);
    } else if (max_sol.unbounded) {
      if (!solve_min) {
        base.maximize = false;
        const SolveResult min_sol = solve_linear_program(base);
        if (!min_sol.optimal) {
          return result;
        }
        result.min_response = min_sol.objective;
      }
      result.feasible = true;
      result.unbounded = true;
      result.max_response = std::numeric_limits<double>::infinity();
    } else {
      result.feasible = false;
    }
  }
  return result;
}

}  // namespace ptpn::verify
