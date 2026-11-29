#ifndef ANALYSIS_LP_LP_SOLVER_H
#define ANALYSIS_LP_LP_SOLVER_H

#include <cstddef>
#include <limits>
#include <vector>

namespace lp {

struct SparseRow {
  std::vector<int> cols;
  std::vector<double> coeffs;
  double lower = -std::numeric_limits<double>::infinity();
  double upper = std::numeric_limits<double>::infinity();
};

struct LinearProgram {
  size_t num_vars = 0;
  bool maximize = false;
  std::vector<double> obj;
  std::vector<double> col_lower;
  std::vector<double> col_upper;
  std::vector<bool> is_integer;  // empty => continuous LP
  std::vector<SparseRow> rows;
};

struct SolveResult {
  bool optimal = false;
  bool infeasible = false;
  bool unbounded = false;
  double objective = 0.0;
  std::vector<double> primal;
};

// Solves a continuous LP or MILP via the bundled HiGHS solver (silent mode).
SolveResult solve_linear_program(const LinearProgram& program);

}  // namespace lp

#endif  // ANALYSIS_LP_LP_SOLVER_H
