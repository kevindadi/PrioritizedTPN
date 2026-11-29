#include "analysis/lp/path_witness_lp.h"

#include <algorithm>
#include <limits>
#include <unordered_map>

#include "analysis/lp/lp_solver.h"

namespace lp {

namespace {

constexpr int kInfTime = std::numeric_limits<int>::max();

}  // namespace

PathTimingResult verify_path_timing_lp(const petri::PTPN& net,
                                       const std::vector<size_t>& firing_sequence,
                                       std::optional<size_t> release_step,
                                       std::optional<size_t> completion_step) {
  PathTimingResult result;
  const size_t steps = firing_sequence.size();
  if (steps == 0) {
    result.feasible = true;
    return result;
  }
  if (release_step.has_value() && completion_step.has_value() &&
      (*completion_step >= steps || *release_step > *completion_step)) {
    return result;
  }

  const size_t n_trans = net.num_transitions();
  petri::Marking marking = net.get_marking();
  std::vector<std::vector<int>> active_steps(n_trans);

  LinearProgram base;
  base.num_vars = steps;
  base.col_lower.assign(steps, 0.0);
  base.col_upper.assign(steps, std::numeric_limits<double>::infinity());

  for (size_t step = 0; step < steps; ++step) {
    const size_t fired = firing_sequence[step];
    if (fired >= n_trans || !petri::PTPN::is_enabled(marking, net, petri::TransitionId{fired})) {
      return result;  // structurally infeasible sequence
    }

    // Collect structurally enabled transitions and highest priority per core.
    std::vector<size_t> enabled;
    std::unordered_map<int, int> max_prio_on_core;
    for (size_t t = 0; t < n_trans; ++t) {
      if (!petri::PTPN::is_enabled(marking, net, petri::TransitionId{t})) {
        continue;
      }
      enabled.push_back(t);
      const auto& tr = net.get_transition(petri::TransitionId{t});
      auto it = max_prio_on_core.find(tr.core);
      if (it == max_prio_on_core.end() || tr.priority > it->second) {
        max_prio_on_core[tr.core] = tr.priority;
      }
    }

    const int fired_core = net.get_transition(petri::TransitionId{fired}).core;
    const int fired_prio = net.get_transition(petri::TransitionId{fired}).priority;
    if (fired_prio < max_prio_on_core[fired_core]) {
      return result;  // blocked by strictly higher-priority transition on its core
    }

    // Determine active transitions during `step`: one top-priority transition per
    // core (on `fired_core`, the fired transition itself holds the core).
    std::unordered_map<int, size_t> winner_on_core;
    winner_on_core[fired_core] = fired;
    for (size_t t : enabled) {
      const auto& tr = net.get_transition(petri::TransitionId{t});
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
      const int up = net.get_transition(petri::TransitionId{active_t}).time_interval.effective_latest();
      if (up != kInfTime && active_t != fired) {
        SparseRow cap_row;
        cap_row.cols = active_steps[active_t];
        cap_row.coeffs.assign(cap_row.cols.size(), 1.0);
        cap_row.upper = static_cast<double>(up);
        base.rows.push_back(std::move(cap_row));
      }
    }

    // Firing guard for `fired`: accumulated active time in [earliest, latest].
    const auto& interval = net.get_transition(petri::TransitionId{fired}).time_interval;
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
    const petri::Marking next_marking =
        petri::PTPN::fire(marking, net, petri::TransitionId{fired});
    active_steps[fired].clear();
    for (size_t t = 0; t < n_trans; ++t) {
      if (t == fired) {
        continue;
      }
      if (!petri::PTPN::is_enabled(next_marking, net, petri::TransitionId{t})) {
        active_steps[t].clear();
      }
    }
    marking = next_marking;
  }

  // Objective: sum of step durations in the response window.
  const size_t obj_start = release_step.has_value() ? (*release_step + 1) : 0;
  const size_t obj_end = completion_step.has_value() ? (*completion_step + 1) : steps;
  base.obj.assign(steps, 0.0);
  for (size_t s = obj_start; s < obj_end; ++s) {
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

}  // namespace lp
