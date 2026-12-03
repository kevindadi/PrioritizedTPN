#include "verify/lp_solver.h"

#include <cmath>
#include <stdexcept>

#include "Highs.h"

namespace ptpn::verify
{

SolveResult solve_linear_program(const LinearProgram &program)
{
    SolveResult out;
    if (program.num_vars == 0)
    {
        out.optimal = true;
        return out;
    }

    HighsModel model;
    HighsLp &lp = model.lp_;
    lp.num_col_ = static_cast<HighsInt>(program.num_vars);
    lp.num_row_ = static_cast<HighsInt>(program.rows.size());
    lp.sense_ = program.maximize ? ObjSense::kMaximize : ObjSense::kMinimize;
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
            lp.col_lower_[i] = std::isfinite(lb) ? lb : -kHighsInf;
        }
        if (i < program.col_upper.size())
        {
            const double ub = program.col_upper[i];
            lp.col_upper_[i] = std::isfinite(ub) ? ub : kHighsInf;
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
    for (const SparseRow &row : program.rows)
    {
        lp.row_lower_.push_back(std::isfinite(row.lower) ? row.lower : -kHighsInf);
        lp.row_upper_.push_back(std::isfinite(row.upper) ? row.upper : kHighsInf);
        for (std::size_t k = 0; k < row.cols.size() && k < row.coeffs.size(); ++k)
        {
            lp.a_matrix_.index_.push_back(static_cast<HighsInt>(row.cols[k]));
            lp.a_matrix_.value_.push_back(row.coeffs[k]);
        }
        lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
    }

    Highs highs;
    highs.setOptionValue("output_flag", false);
    highs.setOptionValue("log_to_console", false);
    highs.setOptionValue("threads", 1);

    const HighsStatus pass_status = highs.passModel(model);
    if (pass_status != HighsStatus::kOk && pass_status != HighsStatus::kWarning)
    {
        return out;
    }
    const HighsStatus run_status = highs.run();
    if (run_status != HighsStatus::kOk && run_status != HighsStatus::kWarning)
    {
        return out;
    }

    const HighsModelStatus status = highs.getModelStatus();
    if (status == HighsModelStatus::kOptimal)
    {
        out.optimal = true;
        out.objective = highs.getInfo().objective_function_value;
        const HighsSolution &sol = highs.getSolution();
        out.primal = sol.col_value;
    }
    else if (status == HighsModelStatus::kInfeasible)
    {
        out.infeasible = true;
    }
    else if (status == HighsModelStatus::kUnbounded || status == HighsModelStatus::kUnboundedOrInfeasible)
    {
        out.unbounded = true;
    }
    return out;
}

} // namespace ptpn::verify
