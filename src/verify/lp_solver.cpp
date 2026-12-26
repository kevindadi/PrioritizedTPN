/// @file lp_solver.cpp
/// @brief Implementation of the fail-closed HiGHS LP/MILP solver wrapper.
///
/// Reuses a silent, single-threaded `thread_local Highs` instance to avoid
/// per-query solver initialization overhead across path-LP verification.
/// Every non-conclusive HiGHS return status or model status is mapped strictly
/// to `SolveResult::solver_error = true` rather than being conflated with
/// `SolveResult::infeasible = true`.

#include "verify/lp_solver.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "Highs.h"

namespace ptpn::verify
{

namespace
{

/// Returns a thread-local silent single-threaded HiGHS instance.
Highs &thread_local_highs()
{
    thread_local Highs highs;
    thread_local bool initialized = false;
    if (!initialized)
    {
        highs.setOptionValue("output_flag", false);
        highs.setOptionValue("log_to_console", false);
        highs.setOptionValue("threads", 1);
        initialized = true;
    }
    return highs;
}

/// Converts a row-sparse `LinearProgram` into a HiGHS `HighsModel`.
HighsModel build_highs_model(const LinearProgram &program, bool maximize)
{
    HighsModel model;
    HighsLp &lp = model.lp_;
    lp.num_col_ = static_cast<HighsInt>(program.num_vars);
    lp.num_row_ = static_cast<HighsInt>(program.rows.size());
    lp.sense_ = maximize ? ObjSense::kMaximize : ObjSense::kMinimize;
    lp.offset_ = 0.0;

    lp.col_cost_.assign(program.num_vars, 0.0);
    for (std::size_t i = 0; i < program.obj.size() && i < program.num_vars; ++i)
    {
        lp.col_cost_[i] = program.obj[i];
    }

    lp.col_lower_.assign(program.num_vars, 0.0);
    lp.col_upper_.assign(program.num_vars, kHighsInf);
    for (std::size_t i = 0; i < program.num_vars; ++i)
    {
        if (i < program.col_lower.size())
        {
            const double lb = program.col_lower[i];
            lp.col_lower_[i] = std::isfinite(lb) ? lb : (lb > 0.0 ? kHighsInf : -kHighsInf);
        }
        if (i < program.col_upper.size())
        {
            const double ub = program.col_upper[i];
            lp.col_upper_[i] = std::isfinite(ub) ? ub : (ub < 0.0 ? -kHighsInf : kHighsInf);
        }
    }

    if (!program.is_integer.empty())
    {
        lp.integrality_.assign(program.num_vars, HighsVarType::kContinuous);
        for (std::size_t i = 0; i < program.num_vars && i < program.is_integer.size(); ++i)
        {
            if (program.is_integer[i])
            {
                lp.integrality_[i] = HighsVarType::kInteger;
            }
        }
    }

    lp.row_lower_.reserve(program.rows.size());
    lp.row_upper_.reserve(program.rows.size());
    lp.a_matrix_.format_ = MatrixFormat::kRowwise;
    lp.a_matrix_.num_col_ = lp.num_col_;
    lp.a_matrix_.num_row_ = lp.num_row_;
    lp.a_matrix_.start_.clear();
    lp.a_matrix_.start_.reserve(program.rows.size() + 1);
    lp.a_matrix_.start_.push_back(0);
    std::size_t nnz = 0;
    for (const SparseRow &row : program.rows)
    {
        nnz += std::min(row.cols.size(), row.coeffs.size());
    }
    lp.a_matrix_.index_.reserve(nnz);
    lp.a_matrix_.value_.reserve(nnz);
    for (const SparseRow &row : program.rows)
    {
        lp.row_lower_.push_back(std::isfinite(row.lower) ? row.lower : (row.lower > 0.0 ? kHighsInf : -kHighsInf));
        lp.row_upper_.push_back(std::isfinite(row.upper) ? row.upper : (row.upper < 0.0 ? -kHighsInf : kHighsInf));
        const std::size_t len = std::min(row.cols.size(), row.coeffs.size());
        for (std::size_t k = 0; k < len; ++k)
        {
            lp.a_matrix_.index_.push_back(static_cast<HighsInt>(row.cols[k]));
            lp.a_matrix_.value_.push_back(row.coeffs[k]);
        }
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
    }
    return model;
}

/// Runs the loaded HiGHS model and maps the result strictly into `{optimal, infeasible, unbounded, solver_error}`.
SolveResult run_and_extract(Highs &highs)
{
    SolveResult out;
    const HighsStatus run_status = highs.run();
    if (run_status != HighsStatus::kOk && run_status != HighsStatus::kWarning)
    {
        out.solver_error = true;
        return out;
    }

    HighsModelStatus status = highs.getModelStatus();
    if (status == HighsModelStatus::kUnboundedOrInfeasible)
    {
        // Presolve could not separate unbounded vs infeasible; re-solve with presolve disabled
        // so an infeasible LP is never mistaken for an unbounded one (nor vice versa).
        highs.setOptionValue("presolve", "off");
        const HighsStatus retry = highs.run();
        highs.setOptionValue("presolve", "choose");
        if (retry != HighsStatus::kOk && retry != HighsStatus::kWarning)
        {
            out.solver_error = true;
            return out;
        }
        status = highs.getModelStatus();
    }

    if (status == HighsModelStatus::kOptimal)
    {
        const double obj_val = highs.getInfo().objective_function_value;
        if (!std::isfinite(obj_val))
        {
            out.solver_error = true;
            return out;
        }
        out.optimal = true;
        out.objective = obj_val;
        out.primal = highs.getSolution().col_value;
    }
    else if (status == HighsModelStatus::kInfeasible)
    {
        out.infeasible = true;
    }
    else if (status == HighsModelStatus::kUnbounded)
    {
        out.unbounded = true;
    }
    else
    {
        // Any other status (kTimeLimit, kIterationLimit, kSolveError, kModelError,
        // kUnknown, unresolved kUnboundedOrInfeasible, etc.) is non-conclusive and
        // must fail closed rather than being misinterpreted as proven infeasibility.
        out.solver_error = true;
    }
    return out;
}

/// Evaluates row feasibility directly when `program.num_vars == 0` (`0 in [lower, upper]`).
bool zero_var_rows_feasible(const LinearProgram &program) noexcept
{
    for (const SparseRow &row : program.rows)
    {
        if (row.lower > 1e-9 || row.upper < -1e-9)
        {
            return false;
        }
    }
    return true;
}

} // namespace

SolveResult solve_linear_program(const LinearProgram &program)
{
    SolveResult out;
    if (program.num_vars == 0)
    {
        if (zero_var_rows_feasible(program))
        {
            out.optimal = true;
        }
        else
        {
            out.infeasible = true;
        }
        return out;
    }

    Highs &highs = thread_local_highs();
    highs.clearModel();
    HighsModel model = build_highs_model(program, program.maximize);
    const HighsStatus pass_status = highs.passModel(std::move(model));
    if (pass_status != HighsStatus::kOk && pass_status != HighsStatus::kWarning)
    {
        out.solver_error = true;
        return out;
    }
    return run_and_extract(highs);
}

std::pair<SolveResult, SolveResult> solve_linear_program_min_max(const LinearProgram &program)
{
    SolveResult min_out;
    SolveResult max_out;
    if (program.num_vars == 0)
    {
        if (zero_var_rows_feasible(program))
        {
            min_out.optimal = true;
            max_out.optimal = true;
        }
        else
        {
            min_out.infeasible = true;
            max_out.infeasible = true;
        }
        return {min_out, max_out};
    }

    Highs &highs = thread_local_highs();
    highs.clearModel();
    HighsModel model = build_highs_model(program, /*maximize=*/false);
    const HighsStatus pass_status = highs.passModel(std::move(model));
    if (pass_status != HighsStatus::kOk && pass_status != HighsStatus::kWarning)
    {
        min_out.solver_error = true;
        max_out.solver_error = true;
        return {min_out, max_out};
    }

    min_out = run_and_extract(highs);
    if (!min_out.optimal && !min_out.unbounded)
    {
        // Propagates either proven `infeasible` or `solver_error` consistently to both outputs.
        return {min_out, min_out};
    }

    if (min_out.unbounded)
    {
        highs.clearModel();
        HighsModel max_model = build_highs_model(program, /*maximize=*/true);
        const HighsStatus max_pass = highs.passModel(std::move(max_model));
        if (max_pass != HighsStatus::kOk && max_pass != HighsStatus::kWarning)
        {
            max_out.solver_error = true;
            return {min_out, max_out};
        }
        max_out = run_and_extract(highs);
        return {min_out, max_out};
    }

    if (highs.changeObjectiveSense(ObjSense::kMaximize) != HighsStatus::kOk)
    {
        max_out.solver_error = true;
        return {min_out, max_out};
    }
    max_out = run_and_extract(highs);
    return {min_out, max_out};
}

} // namespace ptpn::verify
