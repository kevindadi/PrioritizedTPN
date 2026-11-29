#include "analysis/allocation/allocation_pruner.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "analysis/lp/lp_solver.h"

namespace allocation::pruner {

namespace {

constexpr double kCapacityEpsilon = 1e-9;

}  // namespace

CapacityCheckResult check_capacity_lower_bound(const tdg::TDG& graph,
                                               const std::vector<TaskAllocationSpec>& specs,
                                               const std::vector<int>& cores,
                                               size_t real_cores) {
  (void)graph;
  CapacityCheckResult out;
  if (real_cores == 0 || specs.size() != cores.size()) {
    return out;
  }

  std::vector<double> min_util_by_core(real_cores, 0.0);
  std::vector<double> max_util_by_core(real_cores, 0.0);
  std::vector<long long> load_by_core(real_cores, 0);

  for (size_t i = 0; i < specs.size(); ++i) {
    const int c = cores[i];
    if (c < 0 || static_cast<size_t>(c) >= real_cores) {
      continue;
    }
    const size_t cu = static_cast<size_t>(c);
    load_by_core[cu] += specs[i].wcet_upper;
    if (specs[i].period > 0) {
      const double p = static_cast<double>(specs[i].period);
      max_util_by_core[cu] += static_cast<double>(specs[i].wcet_upper) / p;
      const int eff_deadline = specs[i].deadline > 0 ? specs[i].deadline : specs[i].period;
      if (eff_deadline <= specs[i].period) {
        min_util_by_core[cu] += static_cast<double>(specs[i].bcet_lower) / p;
      }
    }
  }

  for (size_t c = 0; c < real_cores; ++c) {
    out.max_utilization = std::max(out.max_utilization, max_util_by_core[c]);
    out.max_core_load = std::max(out.max_core_load, load_by_core[c]);
    if (min_util_by_core[c] > 1.0 + kCapacityEpsilon) {
      out.prunable = true;
    }
  }
  return out;
}

std::optional<std::vector<int>> compute_milp_seed_assignment(
    const std::vector<TaskAllocationSpec>& specs, size_t real_cores, bool minimize_utilization) {
  if (specs.empty() || real_cores == 0) {
    return std::nullopt;
  }

  // Binary variable x_{i,k} for each (task i, allowed core domain[k]), plus one
  // continuous minimax objective variable z.
  std::vector<std::vector<int>> var_of(specs.size());
  size_t next_col = 0;
  for (size_t i = 0; i < specs.size(); ++i) {
    if (specs[i].domain.empty()) {
      return std::nullopt;
    }
    var_of[i].resize(specs[i].domain.size(), -1);
    for (size_t k = 0; k < specs[i].domain.size(); ++k) {
      var_of[i][k] = static_cast<int>(next_col++);
    }
  }
  const int z_col = static_cast<int>(next_col++);

  lp::LinearProgram milp;
  milp.num_vars = next_col;
  milp.maximize = false;
  milp.obj.assign(next_col, 0.0);
  milp.obj[static_cast<size_t>(z_col)] = 1.0;

  milp.col_lower.assign(next_col, 0.0);
  milp.col_upper.assign(next_col, 1.0);
  milp.col_upper[static_cast<size_t>(z_col)] = std::numeric_limits<double>::infinity();

  milp.is_integer.assign(next_col, true);
  milp.is_integer[static_cast<size_t>(z_col)] = false;

  // 1. Assignment constraints: sum_k x_{i,k} == 1 for each task i.
  for (size_t i = 0; i < specs.size(); ++i) {
    lp::SparseRow row;
    row.cols = var_of[i];
    row.coeffs.assign(row.cols.size(), 1.0);
    row.lower = 1.0;
    row.upper = 1.0;
    milp.rows.push_back(std::move(row));
  }

  // 2. Minimax objective rows on each core: sum_{i} weight_i * x_{i,c} - z <= 0.
  for (size_t c = 0; c < real_cores; ++c) {
    lp::SparseRow load_row;
    lp::SparseRow util_cap_row;
    for (size_t i = 0; i < specs.size(); ++i) {
      for (size_t k = 0; k < specs[i].domain.size(); ++k) {
        if (static_cast<size_t>(specs[i].domain[k]) != c) {
          continue;
        }
        const int col = var_of[i][k];
        const double weight = minimize_utilization && specs[i].period > 0
                                  ? static_cast<double>(specs[i].wcet_upper) / specs[i].period
                                  : static_cast<double>(specs[i].wcet_upper);
        load_row.cols.push_back(col);
        load_row.coeffs.push_back(weight);

        if (specs[i].period > 0) {
          const int eff_deadline = specs[i].deadline > 0 ? specs[i].deadline : specs[i].period;
          if (eff_deadline <= specs[i].period) {
            util_cap_row.cols.push_back(col);
            util_cap_row.coeffs.push_back(static_cast<double>(specs[i].bcet_lower) /
                                          specs[i].period);
          }
        }
      }
    }
    if (!load_row.cols.empty()) {
      load_row.cols.push_back(z_col);
      load_row.coeffs.push_back(-1.0);
      load_row.upper = 0.0;
      milp.rows.push_back(std::move(load_row));
    }
    if (!util_cap_row.cols.empty()) {
      util_cap_row.upper = 1.0 + kCapacityEpsilon;
      milp.rows.push_back(std::move(util_cap_row));
    }
  }

  const lp::SolveResult sol = lp::solve_linear_program(milp);
  if (!sol.optimal || sol.primal.size() < next_col) {
    return std::nullopt;
  }

  std::vector<int> assignment(specs.size(), 0);
  for (size_t i = 0; i < specs.size(); ++i) {
    size_t best_k = 0;
    double best_val = -1.0;
    for (size_t k = 0; k < specs[i].domain.size(); ++k) {
      const double v = sol.primal[static_cast<size_t>(var_of[i][k])];
      if (v > best_val) {
        best_val = v;
        best_k = k;
      }
    }
    assignment[i] = specs[i].domain[best_k];
  }
  return assignment;
}

}  // namespace allocation::pruner
