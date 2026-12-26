/// @file lp_solver.h
/// @brief Thin, fail-closed wrapper over the bundled HiGHS LP/MILP solver.
///
/// Formal status contract for `SolveResult`:
/// - Exactly one of `{optimal, infeasible, unbounded, solver_error}` is set to
///   `true` on return.
/// - Callers MUST distinguish proven `infeasible` (`HighsModelStatus::kInfeasible`)
///   from non-conclusive `solver_error` (`kTimeLimit`, `kIterationLimit`,
///   `kSolveError`, `kModelError`, `kUnknown`, unresolved `kUnboundedOrInfeasible`,
///   or API error codes) and fail closed whenever `solver_error == true`.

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
/// Callers must check `solver_error` before treating `!optimal` as proven infeasibility.
struct SolveResult
{
    bool optimal = false;      ///< Proven optimal finite solution (`primal` and `objective` populated).
    bool infeasible = false;   ///< Proven infeasible (`HighsModelStatus::kInfeasible`).
    bool unbounded = false;    ///< Proven unbounded (`HighsModelStatus::kUnbounded`).
    bool solver_error = false; ///< Non-conclusive status (time/iter limit, solve/model error, unresolved status).
    double objective = 0.0;
    std::vector<double> primal;
};

/// Solves a continuous LP or MILP via the bundled HiGHS solver (silent, single-threaded mode).
SolveResult solve_linear_program(const LinearProgram &program);

/// Solves both minimization and maximization of `program` on a single reused
/// HiGHS model, warm-starting the second sense from the first optimal basis.
/// Any non-conclusive solver failure propagates `solver_error = true`.
std::pair<SolveResult, SolveResult> solve_linear_program_min_max(const LinearProgram &program);

} // namespace ptpn::verify

#endif // PTPN_VERIFY_LP_SOLVER_H
