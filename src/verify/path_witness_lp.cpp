/// @file path_witness_lp.cpp
/// @brief Implementation of exact continuous path-timing, periodic-cycle, and
///        suspension-episode linear programs over P-TPN ZoneGraphs.
///
/// Key formal invariants enforced across LP formulation and continuous replay:
/// - CRPD recovery transitions (`tr.recovery_for`) inherit the owning task
///   identity (`task_of_trans`), so ISR recovery transitions on `FixedRestart`
///   cores are NOT reset on preemption and LLF tracks recovery execution.
/// - On dynamic-priority cores (EDF/FIFO/LLF), transitions inserted into
///   `priority_enabled` solely by `StateClassExplorer::force_completed_transitions`
///   (execution clock pinned at `h == latest > 0` while `core_active_count > capacity`)
///   are excluded from emitting "winner beat other" scheduling constraints.
/// - Every non-conclusive HiGHS result sets `solver_error = true` so callers
///   fail closed rather than mistaking solver errors/limits for infeasibility.

#include "verify/path_witness_lp.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>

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

void build_merged_diff_terms(const ClockExpr &lhs, const ClockExpr &rhs, SparseRow &row)
{
    std::vector<std::pair<int, double>> terms;
    terms.reserve(lhs.step_cols.size() + rhs.step_cols.size() + 2);
    if (lhs.init_col >= 0)
    {
        terms.emplace_back(lhs.init_col, 1.0);
    }
    for (const int col : lhs.step_cols)
    {
        terms.emplace_back(col, 1.0);
    }
    if (rhs.init_col >= 0)
    {
        terms.emplace_back(rhs.init_col, -1.0);
    }
    for (const int col : rhs.step_cols)
    {
        terms.emplace_back(col, -1.0);
    }
    std::sort(terms.begin(), terms.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    row.cols.reserve(terms.size());
    row.coeffs.reserve(terms.size());
    for (std::size_t i = 0; i < terms.size();)
    {
        const int col = terms[i].first;
        double sum = 0.0;
        while (i < terms.size() && terms[i].first == col)
        {
            sum += terms[i].second;
            ++i;
        }
        if (sum != 0.0)
        {
            row.cols.push_back(col);
            row.coeffs.push_back(sum);
        }
    }
}

void add_diff_row(LinearProgram &lp, const ClockExpr &lhs, const ClockExpr &rhs, double upper_rhs)
{
    const double rhs_const = upper_rhs - lhs.init_const + rhs.init_const;
    SparseRow row;
    build_merged_diff_terms(lhs, rhs, row);
    if (row.cols.empty())
    {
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
    const double rhs_const = rhs.init_const - lhs.init_const;
    SparseRow row;
    build_merged_diff_terms(lhs, rhs, row);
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

bool is_dynamic_job_clock_policy(tdg::SchedulePolicy p) noexcept
{
    return p == tdg::SchedulePolicy::Edf || p == tdg::SchedulePolicy::Fifo || p == tdg::SchedulePolicy::Llf;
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

bool is_task_completion_transition(const lower::TaskTrace &task, std::size_t tid) noexcept
{
    for (const TransitionId ct : task.completion_transitions)
    {
        if (ct.is_valid() && ct.index() == tid)
        {
            return true;
        }
    }
    return false;
}

bool task_at_entry_marking(const lower::TaskTrace &task, std::span<const int> marking) noexcept
{
    if (!task.entry_places.empty())
    {
        for (const PlaceId ep : task.entry_places)
        {
            if (!ep.is_valid() || ep.index() >= marking.size() || marking[ep.index()] <= 0)
            {
                return false;
            }
        }
        return true;
    }
    return task.entry_place.is_valid() && task.entry_place.index() < marking.size() &&
           marking[task.entry_place.index()] > 0;
}

bool task_is_in_flight_marking(const lower::TaskTrace &task, std::span<const int> marking) noexcept
{
    if (task.entry_places.size() > 1)
    {
        if (task_at_entry_marking(task, marking))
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

bool task_has_struct_enabled_on_core(const lower::TaskTrace &task, const petri::Net &net,
                                     const std::vector<std::size_t> &struct_enabled) noexcept
{
    for (const TransitionId tid : task.all_transitions)
    {
        if (!tid.is_valid())
        {
            continue;
        }
        const std::size_t idx = tid.index();
        if (idx < net.num_transitions() && net.transition(tid).core == task.core &&
            contains_sorted(struct_enabled, idx))
        {
            return true;
        }
    }
    return false;
}

/// Checks whether the sorted set of structurally enabled real-core (non-ISR)
/// task transitions on `core` is identical between `prev_struct_enabled` and
/// `cur_struct_enabled`. Used to mirror `LlfRule::branches()` local-event
/// compositionality so remote-core firings do not inject spurious LLF
/// inequalities into the path LP or periodic replay verifier.
bool core_task_enabled_unchanged(const petri::Net &net, const std::vector<int> &task_of_trans,
                                 const lower::LoweringTrace &trace, int core,
                                 const std::vector<std::size_t> &prev_struct_enabled,
                                 const std::vector<std::size_t> &cur_struct_enabled)
{
    std::vector<std::size_t> prev_core;
    for (const std::size_t t : prev_struct_enabled)
    {
        if (t < task_of_trans.size() && net.transition(TransitionId{t}).core == core)
        {
            const int ti = task_of_trans[t];
            if (ti >= 0 && static_cast<std::size_t>(ti) < trace.tasks.size() &&
                !trace.tasks[static_cast<std::size_t>(ti)].is_isr)
            {
                prev_core.push_back(t);
            }
        }
    }
    std::vector<std::size_t> cur_core;
    for (const std::size_t t : cur_struct_enabled)
    {
        if (t < task_of_trans.size() && net.transition(TransitionId{t}).core == core)
        {
            const int ti = task_of_trans[t];
            if (ti >= 0 && static_cast<std::size_t>(ti) < trace.tasks.size() &&
                !trace.tasks[static_cast<std::size_t>(ti)].is_isr)
            {
                cur_core.push_back(t);
            }
        }
    }
    return prev_core == cur_core;
}

/// Populates `task_of_trans` for every task-owned transition and propagates
/// ownership to CRPD recovery transitions via `Transition::recovery_for`.
void assign_recovery_task_owners(const petri::Net &net, std::vector<int> &task_of_trans)
{
    const std::size_t n_trans = std::min(net.num_transitions(), task_of_trans.size());
    for (std::size_t t = 0; t < n_trans; ++t)
    {
        if (task_of_trans[t] >= 0)
        {
            continue;
        }
        const auto &tr = net.transition(TransitionId{t});
        if (tr.recovery_for.has_value() && *tr.recovery_for < n_trans)
        {
            task_of_trans[t] = task_of_trans[*tr.recovery_for];
        }
    }
}

/// Returns true iff `trans` on `core` was inserted into `src_disc.priority_enabled`
/// solely by `StateClassExplorer::force_completed_transitions` (urgent zero-delay
/// completion of a transition whose execution clock is pinned at `h == latest(trans)`
/// while other transition(s) occupy the core's scheduling slots).
///
/// Invariant: on a real core with slot capacity `C = parallelism_of_core(core)`,
/// the scheduling rule selects at most `C` transitions; any additional transition
/// in `priority_enabled` on `core` whose execution clock is pinned at `latest > 0`
/// did NOT win the scheduler and must NOT emit "beat other" scheduling constraints.
bool is_force_completed_at_vertex(const petri::Net &net, const engine::ZoneGraph &graph, engine::SCVertex src_v,
                                  const engine::DiscreteLayout &src_disc, std::size_t trans,
                                  std::size_t core_active_count, int core) noexcept
{
    const std::size_t cap_slots = static_cast<std::size_t>(std::max(1, net.parallelism_of_core(core)));
    if (core_active_count <= cap_slots)
    {
        return false;
    }
    const auto &tr = net.transition(TransitionId{trans});
    const int latest = tr.time_interval.effective_latest();
    if (latest <= 0 || latest == kInfTime || tr.recovery_for.has_value())
    {
        return false;
    }
    const int cidx = trans < src_disc.exec_clock_of_transition.size() ? src_disc.exec_clock_of_transition[trans] : -1;
    if (cidx <= 0)
    {
        return false;
    }
    const std::size_t dim = graph.zone_dim(src_v);
    const int *z = graph.zone_data(src_v);
    if (z == nullptr || static_cast<std::size_t>(cidx) >= dim)
    {
        return false;
    }
    const std::size_t u = static_cast<std::size_t>(cidx);
    return z[u * dim] == latest && z[u] == -latest;
}

struct ScgPathLpContext
{
    bool valid = false;
    LinearProgram lp;
    std::vector<engine::SCVertex> owned_c2v;
    std::span<const engine::SCVertex> compact_to_vertex;
    std::vector<ClockExpr> exec_expr;
    std::vector<ClockExpr> job_expr;
    std::vector<ClockExpr> anchor_exec_in;
    std::vector<ClockExpr> anchor_job_in;
    std::vector<bool> fired_in_cycle;
    std::vector<tdg::SchedulePolicy> task_policy;
    std::size_t n_steps = 0;
    std::size_t n_trans = 0;
    std::size_t n_tasks = 0;
    bool has_job_clock = false;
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
                                   const std::vector<ScgPathStep> &steps, std::optional<std::size_t> anchor_step,
                                   std::span<const engine::SCVertex> provided_c2v)
{
    ScgPathLpContext ctx;
    if (!provided_c2v.empty())
    {
        ctx.compact_to_vertex = provided_c2v;
    }
    else
    {
        ctx.owned_c2v = build_compact_to_vertex_map(graph);
        ctx.compact_to_vertex = ctx.owned_c2v;
    }
    if (start_compact_id >= ctx.compact_to_vertex.size() ||
        ctx.compact_to_vertex[start_compact_id] >= graph.num_vertices())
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
    for (const std::size_t t : start_state.struct_enabled)
    {
        if (t >= ctx.n_trans)
        {
            continue;
        }
        const int cidx = start_state.exec_index(t);
        if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
        {
            ctx.exec_expr[t].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
            ctx.exec_expr[t].active_expr = true;
        }
        else
        {
            ctx.exec_expr[t].active_expr = true;
        }
    }

    ctx.n_tasks = trace != nullptr ? trace->tasks.size() : 0;
    ctx.task_policy.assign(ctx.n_tasks, tdg::SchedulePolicy::Fixed);
    std::vector<int> task_of_trans(ctx.n_trans, -1);
    std::vector<std::size_t> job_clock_tasks;
    if (trace != nullptr)
    {
        for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
        {
            const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
            ctx.task_policy[ti] = cp;
            if (!trace->tasks[ti].is_isr && is_dynamic_job_clock_policy(cp))
            {
                ctx.has_job_clock = true;
                job_clock_tasks.push_back(ti);
            }
            for (const TransitionId tid : trace->tasks[ti].all_transitions)
            {
                if (tid.index() < ctx.n_trans)
                {
                    task_of_trans[tid.index()] = static_cast<int>(ti);
                }
            }
        }
        assign_recovery_task_owners(net, task_of_trans);
    }
    ctx.job_expr.resize(ctx.n_tasks);
    if (ctx.has_job_clock)
    {
        for (const std::size_t ti : job_clock_tasks)
        {
            const tdg::SchedulePolicy cp = ctx.task_policy[ti];
            const int cidx =
                (cp == tdg::SchedulePolicy::Llf) ? start_state.laxity_index(ti) : start_state.release_index(ti);
            if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
            {
                ctx.job_expr[ti].init_col = static_cast<int>(n_steps + static_cast<std::size_t>(cidx) - 1);
                ctx.job_expr[ti].active_expr = true;
            }
            else if (task_is_in_flight_marking(trace->tasks[ti], start_state.marking))
            {
                ctx.job_expr[ti].active_expr = true;
                if (cp == tdg::SchedulePolicy::Llf)
                {
                    ctx.job_expr[ti].init_const =
                        static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
                }
            }
        }
    }

    const std::vector<std::size_t> *prev_struct_enabled = nullptr;
    const std::vector<std::size_t> *prev_priority_enabled = nullptr;
    const std::vector<std::size_t> *prev_interrupted_running = nullptr;
    const std::vector<int> *prev_marking = nullptr;
    std::size_t prev_fired = static_cast<std::size_t>(-1);
    for (std::size_t step = 0; step < n_steps; ++step)
    {
        if (anchor_step.has_value() && step == *anchor_step)
        {
            ctx.anchor_exec_in = ctx.exec_expr;
            ctx.anchor_job_in = ctx.job_expr;
        }

        const ScgPathStep &st = steps[step];
        const std::size_t expected_src = (step == 0) ? start_compact_id : steps[step - 1].target_compact_id;
        if (st.source_compact_id != expected_src || st.source_compact_id >= ctx.compact_to_vertex.size() ||
            st.target_compact_id >= ctx.compact_to_vertex.size() ||
            ctx.compact_to_vertex[st.source_compact_id] >= graph.num_vertices() ||
            ctx.compact_to_vertex[st.target_compact_id] >= graph.num_vertices() || st.transition_id >= ctx.n_trans)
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

        if (ctx.has_job_clock)
        {
            std::unordered_map<int, std::size_t> active_on_core_count;
            std::vector<std::tuple<int, std::size_t, std::size_t>> winners;
            for (const std::size_t active_t : src_disc.priority_enabled)
            {
                const int active_core = net.transition(TransitionId{active_t}).core;
                if (active_core >= 0)
                {
                    ++active_on_core_count[active_core];
                }
                const int ti = task_of_trans[active_t];
                if (ti < 0)
                {
                    continue;
                }
                const std::size_t tis = static_cast<std::size_t>(ti);
                if (trace->tasks[tis].is_isr)
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = ctx.task_policy[tis];
                if (!is_dynamic_job_clock_policy(cp))
                {
                    continue;
                }
                // Off-CPU transitions (e.g., self-suspension on kControlCore) do not occupy or win a real core.
                if (active_core != trace->tasks[tis].core)
                {
                    continue;
                }
                winners.emplace_back(trace->tasks[tis].core, tis, active_t);
            }

            const engine::SCVertex src_v = ctx.compact_to_vertex[st.source_compact_id];
            for (const auto &[core, winner_ti, winner_trans] : winners)
            {
                // Skip transitions forced into `priority_enabled` solely for zero-delay
                // urgent completion (`h == latest`) while another winner owns the core.
                const std::size_t core_active_cnt = active_on_core_count[core];
                if (is_force_completed_at_vertex(net, graph, src_v, src_disc, winner_trans, core_active_cnt, core))
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = ctx.task_policy[winner_ti];
                const bool continued_from_prev =
                    prev_marking != nullptr && prev_fired < ctx.n_trans &&
                    net.is_persistently_enabled(*prev_marking, TransitionId{prev_fired}, TransitionId{winner_trans}) &&
                    ((prev_priority_enabled != nullptr && contains_sorted(*prev_priority_enabled, winner_trans)) ||
                     (prev_interrupted_running != nullptr &&
                      contains_sorted(*prev_interrupted_running, winner_trans)));
                const int init_cidx = step == 0 ? start_state.exec_index(winner_trans) : -1;
                const bool running_at_start =
                    step == 0 && ctx.exec_expr[winner_trans].init_col >= 0 && init_cidx > 0 &&
                    start_state.zone.get_constraint(0, static_cast<std::size_t>(init_cidx)) < 0;

                if (cp == tdg::SchedulePolicy::Fifo)
                {
                    const bool winner_at_entry = task_at_entry_marking(trace->tasks[winner_ti], src_disc.marking);
                    if (continued_from_prev || running_at_start || !winner_at_entry)
                    {
                        continue;
                    }
                }
                else if (cp == tdg::SchedulePolicy::Llf && continued_from_prev && prev_priority_enabled != nullptr &&
                         contains_sorted(*prev_priority_enabled, winner_trans) && prev_struct_enabled != nullptr &&
                         prev_fired < ctx.n_trans && net.transition(TransitionId{prev_fired}).core != core &&
                         core_task_enabled_unchanged(net, task_of_trans, *trace, core, *prev_struct_enabled,
                                                     src_disc.struct_enabled))
                {
                    // Mirror `LlfRule::branches()` local-event compositionality: an unrelated
                    // remote-core firing that did not alter `core`'s structurally enabled task
                    // set keeps the previously running LLF task active without re-evaluating
                    // `chi_other - chi_winner <= 0`.
                    continue;
                }
                else if (!net.transition(TransitionId{winner_trans}).suspendable &&
                         (continued_from_prev || running_at_start))
                {
                    continue;
                }

                for (const std::size_t other_ti : job_clock_tasks)
                {
                    if (other_ti == winner_ti || trace->tasks[other_ti].core != core)
                    {
                        continue;
                    }
                    if (!task_is_in_flight_marking(trace->tasks[other_ti], src_disc.marking) ||
                        !task_has_struct_enabled_on_core(trace->tasks[other_ti], net, src_disc.struct_enabled))
                    {
                        continue;
                    }
                    // At step == 0, any branch constraint legally imposed on entry to start_state
                    // is already encoded in start_state.zone; skip re-adding to avoid over-constraining
                    // already-running non-preemptive jobs whose exec clock starts at [0, u].
                    if (step == 0 && ctx.job_expr[winner_ti].init_col >= 0 && ctx.job_expr[other_ti].init_col >= 0)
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
                        // Both FIFO (r_other <= r_winner) and LLF (l_other <= l_winner) use bound 0.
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

        if (ctx.has_job_clock)
        {
            std::vector<char> executing_task(ctx.n_tasks, 0);
            for (const std::size_t act_t : src_disc.priority_enabled)
            {
                const int ti = task_of_trans[act_t];
                if (ti >= 0 && net.transition(TransitionId{act_t}).core >= 0)
                {
                    executing_task[static_cast<std::size_t>(ti)] = 1;
                }
            }
            for (const std::size_t ti : job_clock_tasks)
            {
                if (!ctx.job_expr[ti].active_expr)
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = ctx.task_policy[ti];
                if (cp == tdg::SchedulePolicy::Edf || cp == tdg::SchedulePolicy::Fifo ||
                    (cp == tdg::SchedulePolicy::Llf && !executing_task[ti]))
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
        // Only touch transitions that were structurally enabled in src or are structurally enabled in dst.
        for (const std::size_t u : src_disc.struct_enabled)
        {
            if (u != fired && (!contains_sorted(dst_disc.struct_enabled, u) ||
                               !net.is_persistently_enabled(src_disc.marking, TransitionId{fired}, TransitionId{u})))
            {
                ctx.exec_expr[u] = ClockExpr{};
            }
        }
        for (const std::size_t u : dst_disc.struct_enabled)
        {
            if (u == fired)
            {
                continue;
            }
            bool reset_restart = false;
            if (trace != nullptr && net.transition(TransitionId{u}).suspendable &&
                !contains_sorted(dst_disc.priority_enabled, u))
            {
                const int u_ti = u < task_of_trans.size() ? task_of_trans[u] : -1;
                const bool u_is_isr = u_ti >= 0 && static_cast<std::size_t>(u_ti) < trace->tasks.size() &&
                                      trace->tasks[static_cast<std::size_t>(u_ti)].is_isr;
                if (!u_is_isr)
                {
                    const tdg::SchedulePolicy eff_pol = trace->policy_for_core(net.transition(TransitionId{u}).core);
                    if (eff_pol == tdg::SchedulePolicy::FixedRestart)
                    {
                        reset_restart = true;
                    }
                }
            }
            if (reset_restart || !ctx.exec_expr[u].active_expr)
            {
                ctx.exec_expr[u] = ClockExpr{};
                ctx.exec_expr[u].active_expr = true;
            }
        }

        if (ctx.has_job_clock)
        {
            for (const std::size_t ti : job_clock_tasks)
            {
                const bool was_in = task_is_in_flight_marking(trace->tasks[ti], src_disc.marking);
                const bool now_in = task_is_in_flight_marking(trace->tasks[ti], dst_disc.marking);
                if (!now_in)
                {
                    ctx.job_expr[ti] = ClockExpr{};
                }
                else if (!was_in || is_task_release_transition(trace->tasks[ti], fired) ||
                         is_task_completion_transition(trace->tasks[ti], fired))
                {
                    ctx.job_expr[ti] = ClockExpr{};
                    ctx.job_expr[ti].active_expr = true;
                    if (ctx.task_policy[ti] == tdg::SchedulePolicy::Llf)
                    {
                        ctx.job_expr[ti].init_const =
                            static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
                    }
                }
            }
        }
        prev_struct_enabled = &src_disc.struct_enabled;
        prev_priority_enabled = &src_disc.priority_enabled;
        prev_interrupted_running = &src_disc.interrupted_running;
        prev_marking = &src_disc.marking;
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
    std::vector<std::size_t> prev_active;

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

        // Group structurally enabled transitions by core.
        std::unordered_map<int, std::vector<std::size_t>> by_core;
        for (std::size_t t = 0; t < n_trans; ++t)
        {
            if (net.is_enabled(marking, TransitionId{t}))
            {
                by_core[net.transition(TransitionId{t}).core].push_back(t);
            }
        }

        std::vector<std::size_t> active_now;
        bool fired_is_active = false;
        for (auto &[core, list] : by_core)
        {
            std::sort(list.begin(), list.end(), [&](std::size_t a, std::size_t b) {
                const int pa = net.transition(TransitionId{a}).priority;
                const int pb = net.transition(TransitionId{b}).priority;
                if (pa != pb)
                {
                    return pa > pb;
                }
                return a < b;
            });

            const int capacity = net.parallelism_of_core(core);
            if (capacity <= 0)
            {
                // Control core: all top-priority enabled transitions advance concurrently.
                const int top_prio = net.transition(TransitionId{list.front()}).priority;
                for (const std::size_t t : list)
                {
                    if (net.transition(TransitionId{t}).priority == top_prio)
                    {
                        active_now.push_back(t);
                        if (t == fired)
                        {
                            fired_is_active = true;
                        }
                    }
                    else
                    {
                        break;
                    }
                }
                continue;
            }

            // Real core with parallelism `capacity`: keep running non-suspendable transitions first.
            std::vector<std::size_t> chosen;
            for (const std::size_t t : list)
            {
                if (!net.transition(TransitionId{t}).suspendable && contains_sorted(prev_active, t) &&
                    chosen.size() < static_cast<std::size_t>(capacity))
                {
                    chosen.push_back(t);
                }
            }
            const std::size_t slots_left =
                chosen.size() >= static_cast<std::size_t>(capacity) ? 0 : static_cast<std::size_t>(capacity) - chosen.size();
            if (slots_left > 0)
            {
                std::vector<std::size_t> rem;
                for (const std::size_t t : list)
                {
                    if (std::find(chosen.begin(), chosen.end(), t) == chosen.end())
                    {
                        rem.push_back(t);
                    }
                }
                if (rem.size() <= slots_left)
                {
                    chosen.insert(chosen.end(), rem.begin(), rem.end());
                }
                else
                {
                    const int cutoff = net.transition(TransitionId{rem[slots_left - 1]}).priority;
                    std::size_t added = 0;
                    for (const std::size_t t : rem)
                    {
                        if (net.transition(TransitionId{t}).priority > cutoff)
                        {
                            chosen.push_back(t);
                            ++added;
                        }
                    }
                    // On ties at cutoff priority, prefer `fired` if it is tied on this core.
                    const std::size_t need = slots_left - added;
                    if (need > 0 && net.transition(TransitionId{fired}).core == core &&
                        net.transition(TransitionId{fired}).priority == cutoff &&
                        std::find(chosen.begin(), chosen.end(), fired) == chosen.end())
                    {
                        chosen.push_back(fired);
                        ++added;
                    }
                    for (const std::size_t t : rem)
                    {
                        if (added >= slots_left)
                        {
                            break;
                        }
                        if (net.transition(TransitionId{t}).priority == cutoff &&
                            std::find(chosen.begin(), chosen.end(), t) == chosen.end())
                        {
                            chosen.push_back(t);
                            ++added;
                        }
                    }
                }
            }

            for (const std::size_t t : chosen)
            {
                active_now.push_back(t);
                if (t == fired)
                {
                    fired_is_active = true;
                }
            }
        }

        if (!fired_is_active)
        {
            return result; // blocked by higher-priority or non-suspendable transitions on its core
        }
        std::sort(active_now.begin(), active_now.end());

        for (const std::size_t active_t : active_now)
        {
            active_steps[active_t].push_back(static_cast<int>(step));
        }

        // Strong time semantics: no active transition can overshoot its static latest bound.
        for (const std::size_t active_t : active_now)
        {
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

        // Fire transition and update clock persistence under intermediate-marking semantics.
        const petri::Marking next_marking = net.fire(marking, TransitionId{fired});
        active_steps[fired].clear();
        for (std::size_t t = 0; t < n_trans; ++t)
        {
            if (t == fired)
            {
                continue;
            }
            if (!net.is_enabled(next_marking, TransitionId{t}) ||
                !net.is_persistently_enabled(marking, TransitionId{fired}, TransitionId{t}))
            {
                active_steps[t].clear();
            }
        }
        prev_active.clear();
        for (const std::size_t t : active_now)
        {
            if (t != fired && net.is_enabled(next_marking, TransitionId{t}) &&
                net.is_persistently_enabled(marking, TransitionId{fired}, TransitionId{t}))
            {
                prev_active.push_back(t);
            }
        }
        marking = next_marking;
    }

    // Objective: sum of step durations in the response window.
    if ((release_step.has_value() && *release_step >= steps) ||
        (completion_step.has_value() && *completion_step >= steps))
    {
        return result;
    }
    const std::size_t obj_start = release_step.has_value() ? (*release_step + 1) : 0;
    const std::size_t obj_end = completion_step.has_value() ? (*completion_step + 1) : steps;
    if (obj_start > obj_end || obj_end > steps)
    {
        return result;
    }
    base.obj.assign(steps, 0.0);
    for (std::size_t s = obj_start; s < obj_end; ++s)
    {
        base.obj[s] = 1.0;
    }

    const auto [min_sol, max_sol] = solve_linear_program_min_max(base);
    if (min_sol.solver_error)
    {
        result.solver_error = true;
        return result;
    }
    if (min_sol.infeasible)
    {
        return result;
    }
    if (!min_sol.optimal || min_sol.primal.size() < steps)
    {
        result.solver_error = true;
        return result;
    }
    result.min_response = min_sol.objective;

    if (max_sol.optimal && max_sol.primal.size() >= steps)
    {
        result.feasible = true;
        result.max_response = max_sol.objective;
        result.step_durations = max_sol.primal;
    }
    else if (max_sol.unbounded)
    {
        result.feasible = true;
        result.unbounded = true;
        result.max_response = std::numeric_limits<double>::infinity();
        result.step_durations = min_sol.primal;
    }
    else
    {
        result.solver_error = true;
        return result;
    }
    return result;
}

PathTimingResult solve_scg_window_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                     const lower::LoweringTrace *trace, std::size_t start_compact_id,
                                     const std::vector<ScgPathStep> &steps, std::size_t window_start,
                                     const std::vector<double> &step_weights, bool solve_min, bool solve_max,
                                     std::span<const engine::SCVertex> compact_to_vertex)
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

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, start_compact_id, steps, std::nullopt,
                                             compact_to_vertex);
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

    if (solve_min && solve_max)
    {
        const auto [min_sol, max_sol] = solve_linear_program_min_max(base);
        if (min_sol.solver_error)
        {
            result.solver_error = true;
            return result;
        }
        if (min_sol.infeasible)
        {
            return result;
        }
        if (!min_sol.optimal || min_sol.primal.size() < n_steps)
        {
            result.solver_error = true;
            return result;
        }
        result.feasible = true;
        result.min_response = min_sol.objective;
        if (max_sol.optimal && max_sol.primal.size() >= n_steps)
        {
            result.max_response = max_sol.objective;
            result.step_durations.assign(max_sol.primal.begin(), max_sol.primal.begin() + n_steps);
        }
        else if (max_sol.unbounded)
        {
            result.unbounded = true;
            result.max_response = std::numeric_limits<double>::infinity();
            result.step_durations.assign(min_sol.primal.begin(), min_sol.primal.begin() + n_steps);
        }
        else
        {
            result.feasible = false;
            result.solver_error = true;
        }
        return result;
    }

    if (solve_min)
    {
        base.maximize = false;
        const SolveResult min_sol = solve_linear_program(base);
        if (min_sol.solver_error)
        {
            result.solver_error = true;
            return result;
        }
        if (min_sol.infeasible)
        {
            return result;
        }
        if (!min_sol.optimal || min_sol.primal.size() < n_steps)
        {
            result.solver_error = true;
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
        if (max_sol.optimal && max_sol.primal.size() >= n_steps)
        {
            result.feasible = true;
            result.max_response = max_sol.objective;
            result.step_durations.assign(max_sol.primal.begin(), max_sol.primal.begin() + n_steps);
        }
        else if (max_sol.unbounded)
        {
            base.maximize = false;
            const SolveResult min_sol = solve_linear_program(base);
            if (min_sol.solver_error)
            {
                result.feasible = false;
                result.solver_error = true;
                return result;
            }
            if (min_sol.infeasible)
            {
                result.feasible = false;
                return result;
            }
            if (!min_sol.optimal || min_sol.primal.size() < n_steps)
            {
                result.feasible = false;
                result.solver_error = true;
                return result;
            }
            result.min_response = min_sol.objective;
            result.feasible = true;
            result.unbounded = true;
            result.max_response = std::numeric_limits<double>::infinity();
            result.step_durations.assign(min_sol.primal.begin(), min_sol.primal.begin() + n_steps);
        }
        else if (max_sol.infeasible)
        {
            result.feasible = false;
        }
        else
        {
            result.feasible = false;
            result.solver_error = true;
        }
    }
    return result;
}

bool verify_periodic_cycle_replay(const petri::Net &net, const engine::ZoneGraph &graph,
                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                  const std::vector<ScgPathStep> &prefix_steps,
                                  const std::vector<double> &prefix_durations,
                                  const std::vector<ScgPathStep> &cycle_steps,
                                  const std::vector<double> &cycle_durations, std::size_t unrolls,
                                  std::span<const engine::SCVertex> provided_c2v)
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

    std::vector<engine::SCVertex> owned_c2v;
    std::span<const engine::SCVertex> compact_to_vertex = provided_c2v;
    if (compact_to_vertex.empty())
    {
        owned_c2v = build_compact_to_vertex_map(graph);
        compact_to_vertex = owned_c2v;
    }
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
    for (const std::size_t t : initial_state.struct_enabled)
    {
        if (t >= n_trans)
        {
            continue;
        }
        const int cidx = initial_state.exec_index(t);
        if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
        {
            exec_clock[t] = static_cast<double>(initial_state.zone.get_constraint(static_cast<std::size_t>(cidx), 0));
            exec_active[t] = true;
        }
        else
        {
            exec_active[t] = true;
        }
    }

    const std::size_t n_tasks = trace != nullptr ? trace->tasks.size() : 0;
    std::vector<int> task_of_trans(n_trans, -1);
    std::vector<tdg::SchedulePolicy> task_policy(n_tasks, tdg::SchedulePolicy::Fixed);
    std::vector<std::size_t> job_clock_tasks;
    if (trace != nullptr)
    {
        for (std::size_t ti = 0; ti < n_tasks; ++ti)
        {
            const tdg::SchedulePolicy cp = trace->policy_for_core(trace->tasks[ti].core);
            task_policy[ti] = cp;
            if (!trace->tasks[ti].is_isr && is_dynamic_job_clock_policy(cp))
            {
                job_clock_tasks.push_back(ti);
            }
            for (const TransitionId tid : trace->tasks[ti].all_transitions)
            {
                if (tid.index() < n_trans)
                {
                    task_of_trans[tid.index()] = static_cast<int>(ti);
                }
            }
        }
        assign_recovery_task_owners(net, task_of_trans);
    }
    std::vector<double> job_clock(n_tasks, 0.0);
    std::vector<bool> job_active(n_tasks, false);
    for (const std::size_t ti : job_clock_tasks)
    {
        const tdg::SchedulePolicy cp = task_policy[ti];
        const int cidx =
            (cp == tdg::SchedulePolicy::Llf) ? initial_state.laxity_index(ti) : initial_state.release_index(ti);
        if (cidx > 0 && static_cast<std::size_t>(cidx) < n_clocks)
        {
            job_clock[ti] = static_cast<double>(initial_state.zone.get_constraint(static_cast<std::size_t>(cidx), 0));
            job_active[ti] = true;
        }
        else if (task_is_in_flight_marking(trace->tasks[ti], initial_state.marking))
        {
            job_active[ti] = true;
            if (cp == tdg::SchedulePolicy::Llf)
            {
                job_clock[ti] = static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline);
            }
        }
    }

    constexpr double kTol = 1e-5;
    bool has_prev_step = false;
    const std::vector<std::size_t> *prev_struct_enabled = nullptr;
    const std::vector<std::size_t> *prev_priority_enabled = nullptr;
    const std::vector<std::size_t> *prev_interrupted_running = nullptr;
    const std::vector<int> *prev_marking = nullptr;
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

        if (!job_clock_tasks.empty())
        {
            std::unordered_map<int, std::size_t> active_on_core_count;
            for (const std::size_t active_t : src_disc.priority_enabled)
            {
                const int active_core = net.transition(TransitionId{active_t}).core;
                if (active_core >= 0)
                {
                    ++active_on_core_count[active_core];
                }
            }
            const engine::SCVertex src_v = compact_to_vertex[st.source_compact_id];
            for (const std::size_t active_t : src_disc.priority_enabled)
            {
                const int ti_raw = task_of_trans[active_t];
                if (ti_raw < 0)
                {
                    continue;
                }
                const std::size_t winner_ti = static_cast<std::size_t>(ti_raw);
                if (trace->tasks[winner_ti].is_isr)
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = task_policy[winner_ti];
                if (!is_dynamic_job_clock_policy(cp))
                {
                    continue;
                }
                if (net.transition(TransitionId{active_t}).core != trace->tasks[winner_ti].core)
                {
                    continue;
                }
                const int core = trace->tasks[winner_ti].core;
                const std::size_t core_active_cnt = active_on_core_count[core];
                const std::size_t cap_slots = static_cast<std::size_t>(std::max(1, net.parallelism_of_core(core)));
                const auto &active_tr = net.transition(TransitionId{active_t});
                const int active_latest = active_tr.time_interval.effective_latest();
                const bool concrete_force_completed =
                    core_active_cnt > cap_slots && active_latest > 0 && active_latest != kInfTime &&
                    !active_tr.recovery_for.has_value() &&
                    std::abs(exec_clock[active_t] - static_cast<double>(active_latest)) <= kTol;
                if (concrete_force_completed ||
                    is_force_completed_at_vertex(net, graph, src_v, src_disc, active_t, core_active_cnt, core))
                {
                    continue;
                }
                const bool continued_from_prev =
                    has_prev_step && prev_marking != nullptr && prev_fired < n_trans &&
                    net.is_persistently_enabled(*prev_marking, TransitionId{prev_fired}, TransitionId{active_t}) &&
                    ((prev_priority_enabled != nullptr && contains_sorted(*prev_priority_enabled, active_t)) ||
                     (prev_interrupted_running != nullptr && contains_sorted(*prev_interrupted_running, active_t)));
                const bool running_at_start = !has_prev_step && exec_clock[active_t] > kTol;
                if (cp == tdg::SchedulePolicy::Fifo)
                {
                    const bool winner_at_entry = task_at_entry_marking(trace->tasks[winner_ti], src_disc.marking);
                    if (continued_from_prev || running_at_start || !winner_at_entry)
                    {
                        continue;
                    }
                }
                else if (cp == tdg::SchedulePolicy::Llf && continued_from_prev && prev_priority_enabled != nullptr &&
                         contains_sorted(*prev_priority_enabled, active_t) && prev_struct_enabled != nullptr &&
                         prev_fired < n_trans && net.transition(TransitionId{prev_fired}).core != core &&
                         core_task_enabled_unchanged(net, task_of_trans, *trace, core, *prev_struct_enabled,
                                                     src_disc.struct_enabled))
                {
                    continue;
                }
                else if (!net.transition(TransitionId{active_t}).suspendable &&
                         (continued_from_prev || running_at_start))
                {
                    continue;
                }
                for (const std::size_t other_ti : job_clock_tasks)
                {
                    if (other_ti == winner_ti || trace->tasks[other_ti].core != core)
                    {
                        continue;
                    }
                    if (!task_is_in_flight_marking(trace->tasks[other_ti], src_disc.marking) ||
                        !task_has_struct_enabled_on_core(trace->tasks[other_ti], net, src_disc.struct_enabled))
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
        if (!job_clock_tasks.empty())
        {
            std::vector<char> executing_task(n_tasks, 0);
            for (const std::size_t act_t : src_disc.priority_enabled)
            {
                const int ti = task_of_trans[act_t];
                if (ti >= 0 && net.transition(TransitionId{act_t}).core >= 0)
                {
                    executing_task[static_cast<std::size_t>(ti)] = 1;
                }
            }
            for (const std::size_t ti : job_clock_tasks)
            {
                if (!job_active[ti])
                {
                    continue;
                }
                const tdg::SchedulePolicy cp = task_policy[ti];
                if (cp == tdg::SchedulePolicy::Edf || cp == tdg::SchedulePolicy::Fifo ||
                    (cp == tdg::SchedulePolicy::Llf && !executing_task[ti]))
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
        for (const std::size_t u : src_disc.struct_enabled)
        {
            if (u != fired && (!contains_sorted(dst_disc.struct_enabled, u) ||
                               !net.is_persistently_enabled(src_disc.marking, TransitionId{fired}, TransitionId{u})))
            {
                exec_clock[u] = 0.0;
                exec_active[u] = false;
            }
        }
        for (const std::size_t u : dst_disc.struct_enabled)
        {
            if (u == fired)
            {
                continue;
            }
            bool reset_restart = false;
            if (trace != nullptr && net.transition(TransitionId{u}).suspendable &&
                !contains_sorted(dst_disc.priority_enabled, u))
            {
                const int u_ti = u < task_of_trans.size() ? task_of_trans[u] : -1;
                const bool u_is_isr = u_ti >= 0 && static_cast<std::size_t>(u_ti) < trace->tasks.size() &&
                                      trace->tasks[static_cast<std::size_t>(u_ti)].is_isr;
                if (!u_is_isr)
                {
                    const tdg::SchedulePolicy eff_pol = trace->policy_for_core(net.transition(TransitionId{u}).core);
                    if (eff_pol == tdg::SchedulePolicy::FixedRestart)
                    {
                        reset_restart = true;
                    }
                }
            }
            if (reset_restart || !exec_active[u])
            {
                exec_clock[u] = 0.0;
                exec_active[u] = true;
            }
        }
        for (const std::size_t ti : job_clock_tasks)
        {
            const bool was_in = task_is_in_flight_marking(trace->tasks[ti], src_disc.marking);
            const bool now_in = task_is_in_flight_marking(trace->tasks[ti], dst_disc.marking);
            if (!now_in)
            {
                job_clock[ti] = 0.0;
                job_active[ti] = false;
            }
            else if (!was_in || is_task_release_transition(trace->tasks[ti], fired) ||
                     is_task_completion_transition(trace->tasks[ti], fired))
            {
                job_clock[ti] = (task_policy[ti] == tdg::SchedulePolicy::Llf)
                                    ? static_cast<double>(trace->tasks[ti].wcet - trace->tasks[ti].deadline)
                                    : 0.0;
                job_active[ti] = true;
            }
        }
        has_prev_step = true;
        prev_struct_enabled = &src_disc.struct_enabled;
        prev_priority_enabled = &src_disc.priority_enabled;
        prev_interrupted_running = &src_disc.interrupted_running;
        prev_marking = &src_disc.marking;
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
        for (const std::size_t ti : job_clock_tasks)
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

    return true;
}

PeriodicCycleLpResult solve_scg_periodic_cycle_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                                  const std::vector<ScgPathStep> &prefix_steps,
                                                  const std::vector<ScgPathStep> &cycle_steps,
                                                  const std::vector<double> &cycle_weights,
                                                  std::span<const engine::SCVertex> provided_c2v,
                                                  const std::vector<std::size_t> &prior_active_indices,
                                                  const std::vector<std::size_t> &zero_merge_indices)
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

    std::vector<engine::SCVertex> owned_c2v;
    std::span<const engine::SCVertex> compact_to_vertex = provided_c2v;
    if (compact_to_vertex.empty())
    {
        owned_c2v = build_compact_to_vertex_map(graph);
        compact_to_vertex = owned_c2v;
    }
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

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, initial_compact_id, full_steps, anchor_step,
                                             compact_to_vertex);
    if (!ctx.valid)
    {
        return result;
    }

    for (const std::size_t s : zero_merge_indices)
    {
        if (s >= ctx.n_steps)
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

    if (!prior_active_indices.empty())
    {
        SparseRow prior_row;
        prior_row.cols.reserve(prior_active_indices.size());
        prior_row.coeffs.assign(prior_active_indices.size(), 1.0);
        for (const std::size_t s : prior_active_indices)
        {
            if (s >= ctx.n_steps)
            {
                return result;
            }
            prior_row.cols.push_back(static_cast<int>(s));
        }
        prior_row.lower = 1e-4;
        ctx.lp.rows.push_back(std::move(prior_row));
    }

    const auto &anchor_disc = graph.discrete(compact_to_vertex[anchor_id]);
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
    if (ctx.has_job_clock)
    {
        for (std::size_t ti = 0; ti < ctx.n_tasks; ++ti)
        {
            if (is_dynamic_job_clock_policy(ctx.task_policy[ti]) &&
                task_is_in_flight_marking(trace->tasks[ti], anchor_disc.marking))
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

    auto compute_dynamic_unbounded_cap = [](const LinearProgram &prog) -> double {
        double max_finite = 1.0;
        for (double b : prog.col_lower)
        {
            if (std::isfinite(b))
            {
                max_finite = std::max(max_finite, std::fabs(b));
            }
        }
        for (double b : prog.col_upper)
        {
            if (std::isfinite(b))
            {
                max_finite = std::max(max_finite, std::fabs(b));
            }
        }
        for (const SparseRow &row : prog.rows)
        {
            if (std::isfinite(row.lower))
            {
                max_finite = std::max(max_finite, std::fabs(row.lower));
            }
            if (std::isfinite(row.upper))
            {
                max_finite = std::max(max_finite, std::fabs(row.upper));
            }
        }
        return std::max(1e6, 100.0 * max_finite * static_cast<double>(std::max<std::size_t>(1, prog.num_vars)));
    };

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
        cap_row.upper = compute_dynamic_unbounded_cap(ctx.lp);
        ctx.lp.rows.push_back(std::move(cap_row));
        sol = solve_linear_program(ctx.lp);
    }
    if (sol.solver_error || (!sol.optimal && !sol.infeasible))
    {
        result.solver_error = true;
        return result;
    }
    if (sol.infeasible)
    {
        return result;
    }
    if (sol.primal.size() < ctx.n_steps)
    {
        result.solver_error = true;
        return result;
    }
    if (sol.objective <= 1e-6)
    {
        return result;
    }

    double prior_service = 0.0;
    if (!prior_active_indices.empty())
    {
        for (const std::size_t s : prior_active_indices)
        {
            prior_service += std::max(0.0, sol.primal[s]);
        }
        if (prior_service <= 1e-6)
        {
            return result;
        }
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
                                      cycle_steps, cycle_durations, 3, compact_to_vertex))
    {
        return result;
    }

    result.certified = true;
    result.cycle_duration = cycle_dur;
    result.prior_service = prior_service;
    result.prefix_durations = std::move(prefix_durations);
    result.cycle_durations = std::move(cycle_durations);
    return result;
}

SuspensionEpisodeLpResult solve_scg_suspension_episode_lp(
    const petri::Net &net, const engine::ZoneGraph &graph, const lower::LoweringTrace *trace,
    std::size_t start_compact_id, const std::vector<ScgPathStep> &steps,
    const std::vector<std::size_t> &prior_active_indices, const std::vector<std::size_t> &episode_offcore_indices,
    const std::vector<std::size_t> &zero_merge_indices, std::optional<double> threshold,
    std::span<const engine::SCVertex> compact_to_vertex)
{
    SuspensionEpisodeLpResult result;
    const std::size_t n_steps = steps.size();
    if (n_steps == 0 || prior_active_indices.empty() || episode_offcore_indices.empty())
    {
        return result;
    }

    ScgPathLpContext ctx = build_scg_path_lp(net, graph, trace, start_compact_id, steps, std::nullopt,
                                             compact_to_vertex);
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

    auto solve_capped_if_unbounded = [&](const LinearProgram &prog) -> SolveResult {
        SolveResult sol = solve_linear_program(prog);
        if (sol.unbounded)
        {
            LinearProgram capped = prog;
            double max_finite = 1.0;
            for (double b : prog.col_lower)
            {
                if (std::isfinite(b))
                {
                    max_finite = std::max(max_finite, std::fabs(b));
                }
            }
            for (double b : prog.col_upper)
            {
                if (std::isfinite(b))
                {
                    max_finite = std::max(max_finite, std::fabs(b));
                }
            }
            for (const SparseRow &row : prog.rows)
            {
                if (std::isfinite(row.lower))
                {
                    max_finite = std::max(max_finite, std::fabs(row.lower));
                }
                if (std::isfinite(row.upper))
                {
                    max_finite = std::max(max_finite, std::fabs(row.upper));
                }
            }
            SparseRow cap_row;
            cap_row.cols.reserve(n_steps);
            cap_row.coeffs.assign(n_steps, 1.0);
            for (std::size_t s = 0; s < n_steps; ++s)
            {
                cap_row.cols.push_back(static_cast<int>(s));
            }
            cap_row.upper =
                std::max(1e6, 100.0 * max_finite * static_cast<double>(std::max<std::size_t>(1, prog.num_vars)));
            capped.rows.push_back(std::move(cap_row));
            sol = solve_linear_program(capped);
        }
        return sol;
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
    if (opt_w.solver_error || (!opt_w.optimal && !opt_w.infeasible && !opt_w.unbounded))
    {
        result.solver_error = true;
        return result;
    }
    if (opt_w.infeasible)
    {
        return result;
    }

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
        const SolveResult sol_h = solve_capped_if_unbounded(lp_h);
        if (sol_h.solver_error || (!sol_h.optimal && !sol_h.infeasible))
        {
            result.solver_error = true;
            return result;
        }
        if (sol_h.optimal && sol_h.objective > 1e-6 && sol_h.primal.size() >= n_steps)
        {
            result.feasible = true;
            result.unbounded = true;
            result.max_duration = std::numeric_limits<double>::infinity();
            result.witness_duration = std::numeric_limits<double>::infinity();
            result.prior_service = sol_h.objective;
            result.attainment = "unbounded";
            result.step_durations.assign(sol_h.primal.begin(),
                                         sol_h.primal.begin() + static_cast<std::ptrdiff_t>(n_steps));
        }
        return result;
    }

    if (opt_w.primal.size() < n_steps)
    {
        result.solver_error = true;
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
    const SolveResult sol_pos = solve_capped_if_unbounded(lp_h);
    if (sol_pos.solver_error || (!sol_pos.optimal && !sol_pos.infeasible))
    {
        result.solver_error = true;
        return result;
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
    const SolveResult sol_att = solve_capped_if_unbounded(lp_att);
    if (sol_att.solver_error || (!sol_att.optimal && !sol_att.infeasible))
    {
        result.solver_error = true;
        return result;
    }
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
    // so the witness strictly satisfies H_before > 1e-8 while exceeding `threshold` if w_opt > threshold.
    const double w_at_pos = sum_indices(sol_pos.primal, episode_offcore_indices);
    const double gap = std::max(1e-9, w_opt - w_at_pos);
    const double min_lambda_for_pos = std::min(0.5, 1e-6 / std::max(1e-9, sol_pos.objective));
    double lambda = std::max(1e-4, min_lambda_for_pos);
    if (threshold.has_value() && w_opt > *threshold + 1e-9)
    {
        const double max_lambda_above_thr = (w_opt - *threshold) / (2.0 * gap);
        lambda = std::clamp(max_lambda_above_thr, std::min(min_lambda_for_pos, max_lambda_above_thr), 0.5);
        lambda = std::max(lambda, 1e-7);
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
