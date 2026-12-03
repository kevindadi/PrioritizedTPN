#include "verify/path_witness_lp.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>

#include "common/ids.h"
#include "engine/state_class.h"
#include "verify/lp_solver.h"

namespace ptpn::verify
{

namespace
{

struct ClockExpr
{
    int init_col = -1;
    double init_const = 0.0;
    std::vector<int> step_cols;
    bool active_expr = false;
};

void append_clock_expr(const ClockExpr &expr, SparseRow &row, double sign = 1.0)
{
    if (expr.init_col >= 0)
    {
        row.cols.push_back(expr.init_col);
        row.coeffs.push_back(sign);
    }
    for (const int col : expr.step_cols)
    {
        row.cols.push_back(col);
        row.coeffs.push_back(sign);
    }
}

void add_diff_row(LinearProgram &lp, const ClockExpr &lhs, const ClockExpr &rhs, double upper_rhs)
{
    // lhs - rhs <= upper_rhs
    // Combine duplicate column coefficients cleanly for HiGHS.
    std::unordered_map<int, double> acc;
    if (lhs.init_col >= 0)
    {
        acc[lhs.init_col] += 1.0;
    }
    for (const int col : lhs.step_cols)
    {
        acc[col] += 1.0;
    }
    if (rhs.init_col >= 0)
    {
        acc[rhs.init_col] -= 1.0;
    }
    for (const int col : rhs.step_cols)
    {
        acc[col] -= 1.0;
    }
    const double rhs_const = upper_rhs - lhs.init_const + rhs.init_const;
    SparseRow row;
    row.cols.reserve(acc.size());
    row.coeffs.reserve(acc.size());
    for (const auto &[c, coeff] : acc)
    {
        if (coeff != 0.0)
        {
            row.cols.push_back(c);
            row.coeffs.push_back(coeff);
        }
    }
    if (row.cols.empty())
    {
        // Purely constant inequality: enforce via infeasible dummy if violated.
        if (0.0 > rhs_const + 1e-9)
        {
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

bool add_eq_row(LinearProgram &lp, const ClockExpr &lhs, const ClockExpr &rhs)
{
    // lhs - rhs == 0
    std::unordered_map<int, double> acc;
    if (lhs.init_col >= 0)
    {
        acc[lhs.init_col] += 1.0;
    }
    for (const int col : lhs.step_cols)
    {
        acc[col] += 1.0;
    }
    if (rhs.init_col >= 0)
    {
        acc[rhs.init_col] -= 1.0;
    }
    for (const int col : rhs.step_cols)
    {
        acc[col] -= 1.0;
    }
    const double rhs_const = rhs.init_const - lhs.init_const;
    SparseRow row;
    row.cols.reserve(acc.size());
    row.coeffs.reserve(acc.size());
    for (const auto &[c, coeff] : acc)
    {
        if (coeff != 0.0)
        {
            row.cols.push_back(c);
            row.coeffs.push_back(coeff);
        }
    }
    if (row.cols.empty())
    {
        return std::abs(rhs_const) <= 1e-9;
    }
    row.lower = rhs_const;
    row.upper = rhs_const;
    lp.rows.push_back(std::move(row));
    return true;
}

bool contains_sorted(const std::vector<std::size_t> &sorted, std::size_t val) noexcept
{
    return std::binary_search(sorted.begin(), sorted.end(), val);
}

bool is_task_release_transition(const lower::TaskTrace &task, std::size_t tid) noexcept
{
    if (task.periodic_transition.has_value() && task.periodic_transition->index() == tid)
    {
        return true;
    }
    for (const TransitionId rt : task.release_transitions)
    {
        if (rt.is_valid() && rt.index() == tid)
        {
            return true;
        }
    }
    return false;
}

bool task_is_in_flight_marking(const lower::TaskTrace &task, std::span<const int> marking)
{
    if (task.entry_places.size() > 1)
    {
        bool all_entries = true;
        for (const PlaceId ep : task.entry_places)
        {
            if (!ep.is_valid() || ep.index() >= marking.size() || marking[ep.index()] <= 0)
            {
                all_entries = false;
                break;
            }
        }
        if (all_entries)
        {
            return true;
        }
        for (const PlaceId ap : task.admitted_places)
        {
            if (ap.is_valid() && ap.index() < marking.size() && marking[ap.index()] > 0)
            {
                return true;
            }
        }
        return false;
    }
    for (const PlaceId p : task.in_flight_places)
    {
        if (p.is_valid() && p.index() < marking.size() && marking[p.index()] > 0)
        {
            return true;
        }
    }
    return false;
}

struct ScgPathLpContext
{
    bool valid = false;
    LinearProgram lp;
    std::vector<engine::SCVertex> compact_to_vertex;
    std::vector<ClockExpr> exec_expr;
    std::vector<ClockExpr> job_expr;
    std::vector<ClockExpr> anchor_exec_in;
    std::vector<ClockExpr> anchor_job_in;
    std::vector<bool> fired_in_cycle;
    std::size_t n_steps = 0;
    std::size_t n_trans = 0;
    std::size_t n_tasks = 0;
    bool has_edf = false;
    bool has_llf = false;
};

std::vector<engine::SCVertex> build_compact_to_vertex_map(const engine::ZoneGraph &graph)
{
    std::vector<engine::SCVertex> compact_to_vertex(graph.num_vertices(), 0);
    for (std::size_t v = 0; v < graph.num_vertices(); ++v)
    {
        const std::size_t cid = graph.compact_vertex(v).id;
        if (cid < compact_to_vertex.size())
        {
            compact_to_vertex[cid] = static_cast<engine::SCVertex>(v);
        }
    }
    return compact_to_vertex;
}

bool has_exact_point_clocks(const engine::StateClass &state)
{
    const std::size_t n_clocks = state.clock_vars.size();
    if (n_clocks > 1 && state.zone.size() < n_clocks)
    {
        return false;
    }
    for (std::size_t idx = 1; idx < n_clocks; ++idx)
    {
        const int low_raw = state.zone.get_constraint(0, idx);
        const int high_raw = state.zone.get_constraint(idx, 0);
        if (low_raw == engine::INF_TIME || high_raw == engine::INF_TIME || -low_raw != high_raw)
        {
            return false;
        }
    }
    return true;
}

ScgPathLpContext build_scg_path_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                   const lower::LoweringTrace *trace, std::size_t start_compact_id,
                                   const std::vector<ScgPathStep> &steps, std::optional<std::size_t> anchor_step)
{
    ScgPathLpContext ctx;
    ctx.compact_to_vertex = build_compact_to_vertex_map(graph);
    if (start_compact_id >= ctx.compact_to_vertex.size())
    {
        return ctx;
    }

    const std::size_t n_steps = steps.size();
    ctx.n_steps = n_steps;
    const engine::StateClass start_state = graph.vertex(ctx.compact_to_vertex[start_compact_id]);
    const std::size_t n_clocks = start_state.clock_vars.size();
    if (n_clocks > 1 && start_state.zone.size() < n_clocks)
    {
        return ctx;
    }
    const std::size_t init_clock_vars = n_clocks > 1 ? (n_clocks - 1) : 0;
    const std::size_t total_vars = n_steps + init_clock_vars;

    ctx.lp.num_vars = total_vars;
    ctx.lp.col_lower.assign(total_vars, 0.0);
    ctx.lp.col_upper.assign(total_vars, std::numeric_limits<double>::infinity());

    for (std::size_t idx = 1; idx < n_clocks; ++idx)
    {
        const int col = static_cast<int>(n_steps + idx - 1);
        const auto &cv = start_state.clock_vars[idx];
        if (cv.kind == engine::ClockKind::Laxity)
        {
            ctx.lp.col_lower[static_cast<std::size_t>(col)] = -std::numeric_limits<double>::infinity();
        }
        const int low_raw = start_state.zone.get_constraint(0, idx);
        if (low_raw != engine::INF_TIME)
        {
            const double lb = static_cast<double>(-low_raw);
            ctx.lp.col_lower[static_cast<std::size_t>(col)] =
                std::max(ctx.lp.col_lower[static_cast<std::size_t>(col)], lb);
        }
        const int high_raw = start_state.zone.get_constraint(idx, 0);
        if (high_raw != engine::INF_TIME)
        {
            ctx.lp.col_upper[static_cast<std::size_t>(col)] = static_cast<double>(high_raw);
        }
    }
    for (std::size_t i = 1; i < n_clocks; ++i)
    {
        for (std::size_t j = 1; j < n_clocks; ++j)
        {
            if (i == j)
            {
                continue;
            }
            const int diff = start_state.zone.get_constraint(i, j);
            if (diff == engine::INF_TIME)
            {
                continue;
            }
            SparseRow diff_row;
            diff_row.cols = {static_cast<int>(n_steps + i - 1), static_cast<int>(n_steps + j - 1)};
            diff_row.coeffs = {1.0, -1.0};
            diff_row.upper = static_cast<double>(diff);
            ctx.lp.rows.push_back(std::move(diff_row));
        }
    }

    ctx.n_trans = net.num_transitions();
    ctx.exec_expr.resize(ctx.n_trans);
    ctx.fired_in_cycle.assign(ctx.n_trans, false);
    for (std::size_t t = 0; t < ctx.n_trans; ++t)
    {
        const int cidx = start_state.exec_index(t);
        if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
        {
            ctx.exec_expr[t].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
            ctx.exec_expr[t].active_expr = true;
        }
        else if (contains_sorted(start_state.struct_enabled, t))
        {
            ctx.exec_expr[t].active_expr = true;
        }
    }

    ctx.n_tasks = trace != nullptr ? trace->tasks.size() : 0;
    std::vector<int> task_of_trans(ctx.n_trans, -1);
    if (trace != nullptr)
    {
        for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
        {
            const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
            if (cp == tdg::SchedulePolicy::Edf)
            {
                ctx.has_edf = true;
            }
            else if (cp == tdg::SchedulePolicy::Llf)
            {
                ctx.has_llf = true;
            }
            for (const TransitionId tid : trace->tasks[ti].all_transitions)
            {
                if (tid.index() < ctx.n_trans)
                {
                    task_of_trans[tid.index()] = static_cast<int>(ti);
                }
            }
        }
    }
    ctx.job_expr.resize(ctx.n_tasks);
    if (ctx.has_edf || ctx.has_llf)
    {
        for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
        {
            const int cidx = ctx.has_llf ? start_state.laxity_index(ti) : start_state.release_index(ti);
            if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
            {
                ctx.job_expr[ti].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
                ctx.job_expr[ti].active_expr = true;
            }
            else if (task_is_in_flight_marking(trace->tasks[ti], start_state.marking))
            {
                ctx.job_expr[ti].active_expr = true;
                if (ctx.has_llf)
                {
                    ctx.job_expr[ti].init_const =
                        static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
                }
            }
        }
    }

    std::vector<std::size_t> prev_priority_enabled;
    std::size_t prev_fired = static_cast<std::size_t>(-1);
    for (std::size_t step = 0; step < n_steps; ++step)
    {
        if (anchor_step.has_value() && step == *anchor_step)
        {
            ctx.anchor_exec_in = ctx.exec_expr;
            ctx.anchor_job_in = ctx.job_expr;
        }

        const ScgPathStep &st = steps[step];
        if (st.source_compact_id >= ctx.compact_to_vertex.size() ||
            st.target_compact_id >= ctx.compact_to_vertex.size() || st.transition_id >= ctx.n_trans)
        {
            return ctx;
        }
        const auto &src_disc = graph.discrete(ctx.compact_to_vertex[st.source_compact_id]);
        const auto &dst_disc = graph.discrete(ctx.compact_to_vertex[st.target_compact_id]);
        const std::size_t fired = st.transition_id;
        const int step_col = static_cast<int>(step);
        if (!contains_sorted(src_disc.priority_enabled, fired))
        {
            return ctx;
        }
        if (anchor_step.has_value() && step >= *anchor_step)
        {
            ctx.fired_in_cycle[fired] = true;
        }

        if (ctx.has_edf || ctx.has_llf)
        {
            std::unordered_map<int, std::pair<std::size_t, std::size_t>> winner_task_on_core;
            std::unordered_map<int, std::vector<std::size_t>> in_flight_on_core;
            for (const std::size_t active_t : src_disc.priority_enabled)
            {
                const int ti = task_of_trans[active_t];
                if (ti >= 0)
                {
                    winner_task_on_core[trace->tasks[static_cast<std::size_t>(ti)].core] = {
                        static_cast<std::size_t>(ti), active_t};
                }
            }
            for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
            {
                if (task_is_in_flight_marking(trace->tasks[ti], src_disc.marking))
                {
                    in_flight_on_core[trace->tasks[ti].core].push_back(ti);
                }
            }
            for (const auto &[core, winner_pair] : winner_task_on_core)
            {
                const std::size_t winner_ti = winner_pair.first;
                const std::size_t winner_trans = winner_pair.second;
                const tdg::SchedulePolicy cp = trace->policy_for_core(core);
                if (cp != tdg::SchedulePolicy::Edf && cp != tdg::SchedulePolicy::Llf)
                {
                    continue;
                }
                if (cp == tdg::SchedulePolicy::Edf && !net.transition(TransitionId{winner_trans}).suspendable)
                {
                    const bool continued_from_prev =
                        step > 0 && prev_fired != winner_trans && contains_sorted(prev_priority_enabled, winner_trans);
                    const int init_cidx = step == 0 ? start_state.exec_index(winner_trans) : -1;
                    const bool running_at_start =
                        step == 0 && ctx.exec_expr[winner_trans].init_col >= 0 && init_cidx > 0 &&
                        start_state.zone.get_constraint(0, static_cast<std::size_t>(init_cidx)) < 0;
                    if (continued_from_prev || running_at_start)
                    {
                        continue;
                    }
                }
                const auto it = in_flight_on_core.find(core);
                if (it == in_flight_on_core.end())
                {
                    continue;
                }
                for (const std::size_t other_ti : it->second)
                {
                    if (other_ti == winner_ti)
                    {
                        continue;
                    }
                    if (cp == tdg::SchedulePolicy::Edf)
                    {
                        const double bound =
                            static_cast<double>(trace->tasks[other_ti].deadline - trace->tasks[winner_ti].deadline);
                        add_diff_row(ctx.lp, ctx.job_expr[other_ti], ctx.job_expr[winner_ti], bound);
                    }
                    else
                    {
                        add_diff_row(ctx.lp, ctx.job_expr[other_ti], ctx.job_expr[winner_ti], 0.0);
                    }
                }
            }
        }

        for (const std::size_t act_t : src_disc.priority_enabled)
        {
            ctx.exec_expr[act_t].step_cols.push_back(step_col);
            ctx.exec_expr[act_t].active_expr = true;
        }

        if (ctx.has_edf || ctx.has_llf)
        {
            std::vector<bool> executing_task(ctx.n_tasks, false);
            if (ctx.has_llf)
            {
                for (const std::size_t act_t : src_disc.priority_enabled)
                {
                    const int ti = task_of_trans[act_t];
                    if (ti >= 0)
                    {
                        executing_task[static_cast<std::size_t>(ti)] = true;
                    }
                }
            }
            for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
            {
                if (!ctx.job_expr[ti].active_expr)
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
                if (cp == tdg::SchedulePolicy::Edf || (cp == tdg::SchedulePolicy::Llf && !executing_task[ti]))
                {
                    ctx.job_expr[ti].step_cols.push_back(step_col);
                }
            }
        }

        for (const std::size_t act_t : src_disc.priority_enabled)
        {
            if (act_t == fired)
            {
                continue;
            }
            const int up = net.transition(TransitionId{act_t}).time_interval.effective_latest();
            if (up != kInfTime)
            {
                SparseRow cap_row;
                append_clock_expr(ctx.exec_expr[act_t], cap_row, 1.0);
                if (!cap_row.cols.empty())
                {
                    cap_row.upper = static_cast<double>(up);
                    ctx.lp.rows.push_back(std::move(cap_row));
                }
            }
        }

        const auto &interval = net.transition(TransitionId{fired}).time_interval;
        const int earliest = interval.effective_earliest();
        const int latest = interval.effective_latest();
        SparseRow fire_row;
        append_clock_expr(ctx.exec_expr[fired], fire_row, 1.0);
        if (!fire_row.cols.empty())
        {
            fire_row.lower = static_cast<double>(std::max(0, earliest));
            if (latest != kInfTime)
            {
                fire_row.upper = static_cast<double>(latest);
            }
            ctx.lp.rows.push_back(std::move(fire_row));
        }
        else if (earliest > 0)
        {
            return ctx;
        }

        ctx.exec_expr[fired] = ClockExpr{};
        if (contains_sorted(dst_disc.struct_enabled, fired))
        {
            ctx.exec_expr[fired].active_expr = true;
        }
        for (std::size_t u = 0; u < ctx.n_trans; ++u)
        {
            if (u == fired)
            {
                continue;
            }
            if (!contains_sorted(dst_disc.struct_enabled, u))
            {
                ctx.exec_expr[u] = ClockExpr{};
                continue;
            }
            bool reset_restart = false;
            if (trace != nullptr && net.transition(TransitionId{u}).suspendable &&
                !contains_sorted(dst_disc.priority_enabled, u))
            {
                const tdg::SchedulePolicy eff_pol = trace->policy_for_core(net.transition(TransitionId{u}).core);
                if (eff_pol == tdg::SchedulePolicy::FixedRestart)
                {
                    reset_restart = true;
                }
            }
            if (reset_restart || !ctx.exec_expr[u].active_expr)
            {
                ctx.exec_expr[u] = ClockExpr{};
                ctx.exec_expr[u].active_expr = true;
            }
        }

        if (ctx.has_edf || ctx.has_llf)
        {
            for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
            {
                const bool was_in = task_is_in_flight_marking(trace->tasks[ti], src_disc.marking);
                const bool now_in = task_is_in_flight_marking(trace->tasks[ti], dst_disc.marking);
                if (!now_in)
                {
                    ctx.job_expr[ti] = ClockExpr{};
                }
                else if (!was_in || is_task_release_transition(trace->tasks[ti], fired))
                {
                    ctx.job_expr[ti] = ClockExpr{};
                    ctx.job_expr[ti].active_expr = true;
                    if (ctx.has_llf)
                    {
                        ctx.job_expr[ti].init_const =
                            static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
                    }
                }
            }
        }
        prev_priority_enabled = src_disc.priority_enabled;
        prev_fired = fired;
    }

    ctx.valid = true;
    return ctx;
}

bool steps_connected_from(std::size_t start_id, const std::vector<ScgPathStep> &steps, std::size_t end_id)
{
    std::size_t cur = start_id;
    for (const ScgPathStep &st : steps)
    {
        if (st.source_compact_id != cur)
        {
            return false;
        }
        cur = st.target_compact_id;
    }
    return cur == end_id;
}

} // namespace

PathTimingResult verify_path_timing_lp(const petri::Net &net, const std::vector<std::size_t> &firing_sequence,
                                       std::optional<std::size_t> release_step,
                                       std::optional<std::size_t> completion_step)
{
    PathTimingResult result;
    const std::size_t steps = firing_sequence.size();
    if (steps == 0)
    {
        result.feasible = true;
        return result;
    }
    if (release_step.has_value() && completion_step.has_value() &&
        (*completion_step >= steps || *release_step > *completion_step))
    {
        return result;
    }

    const std::size_t n_trans = net.num_transitions();
    petri::Marking marking = net.initial_marking();
    std::vector<std::vector<int>> active_steps(n_trans);

    LinearProgram base;
    base.num_vars = steps;
    base.col_lower.assign(steps, 0.0);
    base.col_upper.assign(steps, std::numeric_limits<double>::infinity());

    for (std::size_t step = 0; step < steps; ++step)
    {
        const std::size_t fired = firing_sequence[step];
        if (fired >= n_trans || !net.is_enabled(marking, TransitionId{fired}))
        {
            return result; // structurally infeasible sequence
        }

        // Collect structurally enabled transitions and highest priority per core.
        std::vector<std::size_t> enabled;
        std::unordered_map<int, int> max_prio_on_core;
        for (std::size_t t = 0; t < n_trans; ++t)
        {
            if (!net.is_enabled(marking, TransitionId{t}))
            {
                continue;
            }
            enabled.push_back(t);
            const auto &tr = net.transition(TransitionId{t});
            auto it = max_prio_on_core.find(tr.core);
            if (it == max_prio_on_core.end() || tr.priority > it->second)
            {
                max_prio_on_core[tr.core] = tr.priority;
            }
        }

        const int fired_core = net.transition(TransitionId{fired}).core;
        const int fired_prio = net.transition(TransitionId{fired}).priority;
        if (fired_prio < max_prio_on_core[fired_core])
        {
            return result; // blocked by strictly higher-priority transition on its core
        }

        // Determine active transitions during `step`: one top-priority transition per
        // core (on `fired_core`, the fired transition itself holds the core).
        std::unordered_map<int, std::size_t> winner_on_core;
        winner_on_core[fired_core] = fired;
        for (std::size_t t : enabled)
        {
            const auto &tr = net.transition(TransitionId{t});
            if (tr.core == fired_core || tr.priority != max_prio_on_core[tr.core])
            {
                continue;
            }
            if (winner_on_core.find(tr.core) == winner_on_core.end())
            {
                winner_on_core[tr.core] = t;
            }
        }

        for (const auto &[core, active_t] : winner_on_core)
        {
            (void)core;
            active_steps[active_t].push_back(static_cast<int>(step));
        }

        // Strong time semantics: no active transition can overshoot its static latest bound.
        for (const auto &[core, active_t] : winner_on_core)
        {
            (void)core;
            const int up = net.transition(TransitionId{active_t}).time_interval.effective_latest();
            if (up != kInfTime && active_t != fired)
            {
                SparseRow cap_row;
                cap_row.cols = active_steps[active_t];
                cap_row.coeffs.assign(cap_row.cols.size(), 1.0);
                cap_row.upper = static_cast<double>(up);
                base.rows.push_back(std::move(cap_row));
            }
        }

        // Firing guard for `fired`: accumulated active time in [earliest, latest].
        const auto &interval = net.transition(TransitionId{fired}).time_interval;
        const int earliest = interval.effective_earliest();
        const int latest = interval.effective_latest();
        SparseRow fire_row;
        fire_row.cols = active_steps[fired];
        fire_row.coeffs.assign(fire_row.cols.size(), 1.0);
        fire_row.lower = static_cast<double>(std::max(0, earliest));
        if (latest != kInfTime)
        {
            fire_row.upper = static_cast<double>(latest);
        }
        base.rows.push_back(std::move(fire_row));

        // Fire transition and update clock persistence.
        const petri::Marking next_marking = net.fire(marking, TransitionId{fired});
        active_steps[fired].clear();
        for (std::size_t t = 0; t < n_trans; ++t)
        {
            if (t == fired)
            {
                continue;
            }
            if (!net.is_enabled(next_marking, TransitionId{t}))
            {
                active_steps[t].clear();
            }
        }
        marking = next_marking;
    }

    // Objective: sum of step durations in the response window.
    const std::size_t obj_start = release_step.has_value() ? (*release_step + 1) : 0;
    const std::size_t obj_end = completion_step.has_value() ? (*completion_step + 1) : steps;
    base.obj.assign(steps, 0.0);
    for (std::size_t s = obj_start; s < obj_end; ++s)
    {
        base.obj[s] = 1.0;
    }

    base.maximize = false;
    const SolveResult min_sol = solve_linear_program(base);
    if (!min_sol.optimal)
    {
        return result;
    }
    result.feasible = true;
    result.min_response = min_sol.objective;

    base.maximize = true;
    const SolveResult max_sol = solve_linear_program(base);
    if (max_sol.optimal)
    {
        result.max_response = max_sol.objective;
        result.step_durations = max_sol.primal;
    }
    else
    {
        result.unbounded = max_sol.unbounded;
        result.max_response = std::numeric_limits<double>::infinity();
        result.step_durations = min_sol.primal;
    }
    return result;
}

PathTimingResult solve_scg_window_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                     const lower::LoweringTrace *trace, std::size_t start_compact_id,
                                     const std::vector<ScgPathStep> &steps, std::size_t window_start,
                                     const std::vector<double> &step_weights, bool solve_min, bool solve_max)
{
    PathTimingResult result;
    const std::size_t n_steps = steps.size();
    if (n_steps == 0)
    {
        result.feasible = true;
        return result;
    }
    if (!step_weights.empty() && step_weights.size() != n_steps)
    {
        return result;
    }

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, start_compact_id, steps, std::nullopt);
    if (!ctx.valid)
    {
        return result;
    }

    LinearProgram &base = ctx.lp;
    base.obj.assign(base.num_vars, 0.0);
    if (!step_weights.empty())
    {
        for (std::size_t s = 0; s < n_steps; ++s)
        {
            base.obj[s] = step_weights[s];
        }
    }
    else
    {
        for (std::size_t s = window_start; s < n_steps; ++s)
        {
            base.obj[s] = 1.0;
        }
    }

    if (solve_min)
    {
        base.maximize = false;
        const SolveResult min_sol = solve_linear_program(base);
        if (!min_sol.optimal)
        {
            return result;
        }
        result.feasible = true;
        result.min_response = min_sol.objective;
        result.step_durations.assign(min_sol.primal.begin(), min_sol.primal.begin() + n_steps);
    }
    if (solve_max)
    {
        base.maximize = true;
        const SolveResult max_sol = solve_linear_program(base);
        if (max_sol.optimal)
        {
            result.feasible = true;
            result.max_response = max_sol.objective;
            result.step_durations.assign(max_sol.primal.begin(), max_sol.primal.begin() + n_steps);
        }
        else if (max_sol.unbounded)
        {
            if (!solve_min)
            {
                base.maximize = false;
                const SolveResult min_sol = solve_linear_program(base);
                if (!min_sol.optimal)
                {
                    return result;
                }
                result.min_response = min_sol.objective;
            }
            result.feasible = true;
            result.unbounded = true;
            result.max_response = std::numeric_limits<double>::infinity();
        }
        else
        {
            result.feasible = false;
        }
    }
    return result;
}

bool verify_periodic_cycle_replay(const petri::Net &net, const engine::ZoneGraph &graph,
                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                  const std::vector<ScgPathStep> &prefix_steps,
                                  const std::vector<double> &prefix_durations,
                                  const std::vector<ScgPathStep> &cycle_steps,
                                  const std::vector<double> &cycle_durations, std::size_t unrolls)
{
    if (cycle_steps.empty() || unrolls == 0 || prefix_steps.size() != prefix_durations.size() ||
        cycle_steps.size() != cycle_durations.size())
    {
        return false;
    }
    const std::size_t anchor_id = cycle_steps.front().source_compact_id;
    if (!steps_connected_from(initial_compact_id, prefix_steps, anchor_id) ||
        !steps_connected_from(anchor_id, cycle_steps, anchor_id))
    {
        return false;
    }

    const std::vector<engine::SCVertex> compact_to_vertex = build_compact_to_vertex_map(graph);
    if (initial_compact_id >= compact_to_vertex.size() || anchor_id >= compact_to_vertex.size())
    {
        return false;
    }
    const engine::StateClass initial_state = graph.vertex(compact_to_vertex[initial_compact_id]);
    if (!has_exact_point_clocks(initial_state))
    {
        return false;
    }

    double cycle_dur = 0.0;
    for (double d : cycle_durations)
    {
        if (!std::isfinite(d) || d < -1e-7)
        {
            return false;
        }
        cycle_dur += std::max(0.0, d);
    }
    if (cycle_dur <= 1e-6)
    {
        return false;
    }

    const std::size_t n_trans = net.num_transitions();
    const std::size_t n_clocks = initial_state.clock_vars.size();
    std::vector<double> exec_clock(n_trans, 0.0);
    std::vector<bool> exec_active(n_trans, false);
    for (std::size_t t = 0; t < n_trans; ++t)
    {
        const int cidx = initial_state.exec_index(t);
        if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
        {
            exec_clock[t] = static_cast<double>(initial_state.zone.get_constraint(static_cast<std::size_t>(cidx), 0));
            exec_active[t] = true;
        }
        else if (contains_sorted(initial_state.struct_enabled, t))
        {
            exec_active[t] = true;
        }
    }

    const std::size_t n_tasks = trace != nullptr ? trace->tasks.size() : 0;
    std::vector<int> task_of_trans(n_trans, -1);
    bool has_edf = false;
    bool has_llf = false;
    if (trace != nullptr)
    {
        for (std::size_t ti = 0; ti < n_tasks; ++ti)
        {
            const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
            if (cp == tdg::SchedulePolicy::Edf)
            {
                has_edf = true;
            }
            else if (cp == tdg::SchedulePolicy::Llf)
            {
                has_llf = true;
            }
            for (const TransitionId tid : trace->tasks[ti].all_transitions)
            {
                if (tid.index() < n_trans)
                {
                    task_of_trans[tid.index()] = static_cast<int>(ti);
                }
            }
        }
    }
    std::vector<double> job_clock(n_tasks, 0.0);
    std::vector<bool> job_active(n_tasks, false);
    if (has_edf || has_llf)
    {
        for (std::size_t ti = 0; ti < n_tasks; ++ti)
        {
            const int cidx = has_llf ? initial_state.laxity_index(ti) : initial_state.release_index(ti);
            if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
            {
                job_clock[ti] =
                    static_cast<double>(initial_state.zone.get_constraint(static_cast<std::size_t>(cidx), 0));
                job_active[ti] = true;
            }
            else if (task_is_in_flight_marking(trace->tasks[ti], initial_state.marking))
            {
                job_active[ti] = true;
                if (has_llf)
                {
                    job_clock[ti] = static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
                }
            }
        }
    }

    constexpr double kTol = 1e-5;
    bool has_prev_step = false;
    std::vector<std::size_t> prev_priority_enabled;
    std::size_t prev_fired = static_cast<std::size_t>(-1);
    auto step_replay = [&](const ScgPathStep &st, double raw_delay) -> bool {
        if (!std::isfinite(raw_delay) || raw_delay < -1e-7)
        {
            return false;
        }
        const double d = std::max(0.0, raw_delay);
        if (st.source_compact_id >= compact_to_vertex.size() || st.target_compact_id >= compact_to_vertex.size() ||
            st.transition_id >= n_trans)
        {
            return false;
        }
        const auto &src_disc = graph.discrete(compact_to_vertex[st.source_compact_id]);
        const auto &dst_disc = graph.discrete(compact_to_vertex[st.target_compact_id]);
        const std::size_t fired = st.transition_id;
        if (!contains_sorted(src_disc.priority_enabled, fired) || !exec_active[fired])
        {
            return false;
        }

        if (has_edf || has_llf)
        {
            std::unordered_map<int, std::pair<std::size_t, std::size_t>> winner_task_on_core;
            std::unordered_map<int, std::vector<std::size_t>> in_flight_on_core;
            for (const std::size_t active_t : src_disc.priority_enabled)
            {
                const int ti = task_of_trans[active_t];
                if (ti >= 0)
                {
                    winner_task_on_core[trace->tasks[static_cast<std::size_t>(ti)].core] = {
                        static_cast<std::size_t>(ti), active_t};
                }
            }
            for (std::size_t ti = 0; ti < n_tasks; ++ti)
            {
                if (task_is_in_flight_marking(trace->tasks[ti], src_disc.marking))
                {
                    in_flight_on_core[trace->tasks[ti].core].push_back(ti);
                }
            }
            for (const auto &[core, winner_pair] : winner_task_on_core)
            {
                const std::size_t winner_ti = winner_pair.first;
                const std::size_t winner_trans = winner_pair.second;
                const tdg::SchedulePolicy cp = trace->policy_for_core(core);
                if (cp != tdg::SchedulePolicy::Edf && cp != tdg::SchedulePolicy::Llf)
                {
                    continue;
                }
                if (cp == tdg::SchedulePolicy::Edf && !net.transition(TransitionId{winner_trans}).suspendable &&
                    has_prev_step && prev_fired != winner_trans && contains_sorted(prev_priority_enabled, winner_trans))
                {
                    continue;
                }
                const auto it = in_flight_on_core.find(core);
                if (it == in_flight_on_core.end())
                {
                    continue;
                }
                for (const std::size_t other_ti : it->second)
                {
                    if (other_ti == winner_ti)
                    {
                        continue;
                    }
                    if (!job_active[other_ti] || !job_active[winner_ti])
                    {
                        return false;
                    }
                    const double bound =
                        (cp == tdg::SchedulePolicy::Edf)
                            ? static_cast<double>(trace->tasks[other_ti].deadline - trace->tasks[winner_ti].deadline)
                            : 0.0;
                    if (job_clock[other_ti] - job_clock[winner_ti] > bound + kTol)
                    {
                        return false;
                    }
                }
            }
        }

        for (const std::size_t act_t : src_disc.priority_enabled)
        {
            exec_clock[act_t] += d;
            exec_active[act_t] = true;
        }
        if (has_edf || has_llf)
        {
            std::vector<bool> executing_task(n_tasks, false);
            if (has_llf)
            {
                for (const std::size_t act_t : src_disc.priority_enabled)
                {
                    const int ti = task_of_trans[act_t];
                    if (ti >= 0)
                    {
                        executing_task[static_cast<std::size_t>(ti)] = true;
                    }
                }
            }
            for (std::size_t ti = 0; ti < n_tasks; ++ti)
            {
                if (!job_active[ti])
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
                if (cp == tdg::SchedulePolicy::Edf || (cp == tdg::SchedulePolicy::Llf && !executing_task[ti]))
                {
                    job_clock[ti] += d;
                }
            }
        }

        for (const std::size_t act_t : src_disc.priority_enabled)
        {
            if (act_t == fired)
            {
                continue;
            }
            const int up = net.transition(TransitionId{act_t}).time_interval.effective_latest();
            if (up != kInfTime && exec_clock[act_t] > static_cast<double>(up) + kTol)
            {
                return false;
            }
        }
        const auto &interval = net.transition(TransitionId{fired}).time_interval;
        const int earliest = interval.effective_earliest();
        const int latest = interval.effective_latest();
        if (exec_clock[fired] < static_cast<double>(std::max(0, earliest)) - kTol)
        {
            return false;
        }
        if (latest != kInfTime && exec_clock[fired] > static_cast<double>(latest) + kTol)
        {
            return false;
        }

        exec_clock[fired] = 0.0;
        exec_active[fired] = contains_sorted(dst_disc.struct_enabled, fired);
        for (std::size_t u = 0; u < n_trans; ++u)
        {
            if (u == fired)
            {
                continue;
            }
            if (!contains_sorted(dst_disc.struct_enabled, u))
            {
                exec_clock[u] = 0.0;
                exec_active[u] = false;
                continue;
            }
            bool reset_restart = false;
            if (trace != nullptr && net.transition(TransitionId{u}).suspendable &&
                !contains_sorted(dst_disc.priority_enabled, u))
            {
                const tdg::SchedulePolicy eff_pol = trace->policy_for_core(net.transition(TransitionId{u}).core);
                if (eff_pol == tdg::SchedulePolicy::FixedRestart)
                {
                    reset_restart = true;
                }
            }
            if (reset_restart || !exec_active[u])
            {
                exec_clock[u] = 0.0;
                exec_active[u] = true;
            }
        }
        if (has_edf || has_llf)
        {
            for (std::size_t ti = 0; ti < n_tasks; ++ti)
            {
                const bool was_in = task_is_in_flight_marking(trace->tasks[ti], src_disc.marking);
                const bool now_in = task_is_in_flight_marking(trace->tasks[ti], dst_disc.marking);
                if (!now_in)
                {
                    job_clock[ti] = 0.0;
                    job_active[ti] = false;
                }
                else if (!was_in || is_task_release_transition(trace->tasks[ti], fired))
                {
                    job_clock[ti] =
                        has_llf ? static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline) : 0.0;
                    job_active[ti] = true;
                }
            }
        }
        has_prev_step = true;
        prev_priority_enabled = src_disc.priority_enabled;
        prev_fired = fired;
        return true;
    };

    for (std::size_t i = 0; i < prefix_steps.size(); ++i)
    {
        if (!step_replay(prefix_steps[i], prefix_durations[i]))
        {
            return false;
        }
    }

    std::vector<bool> fired_in_cycle(n_trans, false);
    for (const ScgPathStep &st : cycle_steps)
    {
        if (st.transition_id < n_trans)
        {
            fired_in_cycle[st.transition_id] = true;
        }
    }
    const auto &anchor_disc = graph.discrete(compact_to_vertex[anchor_id]);
    const std::vector<double> anchor_exec = exec_clock;
    const std::vector<bool> anchor_exec_active = exec_active;
    const std::vector<double> anchor_job = job_clock;
    const std::vector<bool> anchor_job_active = job_active;

    for (std::size_t iter = 0; iter < unrolls; ++iter)
    {
        for (std::size_t i = 0; i < cycle_steps.size(); ++i)
        {
            if (!step_replay(cycle_steps[i], cycle_durations[i]))
            {
                return false;
            }
        }
        for (const std::size_t t : anchor_disc.struct_enabled)
        {
            if (!exec_active[t] || !anchor_exec_active[t])
            {
                return false;
            }
            if (net.transition(TransitionId{t}).time_interval.effective_latest() != kInfTime || fired_in_cycle[t])
            {
                if (std::abs(exec_clock[t] - anchor_exec[t]) > kTol)
                {
                    return false;
                }
            }
        }
        if (has_edf || has_llf)
        {
            for (std::size_t ti = 0; ti < n_tasks; ++ti)
            {
                if (task_is_in_flight_marking(trace->tasks[ti], anchor_disc.marking))
                {
                    if (!job_active[ti] || !anchor_job_active[ti] || std::abs(job_clock[ti] - anchor_job[ti]) > kTol)
                    {
                        return false;
                    }
                }
            }
        }
    }

    return true;
}

PeriodicCycleLpResult solve_scg_periodic_cycle_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                                  const std::vector<ScgPathStep> &prefix_steps,
                                                  const std::vector<ScgPathStep> &cycle_steps,
                                                  const std::vector<double> &cycle_weights)
{
    PeriodicCycleLpResult result;
    if (cycle_steps.empty() || (!cycle_weights.empty() && cycle_weights.size() != cycle_steps.size()))
    {
        return result;
    }
    const std::size_t anchor_id = cycle_steps.front().source_compact_id;
    if (cycle_steps.back().target_compact_id != anchor_id ||
        !steps_connected_from(initial_compact_id, prefix_steps, anchor_id) ||
        !steps_connected_from(anchor_id, cycle_steps, anchor_id))
    {
        return result;
    }

    const std::vector<engine::SCVertex> compact_to_vertex = build_compact_to_vertex_map(graph);
    if (initial_compact_id >= compact_to_vertex.size() || anchor_id >= compact_to_vertex.size())
    {
        return result;
    }
    if (!has_exact_point_clocks(graph.vertex(compact_to_vertex[initial_compact_id])))
    {
        return result;
    }

    std::vector<ScgPathStep> full_steps;
    full_steps.reserve(prefix_steps.size() + cycle_steps.size());
    full_steps.insert(full_steps.end(), prefix_steps.begin(), prefix_steps.end());
    full_steps.insert(full_steps.end(), cycle_steps.begin(), cycle_steps.end());
    const std::size_t anchor_step = prefix_steps.size();

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, initial_compact_id, full_steps, anchor_step);
    if (!ctx.valid)
    {
        return result;
    }

    const auto &anchor_disc = graph.discrete(ctx.compact_to_vertex[anchor_id]);
    for (const std::size_t t : anchor_disc.struct_enabled)
    {
        if (net.transition(TransitionId{t}).time_interval.effective_latest() != kInfTime || ctx.fired_in_cycle[t])
        {
            if (!add_eq_row(ctx.lp, ctx.exec_expr[t], ctx.anchor_exec_in[t]))
            {
                return result;
            }
        }
    }
    if (ctx.has_edf || ctx.has_llf)
    {
        for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
        {
            if (task_is_in_flight_marking(trace->tasks[ti], anchor_disc.marking))
            {
                if (!add_eq_row(ctx.lp, ctx.job_expr[ti], ctx.anchor_job_in[ti]))
                {
                    return result;
                }
            }
        }
    }

    SparseRow pos_row;
    pos_row.cols.reserve(cycle_steps.size());
    pos_row.coeffs.assign(cycle_steps.size(), 1.0);
    for (std::size_t s = anchor_step; s < ctx.n_steps; ++s)
    {
        pos_row.cols.push_back(static_cast<int>(s));
    }
    pos_row.lower = 1e-3;
    ctx.lp.rows.push_back(std::move(pos_row));

    ctx.lp.obj.assign(ctx.lp.num_vars, 0.0);
    for (std::size_t j = 0; j < cycle_steps.size(); ++j)
    {
        ctx.lp.obj[anchor_step + j] = cycle_weights.empty() ? 1.0 : cycle_weights[j];
    }

    ctx.lp.maximize = true;
    SolveResult sol = solve_linear_program(ctx.lp);
    if (sol.unbounded)
    {
        SparseRow cap_row;
        cap_row.cols.reserve(ctx.n_steps);
        cap_row.coeffs.assign(ctx.n_steps, 1.0);
        for (std::size_t s = 0; s < ctx.n_steps; ++s)
        {
            cap_row.cols.push_back(static_cast<int>(s));
        }
        cap_row.upper = 1e6;
        ctx.lp.rows.push_back(std::move(cap_row));
        sol = solve_linear_program(ctx.lp);
    }
    if (!sol.optimal || sol.objective <= 1e-6 || sol.primal.size() < ctx.n_steps)
    {
        return result;
    }

    std::vector<double> prefix_durations(sol.primal.begin(),
                                         sol.primal.begin() + static_cast<std::ptrdiff_t>(anchor_step));
    std::vector<double> cycle_durations(sol.primal.begin() + static_cast<std::ptrdiff_t>(anchor_step),
                                        sol.primal.begin() + static_cast<std::ptrdiff_t>(ctx.n_steps));
    double cycle_dur = 0.0;
    for (double d : cycle_durations)
    {
        cycle_dur += std::max(0.0, d);
    }
    if (cycle_dur <= 1e-6)
    {
        return result;
    }

    if (!verify_periodic_cycle_replay(net, graph, trace, initial_compact_id, prefix_steps, prefix_durations,
                                      cycle_steps, cycle_durations, 3))
    {
        return result;
    }

    result.certified = true;
    result.cycle_duration = cycle_dur;
    result.prefix_durations = std::move(prefix_durations);
    result.cycle_durations = std::move(cycle_durations);
    return result;
}

SuspensionEpisodeLpResult solve_scg_suspension_episode_lp(
    const petri::Net &net, const engine::ZoneGraph &graph, const lower::LoweringTrace *trace,
    std::size_t start_compact_id, const std::vector<ScgPathStep> &steps,
    const std::vector<std::size_t> &prior_active_indices, const std::vector<std::size_t> &episode_offcore_indices,
    const std::vector<std::size_t> &zero_merge_indices, std::optional<double> threshold)
{
    SuspensionEpisodeLpResult result;
    const std::size_t n_steps = steps.size();
    if (n_steps == 0 || prior_active_indices.empty() || episode_offcore_indices.empty())
    {
        return result;
    }

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, start_compact_id, steps, std::nullopt);
    if (!ctx.valid)
    {
        return result;
    }

    for (std::size_t s : zero_merge_indices)
    {
        if (s >= n_steps)
        {
            return result;
        }
        SparseRow zero_row;
        zero_row.cols = {static_cast<int>(s)};
        zero_row.coeffs = {1.0};
        zero_row.lower = 0.0;
        zero_row.upper = 0.0;
        ctx.lp.rows.push_back(std::move(zero_row));
    }

    auto sum_indices = [&](const std::vector<double> &primal, const std::vector<std::size_t> &indices) -> double {
        double total = 0.0;
        for (std::size_t s : indices)
        {
            if (s < primal.size())
            {
                total += primal[s];
            }
        }
        return total;
    };

    LinearProgram lp_w = ctx.lp;
    lp_w.obj.assign(lp_w.num_vars, 0.0);
    for (std::size_t s : episode_offcore_indices)
    {
        if (s >= n_steps)
        {
            return result;
        }
        lp_w.obj[s] = 1.0;
    }
    lp_w.maximize = true;

    const SolveResult opt_w = solve_linear_program(lp_w);

    LinearProgram lp_h = ctx.lp;
    lp_h.obj.assign(lp_h.num_vars, 0.0);
    for (std::size_t s : prior_active_indices)
    {
        if (s >= n_steps)
        {
            return result;
        }
        lp_h.obj[s] = 1.0;
    }
    lp_h.maximize = true;

    if (opt_w.unbounded)
    {
        SolveResult sol_h = solve_linear_program(lp_h);
        if (sol_h.unbounded)
        {
            SparseRow cap_row;
            cap_row.cols.reserve(n_steps);
            cap_row.coeffs.assign(n_steps, 1.0);
            for (std::size_t s = 0; s < n_steps; ++s)
            {
                cap_row.cols.push_back(static_cast<int>(s));
            }
            cap_row.upper = 1e6;
            lp_h.rows.push_back(std::move(cap_row));
            sol_h = solve_linear_program(lp_h);
        }
        if (sol_h.optimal && sol_h.objective > 1e-9 && sol_h.primal.size() >= n_steps)
        {
            result.feasible = true;
            result.unbounded = true;
            result.max_duration = std::numeric_limits<double>::infinity();
            result.witness_duration = std::numeric_limits<double>::infinity();
            result.prior_service = sol_h.objective;
            result.attainment = "unbounded";
            result.step_durations.assign(sol_h.primal.begin(), sol_h.primal.begin() + static_cast<std::ptrdiff_t>(n_steps));
        }
        return result;
    }

    if (!opt_w.optimal || opt_w.primal.size() < n_steps)
    {
        return result;
    }

    const double w_opt = std::max(0.0, opt_w.objective);
    const double h_at_opt = sum_indices(opt_w.primal, prior_active_indices);
    if (h_at_opt > 1e-6)
    {
        result.feasible = true;
        result.unbounded = false;
        result.max_duration = w_opt;
        result.witness_duration = w_opt;
        result.prior_service = h_at_opt;
        result.attainment = "achievable_max";
        result.step_durations.assign(opt_w.primal.begin(), opt_w.primal.begin() + static_cast<std::ptrdiff_t>(n_steps));
        return result;
    }

    // Check whether positive prior service is feasible anywhere along this path.
    SolveResult sol_pos = solve_linear_program(lp_h);
    if (sol_pos.unbounded)
    {
        SparseRow cap_row;
        cap_row.cols.reserve(n_steps);
        cap_row.coeffs.assign(n_steps, 1.0);
        for (std::size_t s = 0; s < n_steps; ++s)
        {
            cap_row.cols.push_back(static_cast<int>(s));
        }
        cap_row.upper = 1e6;
        LinearProgram lp_h_cap = lp_h;
        lp_h_cap.rows.push_back(std::move(cap_row));
        sol_pos = solve_linear_program(lp_h_cap);
    }
    if (!sol_pos.optimal || sol_pos.objective <= 1e-6 || sol_pos.primal.size() < n_steps)
    {
        // Pure pre-service waiting; positive prior service is infeasible.
        return result;
    }

    // Check whether exact w_opt can be attained while keeping H_before strictly positive
    // beyond solver feasibility tolerance (1e-6).
    LinearProgram lp_att = lp_h;
    SparseRow w_floor_row;
    for (std::size_t s : episode_offcore_indices)
    {
        w_floor_row.cols.push_back(static_cast<int>(s));
        w_floor_row.coeffs.push_back(1.0);
    }
    w_floor_row.lower = w_opt;
    lp_att.rows.push_back(std::move(w_floor_row));
    const SolveResult sol_att = solve_linear_program(lp_att);
    if (sol_att.optimal && sol_att.objective > 1e-6 && sol_att.primal.size() >= n_steps)
    {
        const double w_att = sum_indices(sol_att.primal, episode_offcore_indices);
        result.feasible = true;
        result.unbounded = false;
        result.max_duration = w_opt;
        result.witness_duration = w_att;
        result.prior_service = sol_att.objective;
        result.attainment = "achievable_max";
        result.step_durations.assign(sol_att.primal.begin(),
                                     sol_att.primal.begin() + static_cast<std::ptrdiff_t>(n_steps));
        return result;
    }

    // Strict supremum: take convex combination d_wit = (1 - lambda) * d_opt + lambda * d_pos
    // so the witness strictly satisfies H_before > 0 while exceeding `threshold` if w_opt > threshold.
    const double w_at_pos = sum_indices(sol_pos.primal, episode_offcore_indices);
    const double gap = std::max(1e-9, w_opt - w_at_pos);
    double lambda = 1e-4;
    if (threshold.has_value() && w_opt > *threshold + 1e-9)
    {
        lambda = std::clamp((w_opt - *threshold) / (2.0 * gap), 1e-7, 0.5);
    }

    std::vector<double> d_wit(n_steps, 0.0);
    for (std::size_t s = 0; s < n_steps; ++s)
    {
        d_wit[s] = (1.0 - lambda) * opt_w.primal[s] + lambda * sol_pos.primal[s];
    }
    result.feasible = true;
    result.unbounded = false;
    result.max_duration = w_opt;
    result.witness_duration = sum_indices(d_wit, episode_offcore_indices);
    result.prior_service = sum_indices(d_wit, prior_active_indices);
    result.attainment = "supremum";
    result.step_durations = std::move(d_wit);
    return result;
}

} // namespace ptpn::verify
