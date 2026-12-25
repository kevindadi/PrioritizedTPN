#ifndef PTPN_VERIFY_LP_SOLVER_H
#define PTPN_VERIFY_LP_SOLVER_H

#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

namespace ptpn::verify
{

/// One linear row constraint `lower <= sum(coeffs[k] * x[cols[k]]) <= upper`.
struct SparseRow
{
    std::vector<int> cols;
    std::vector<double> coeffs;
    double lower = -std::numeric_limits<double>::infinity();
    double upper = std::numeric_limits<double>::infinity();
};

/// Continuous LP or MILP formulation passed to HiGHS.
struct LinearProgram
{
    std::size_t num_vars = 0;
    bool maximize = false;
    std::vector<double> obj;
    std::vector<double> col_lower;
    std::vector<double> col_upper;
    std::vector<bool> is_integer; // empty => continuous LP
    std::vector<SparseRow> rows;
};

/// Solution status and primal vector returned by `solve_linear_program`.
struct SolveResult
{
    bool optimal = false;
    bool infeasible = false;
    bool unbounded = false;
    double objective = 0.0;
    std::vector<double> primal;
};

// Solves a continuous LP or MILP via the bundled HiGHS solver (silent mode).
SolveResult solve_linear_program(const LinearProgram &program);

// Solves both minimization and maximization of `program` on a single reused
// HiGHS model, warm-starting the second sense from the first optimal basis.
std::pair<SolveResult, SolveResult> solve_linear_program_min_max(const LinearProgram &program);

} // namespace ptpn::verify

#endif // PTPN_VERIFY_LP_SOLVER_H
