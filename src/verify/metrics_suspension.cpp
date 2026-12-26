/// @file metrics_suspension.cpp
/// @brief Continuous post-service suspension duration verification over P-TPN ZoneGraphs.
///
/// Key formal invariants:
/// - Distinguishes genuine post-service preemption (`H_before > 0`) from pure pre-service
///   waiting (`H_before == 0`) via `solve_scg_suspension_episode_lp`.
/// - Zero-duration merged re-preemption traversal (`dfs_zero_merge`) verifies intermediate-
///   marking persistence (`net_.is_persistently_enabled`) so clock resets across newly
///   enabled jobs are never falsely merged into a single suspension episode.
/// - Fails closed (`budget_exhausted = true`, `verdict = Undecided`) whenever any LP query
///   returns `solver_error == true` or hits prefix/zero-merge/LP-query caps.

#include "verify/metrics.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "engine/state_class.h"
#include "verify/path_witness_lp.h"

namespace ptpn::verify
{

namespace
{

constexpr std::size_t kMaxSuspPrefixes = 16;
constexpr std::size_t kMaxSuspPrefixDepth = 32;
constexpr std::size_t kMaxZeroMergesPerEpisode = 8;

struct SuspPrefixCandidate
{
    std::size_t initial_id = 0;
    std::vector<ScgPathStep> steps;
    std::vector<std::size_t> prior_active_indices;
};

bool has_positive_prior_service(const engine::DiscreteLayout *layout, const engine::ZoneGraph &graph, std::size_t scv,
                                std::size_t t)
{
    if (layout == nullptr)
    {
        return false;
    }
    if (layout->observer_phase >= 1 && engine::contains(layout->struct_enabled, t))
    {
        return true;
    }
    if (t >= layout->exec_clock_of_transition.size())
    {
        return false;
    }
    const int cidx = layout->exec_clock_of_transition[t];
    if (cidx <= 0)
    {
        return false;
    }
    const std::size_t dim = graph.zone_dim(static_cast<engine::SCVertex>(scv));
    const int *z = graph.zone_data(static_cast<engine::SCVertex>(scv));
    if (z == nullptr || static_cast<std::size_t>(cidx) >= dim)
    {
        return false;
    }
    return z[static_cast<std::size_t>(cidx) * dim] > 0;
}

int read_susp_clock_entry_ub(const engine::DiscreteLayout *layout, const engine::ZoneGraph &graph, std::size_t scv,
                             std::size_t t)
{
    if (layout == nullptr || t >= layout->susp_clock_of_transition.size())
    {
        return -1;
    }
    const int widx = layout->susp_clock_of_transition[t];
    if (widx <= 0)
    {
        return -1;
    }
    const std::size_t dim = graph.zone_dim(static_cast<engine::SCVertex>(scv));
    const int *z = graph.zone_data(static_cast<engine::SCVertex>(scv));
    if (z == nullptr || static_cast<std::size_t>(widx) >= dim)
    {
        return -1;
    }
    return z[static_cast<std::size_t>(widx) * dim];
}

std::string trans_name(const petri::Net &net, std::size_t tid)
{
    return tid < net.num_transitions() ? net.transition(TransitionId{tid}).name : ("T" + std::to_string(tid));
}

std::vector<WitnessStep> make_witness_steps(const petri::Net &net, const std::vector<ScgPathStep> &steps,
                                            const std::vector<double> &durations)
{
    std::vector<WitnessStep> out;
    out.reserve(steps.size());
    for (std::size_t i = 0; i < steps.size(); ++i)
    {
        const double d = i < durations.size() ? durations[i] : 0.0;
        out.push_back(WitnessStep{trans_name(net, steps[i].transition_id), d});
    }
    return out;
}

bool contains_index(const std::vector<std::size_t> &vec, std::size_t val)
{
    return std::find(vec.begin(), vec.end(), val) != vec.end();
}

} // namespace

void MetricsAnalyzer::compute_suspension_metrics(MetricsReport &report)
{
    report.suspension_clocks_projected = suspension_clocks_projected_;
    report.peak_projected_suspension_dims = 0;
    report.peak_kept_suspension_dims = 0;
    report.states_with_projected_suspension = 0;

    for (std::size_t v = 0; v < graph_.num_vertices(); ++v)
    {
        const engine::DiscreteLayout &layout = graph_.discrete(static_cast<engine::SCVertex>(v));
        std::size_t projected = 0;
        std::size_t kept = 0;
        for (const std::size_t t : layout.suspended)
        {
            if (t < layout.susp_clock_of_transition.size() && layout.susp_clock_of_transition[t] > 0)
            {
                ++kept;
            }
            else
            {
                ++projected;
            }
        }
        report.peak_projected_suspension_dims = std::max(report.peak_projected_suspension_dims, projected);
        report.peak_kept_suspension_dims = std::max(report.peak_kept_suspension_dims, kept);
        if (projected > 0)
        {
            ++report.states_with_projected_suspension;
        }
    }

    const bool any_model_susp_bound = std::any_of(
        tasks_.begin(), tasks_.end(), [](const TaskTopology &topo) { return topo.max_suspension.has_value(); });
    if (!check_max_suspension_ && !any_model_susp_bound)
    {
        return;
    }

    std::unordered_map<std::string, const TaskTopology *> topo_by_name;
    for (const TaskTopology &topo : tasks_)
    {
        topo_by_name.emplace(topo.name, &topo);
    }

    std::vector<std::size_t> initial_compacts;
    initial_compacts.reserve(initial_vertices_.size());
    for (engine::SCVertex iv : initial_vertices_)
    {
        if (iv < graph_.num_vertices())
        {
            initial_compacts.push_back(graph_.compact_vertex(iv).id);
        }
    }
    if (initial_compacts.empty() && num_vertices_ > 0)
    {
        initial_compacts.push_back(0);
    }

    bool has_zones = num_vertices_ > 0;
    for (std::size_t sid = 0; sid < num_vertices_ && has_zones; ++sid)
    {
        if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0)
        {
            has_zones = false;
        }
    }

    for (TaskMetrics &tm : report.tasks)
    {
        const auto topo_it = topo_by_name.find(tm.name);
        const std::optional<double> model_threshold =
            (topo_it != topo_by_name.end()) ? topo_it->second->max_suspension : std::nullopt;
        if (check_max_suspension_)
        {
            if (!suspension_focus_task_.empty() && tm.name != suspension_focus_task_)
            {
                if (!model_threshold.has_value())
                {
                    continue;
                }
            }
        }
        else if (!model_threshold.has_value())
        {
            continue;
        }

        const bool cli_applies_to_task =
            check_max_suspension_ && (suspension_focus_task_.empty() || tm.name == suspension_focus_task_);
        const std::optional<double> effective_threshold =
            (cli_applies_to_task && suspension_threshold_.has_value())
                ? (model_threshold.has_value() ? std::optional<double>(std::min(*suspension_threshold_, *model_threshold))
                                               : suspension_threshold_)
                : model_threshold;

        SuspensionMetrics &sm = tm.suspension;
        sm.evaluated = true;
        sm.has_threshold = effective_threshold.has_value();
        sm.threshold = effective_threshold.value_or(0.0);
        sm.prefix_verified = true;

        if (topo_it == topo_by_name.end() || !tm.observed || !has_zones)
        {
            sm.verdict = SuspensionVerdict::Undecided;
            sm.verdict_reason = !has_zones ? "missing_zones" : "not_observed";
            continue;
        }
        const TaskTopology &topo = *topo_it->second;

        bool core_has_isr = false;
        bool core_has_nmi = false;
        if (trace_ != nullptr && topo.core >= 0)
        {
            for (const auto &tt : trace_->tasks)
            {
                if (tt.is_isr && tt.core == topo.core)
                {
                    core_has_isr = true;
                    if (!tt.maskable)
                    {
                        core_has_nmi = true;
                    }
                }
            }
        }
        std::vector<std::size_t> pos_suspendable_execs;
        for (std::size_t t : topo.exec_transitions)
        {
            if (t >= net_.num_transitions())
            {
                continue;
            }
            const auto &tr = net_.transition(TransitionId{t});
            const int lat = tr.time_interval.effective_latest();
            const bool irq_interruptible =
                core_has_isr && (!topo.is_isr || core_has_nmi);
            if ((tr.suspendable || irq_interruptible) && (lat == kInfTime || lat > 0))
            {
                pos_suspendable_execs.push_back(t);
            }
        }

        if (pos_suspendable_execs.empty())
        {
            sm.has_max_continuous_ub = true;
            sm.max_continuous_ub = 0.0;
            sm.has_max_continuous_lb = true;
            sm.max_continuous_lb = 0.0;
            sm.verdict = (!sm.has_threshold || -1e-9 <= sm.threshold) ? SuspensionVerdict::Safe
                                                                       : SuspensionVerdict::Undecided;
            sm.verdict_reason =
                sm.verdict == SuspensionVerdict::Safe ? "no_suspendable_positive_segment" : "negative_threshold";
            continue;
        }

        bool budget_exhausted = false;
        bool has_unverified_cycle = false;
        bool has_unclosed_frontier = false;
        bool raw_infinite = false;
        double max_raw_ub = 0.0;
        bool any_raw_ub = false;

        double best_ub = 0.0;
        bool has_ub = true;
        double best_lb = 0.0;
        bool has_lb = true;

        for (const std::size_t t : pos_suspendable_execs)
        {
            // 1. Dual readout from active suspension clocks w_t when available (--keep-suspension-clocks or observer).
            for (std::size_t u = 0; u < num_vertices_; ++u)
            {
                const engine::DiscreteLayout *dl = discrete_of_[u];
                if (!engine::contains(dl->suspended, t) || !has_positive_prior_service(dl, graph_, scvertex_of_[u], t))
                {
                    continue;
                }
                const int w_entry = read_susp_clock_entry_ub(dl, graph_, scvertex_of_[u], t);
                if (w_entry < 0)
                {
                    continue;
                }
                any_raw_ub = true;
                if (out_edges_[u].empty())
                {
                    if (w_entry == kInfTime)
                    {
                        raw_infinite = true;
                    }
                    else
                    {
                        max_raw_ub = std::max(max_raw_ub, static_cast<double>(w_entry));
                    }
                    continue;
                }
                for (const Edge &e : out_edges_[u])
                {
                    const engine::DiscreteLayout *nxt_dl = discrete_of_[e.target];
                    const bool resets_or_exits = (e.transition_id == static_cast<int>(t)) ||
                                                 engine::contains(nxt_dl->priority_enabled, t) ||
                                                 !engine::contains(nxt_dl->struct_enabled, t);
                    if (!resets_or_exits)
                    {
                        continue;
                    }
                    if (w_entry == kInfTime || is_inf(e.dwell_max))
                    {
                        raw_infinite = true;
                    }
                    else
                    {
                        max_raw_ub = std::max(max_raw_ub, static_cast<double>(w_entry) + static_cast<double>(e.dwell_max));
                    }
                }
            }

            // 2. Collect connected prefixes from initial states to post-service suspended entry vertices.
            std::unordered_map<std::size_t, std::vector<SuspPrefixCandidate>> prefixes_by_entry;
            bool prefix_limit_hit = false;
            struct PrefNode
            {
                std::size_t v = 0;
                std::size_t initial_id = 0;
                std::vector<ScgPathStep> steps;
                std::vector<std::size_t> prior_active;
                bool seen_prev_suspended = false;
            };
            std::queue<PrefNode> pq;
            std::map<std::pair<std::size_t, bool>, std::size_t> visit_count;
            for (std::size_t init_id : initial_compacts)
            {
                if (init_id < num_vertices_)
                {
                    pq.push(PrefNode{init_id, init_id, {}, {}, false});
                }
            }
            while (!pq.empty())
            {
                PrefNode cur = std::move(pq.front());
                pq.pop();

                const engine::DiscreteLayout *cur_dl = discrete_of_[cur.v];
                const bool cur_off = engine::contains(cur_dl->suspended, t);
                const bool cur_on = engine::contains(cur_dl->priority_enabled, t);

                if (cur_off && !cur.seen_prev_suspended && !cur.prior_active.empty() &&
                    has_positive_prior_service(cur_dl, graph_, scvertex_of_[cur.v], t))
                {
                    auto &bucket = prefixes_by_entry[cur.v];
                    if (bucket.size() < kMaxSuspPrefixes)
                    {
                        bucket.push_back(SuspPrefixCandidate{cur.initial_id, cur.steps, cur.prior_active});
                    }
                    else
                    {
                        prefix_limit_hit = true;
                    }
                }

                if (cur.steps.size() >= kMaxSuspPrefixDepth)
                {
                    prefix_limit_hit = true;
                    continue;
                }

                for (const Edge &e : out_edges_[cur.v])
                {
                    const bool fired_self = (e.transition_id == static_cast<int>(t));
                    const engine::DiscreteLayout *nxt_dl = discrete_of_[e.target];
                    const bool still_enabled =
                        !fired_self && engine::contains(nxt_dl->struct_enabled, t) && e.transition_id >= 0 &&
                        net_.is_persistently_enabled(cur_dl->marking,
                                                     TransitionId{static_cast<std::size_t>(e.transition_id)},
                                                     TransitionId{t});
                    bool reset_on_preempt = false;
                    if (still_enabled && trace_ != nullptr && !topo.is_isr &&
                        net_.transition(TransitionId{t}).suspendable &&
                        !engine::contains(nxt_dl->priority_enabled, t))
                    {
                        reset_on_preempt =
                            trace_->policy_for_core(net_.transition(TransitionId{t}).core) ==
                            tdg::SchedulePolicy::FixedRestart;
                    }
                    std::vector<std::size_t> next_prior = cur.prior_active;
                    if (!still_enabled || reset_on_preempt)
                    {
                        next_prior.clear();
                    }
                    else if (cur_on && (is_inf(e.dwell_max) || e.dwell_max > 0))
                    {
                        next_prior.push_back(cur.steps.size());
                    }

                    // Avoid redundant re-exploration of the same vertex + active-history boolean.
                    const bool has_prior = !next_prior.empty();
                    if (++visit_count[{e.target, has_prior}] > kMaxSuspPrefixes)
                    {
                        prefix_limit_hit = true;
                        continue;
                    }
                    // Prevent simple (vertex, has_prior) cycles inside a single prefix search without
                    // marking normal periodic graph back-edges as prefix truncation.
                    bool on_pref = (e.target == cur.initial_id && !has_prior);
                    if (!on_pref)
                    {
                        bool seen_on_path = false;
                        for (std::size_t si = 0; si < cur.steps.size(); ++si)
                        {
                            const bool step_had_prior =
                                !cur.prior_active.empty() && cur.prior_active.front() <= si;
                            if (cur.steps[si].target_compact_id == e.target && step_had_prior == has_prior)
                            {
                                seen_on_path = true;
                                break;
                            }
                        }
                        on_pref = seen_on_path;
                    }
                    if (on_pref)
                    {
                        continue;
                    }

                    PrefNode nxt;
                    nxt.v = e.target;
                    nxt.initial_id = cur.initial_id;
                    nxt.steps = cur.steps;
                    nxt.steps.push_back(ScgPathStep{cur.v, e.target, static_cast<std::size_t>(e.transition_id)});
                    nxt.prior_active = std::move(next_prior);
                    nxt.seen_prev_suspended = cur_off;
                    pq.push(std::move(nxt));
                }
            }

            if (prefix_limit_hit)
            {
                sm.prefix_verified = false;
            }

            // 3. Episode DFS from every suspended post-service vertex v_s reachable with prior service.
            for (const auto &[vs, prefixes] : prefixes_by_entry)
            {
                if (prefixes.empty() || budget_exhausted || sm.permanent_suspension_certified)
                {
                    continue;
                }

                if (out_edges_[vs].empty())
                {
                    has_unclosed_frontier = true;
                    if (graph_truncated_)
                    {
                        sm.max_continuous_ub_infinite = true;
                    }
                    continue;
                }

                std::vector<ScgPathStep> ep_steps;
                std::vector<std::size_t> offcore_rel;
                std::vector<std::size_t> zero_merge_rel;
                std::unordered_map<std::size_t, std::size_t> stack_pos;

                auto evaluate_leaf = [&](bool ongoing, std::size_t merge_count) {
                    (void)merge_count;
                    if (offcore_rel.empty() || budget_exhausted || sm.permanent_suspension_certified)
                    {
                        return;
                    }
                    bool static_inf = false;
                    long long static_ub = 0;
                    for (std::size_t r : offcore_rel)
                    {
                        const ScgPathStep &st = ep_steps[r];
                        for (const Edge &edge : out_edges_[st.source_compact_id])
                        {
                            if (edge.target == st.target_compact_id &&
                                edge.transition_id == static_cast<int>(st.transition_id))
                            {
                                if (is_inf(edge.dwell_max))
                                {
                                    static_inf = true;
                                }
                                else
                                {
                                    static_ub += edge.dwell_max;
                                }
                                break;
                            }
                        }
                    }

                    if (!sm.max_continuous_ub_infinite && !static_inf && static_cast<double>(static_ub) <= best_lb + 1e-6)
                    {
                        return;
                    }

                    bool any_feasible = false;
                    for (const SuspPrefixCandidate &pref : prefixes)
                    {
                        if (sm.lp_queries_used >= lp_query_budget_)
                        {
                            budget_exhausted = true;
                            sm.prefix_verified = false;
                            break;
                        }
                        std::vector<ScgPathStep> full_steps = pref.steps;
                        const std::size_t off_base = full_steps.size();
                        full_steps.insert(full_steps.end(), ep_steps.begin(), ep_steps.end());

                        std::vector<std::size_t> off_abs;
                        off_abs.reserve(offcore_rel.size());
                        for (std::size_t r : offcore_rel)
                        {
                            off_abs.push_back(off_base + r);
                        }
                        std::vector<std::size_t> zm_abs;
                        zm_abs.reserve(zero_merge_rel.size());
                        for (std::size_t r : zero_merge_rel)
                        {
                            zm_abs.push_back(off_base + r);
                        }

                        ++sm.lp_queries_used;
                        const SuspensionEpisodeLpResult lp = solve_scg_suspension_episode_lp(
                            net_, graph_, trace_, pref.initial_id, full_steps, pref.prior_active_indices, off_abs, zm_abs,
                            sm.has_threshold ? std::optional<double>(sm.threshold) : std::nullopt, scvertex_of_);
                        if (lp.solver_error)
                        {
                            budget_exhausted = true;
                            sm.prefix_verified = false;
                            break;
                        }
                        if (!lp.feasible)
                        {
                            continue;
                        }
                        any_feasible = true;
                        if (lp.unbounded)
                        {
                            sm.max_continuous_ub_infinite = true;
                            sm.attainment = "unbounded";
                            SuspensionEpisodeWitness w;
                            w.ongoing = ongoing;
                            w.permanent = true;
                            w.unbounded = true;
                            w.duration = std::numeric_limits<double>::infinity();
                            w.prior_service = lp.prior_service;
                            w.attainment = "unbounded";
                            w.segment_transition = trans_name(net_, t);
                            w.steps = make_witness_steps(net_, full_steps, lp.step_durations);
                            sm.witness = std::move(w);
                            sm.ongoing_violation_found = true;
                            sm.permanent_suspension_certified = true;
                            return;
                        }

                        best_ub = std::max(best_ub, lp.max_duration);
                        if (lp.witness_duration > best_lb + 1e-9 || !sm.witness.has_value())
                        {
                            best_lb = std::max(best_lb, lp.witness_duration);
                            sm.attainment = lp.attainment;
                            SuspensionEpisodeWitness w;
                            w.ongoing = ongoing;
                            w.permanent = false;
                            w.unbounded = false;
                            w.duration = lp.witness_duration;
                            w.prior_service = lp.prior_service;
                            w.attainment = lp.attainment;
                            w.segment_transition = trans_name(net_, t);
                            w.steps = make_witness_steps(net_, full_steps, lp.step_durations);
                            sm.witness = std::move(w);
                        }
                        if (ongoing && (!sm.has_threshold || lp.witness_duration > sm.threshold + 1e-9))
                        {
                            sm.ongoing_violation_found = true;
                        }
                    }

                    if (!any_feasible && budget_exhausted)
                    {
                        if (static_inf)
                        {
                            sm.max_continuous_ub_infinite = true;
                        }
                        else
                        {
                            best_ub = std::max(best_ub, static_cast<double>(static_ub));
                        }
                    }
                };

                auto check_offcore_cycle = [&](std::size_t cyc_rel_start) {
                    bool cycle_pos_ub = false;
                    std::vector<ScgPathStep> cycle_steps;
                    for (std::size_t r = cyc_rel_start; r < ep_steps.size(); ++r)
                    {
                        cycle_steps.push_back(ep_steps[r]);
                        for (const Edge &ce : out_edges_[ep_steps[r].source_compact_id])
                        {
                            if (ce.target == ep_steps[r].target_compact_id &&
                                ce.transition_id == static_cast<int>(ep_steps[r].transition_id) &&
                                (is_inf(ce.dwell_max) || ce.dwell_max > 0))
                            {
                                cycle_pos_ub = true;
                            }
                        }
                    }
                    if (!cycle_pos_ub || cycle_steps.empty())
                    {
                        return;
                    }
                    bool cycle_certified = false;
                    for (const SuspPrefixCandidate &pref : prefixes)
                    {
                        if (sm.lp_queries_used >= lp_query_budget_)
                        {
                            budget_exhausted = true;
                            sm.prefix_verified = false;
                            break;
                        }
                        std::vector<ScgPathStep> pre_cyc = pref.steps;
                        const std::size_t pre_base = pre_cyc.size();
                        pre_cyc.insert(pre_cyc.end(), ep_steps.begin(),
                                       ep_steps.begin() + static_cast<std::ptrdiff_t>(cyc_rel_start));
                        std::vector<std::size_t> zm_abs;
                        zm_abs.reserve(zero_merge_rel.size());
                        for (const std::size_t r : zero_merge_rel)
                        {
                            zm_abs.push_back(pre_base + r);
                        }
                        ++sm.lp_queries_used;
                        const PeriodicCycleLpResult cyc_res = solve_scg_periodic_cycle_lp(
                            net_, graph_, trace_, pref.initial_id, pre_cyc, cycle_steps, {}, scvertex_of_,
                            pref.prior_active_indices, zm_abs);
                        if (cyc_res.solver_error)
                        {
                            budget_exhausted = true;
                            sm.prefix_verified = false;
                            break;
                        }
                        if (cyc_res.certified)
                        {
                            sm.permanent_suspension_certified = true;
                            sm.max_continuous_ub_infinite = true;
                            sm.attainment = "unbounded";
                            sm.ongoing_violation_found = true;
                            SuspensionEpisodeWitness w;
                            w.ongoing = true;
                            w.permanent = true;
                            w.unbounded = true;
                            w.duration = std::numeric_limits<double>::infinity();
                            w.prior_service = cyc_res.prior_service;
                            w.attainment = "unbounded";
                            w.segment_transition = trans_name(net_, t);
                            w.steps = make_witness_steps(net_, pre_cyc, cyc_res.prefix_durations);
                            auto cyc_w = make_witness_steps(net_, cycle_steps, cyc_res.cycle_durations);
                            w.steps.insert(w.steps.end(), cyc_w.begin(), cyc_w.end());
                            sm.witness = std::move(w);
                            cycle_certified = true;
                            break;
                        }
                    }
                    if (!cycle_certified)
                    {
                        has_unverified_cycle = true;
                        sm.max_continuous_ub_infinite = true;
                    }
                };

                std::function<void(std::size_t, std::size_t)> dfs_ep = [&](std::size_t v, std::size_t merge_depth) {
                    if (budget_exhausted || sm.permanent_suspension_certified)
                    {
                        return;
                    }
                    if (out_edges_[v].empty())
                    {
                        has_unclosed_frontier = true;
                        if (graph_truncated_)
                        {
                            sm.max_continuous_ub_infinite = true;
                        }
                        evaluate_leaf(/*ongoing=*/true, merge_depth);
                        return;
                    }

                    for (const Edge &e : out_edges_[v])
                    {
                        if (budget_exhausted || sm.permanent_suspension_certified)
                        {
                            return;
                        }
                        const ScgPathStep step{v, e.target, static_cast<std::size_t>(e.transition_id)};
                        const std::size_t rel_idx = ep_steps.size();
                        ep_steps.push_back(step);
                        offcore_rel.push_back(rel_idx);

                        const engine::DiscreteLayout *nxt_dl = discrete_of_[e.target];
                        const bool fired_self = (e.transition_id == static_cast<int>(t));
                        const bool still_struct =
                            !fired_self && engine::contains(nxt_dl->struct_enabled, t) && e.transition_id >= 0 &&
                            net_.is_persistently_enabled(discrete_of_[v]->marking,
                                                         TransitionId{static_cast<std::size_t>(e.transition_id)},
                                                         TransitionId{t});

                        if (!still_struct)
                        {
                            evaluate_leaf(/*ongoing=*/true, merge_depth);
                            offcore_rel.pop_back();
                            ep_steps.pop_back();
                            continue;
                        }

                        if (engine::contains(nxt_dl->priority_enabled, t))
                        {
                            // Normal resumption at e.target.
                            evaluate_leaf(/*ongoing=*/false, merge_depth);

                            // Check if nxt allows single- or multi-hop zero-duration scheduling
                            // re-preemption (merged episode), including zero-merge chains closing an
                            // off-core permanent suspension cycle.
                            if (!budget_exhausted && !sm.permanent_suspension_certified)
                            {
                                std::unordered_set<std::size_t> zero_vis;
                                std::function<void(std::size_t, std::size_t)> dfs_zero_merge =
                                    [&](std::size_t z_cur, std::size_t z_depth) {
                                        if (budget_exhausted || sm.permanent_suspension_certified)
                                        {
                                            return;
                                        }
                                        for (const Edge &e2 : out_edges_[z_cur])
                                        {
                                            if (budget_exhausted || sm.permanent_suspension_certified)
                                            {
                                                break;
                                            }
                                            if (e2.dwell_min != 0 || e2.transition_id < 0 ||
                                                e2.transition_id == static_cast<int>(t))
                                            {
                                                continue;
                                            }
                                            if (!net_.is_persistently_enabled(
                                                    discrete_of_[z_cur]->marking,
                                                    TransitionId{static_cast<std::size_t>(e2.transition_id)},
                                                    TransitionId{t}))
                                            {
                                                continue;
                                            }
                                            const engine::DiscreteLayout *z_dl = discrete_of_[e2.target];
                                            if (engine::contains(z_dl->suspended, t))
                                            {
                                                const auto cyc_it = stack_pos.find(e2.target);
                                                if (cyc_it != stack_pos.end())
                                                {
                                                    const std::size_t zm_idx = ep_steps.size();
                                                    ep_steps.push_back(ScgPathStep{
                                                        z_cur, e2.target, static_cast<std::size_t>(e2.transition_id)});
                                                    zero_merge_rel.push_back(zm_idx);
                                                    check_offcore_cycle(cyc_it->second);
                                                    zero_merge_rel.pop_back();
                                                    ep_steps.pop_back();
                                                    continue;
                                                }
                                                if (z_depth >= kMaxZeroMergesPerEpisode)
                                                {
                                                    sm.prefix_verified = false;
                                                    continue;
                                                }
                                                const std::size_t zm_idx = ep_steps.size();
                                                ep_steps.push_back(ScgPathStep{
                                                    z_cur, e2.target, static_cast<std::size_t>(e2.transition_id)});
                                                zero_merge_rel.push_back(zm_idx);
                                                stack_pos[e2.target] = ep_steps.size();
                                                dfs_ep(e2.target, z_depth + 1);
                                                stack_pos.erase(e2.target);
                                                zero_merge_rel.pop_back();
                                                ep_steps.pop_back();
                                            }
                                            else if (engine::contains(z_dl->priority_enabled, t))
                                            {
                                                if (z_depth >= kMaxZeroMergesPerEpisode)
                                                {
                                                    sm.prefix_verified = false;
                                                    continue;
                                                }
                                                if (!zero_vis.insert(e2.target).second)
                                                {
                                                    continue;
                                                }
                                                const std::size_t zm_idx = ep_steps.size();
                                                ep_steps.push_back(ScgPathStep{
                                                    z_cur, e2.target, static_cast<std::size_t>(e2.transition_id)});
                                                zero_merge_rel.push_back(zm_idx);
                                                dfs_zero_merge(e2.target, z_depth + 1);
                                                zero_merge_rel.pop_back();
                                                ep_steps.pop_back();
                                                zero_vis.erase(e2.target);
                                            }
                                        }
                                    };
                                zero_vis.insert(e.target);
                                dfs_zero_merge(e.target, merge_depth);
                            }
                            offcore_rel.pop_back();
                            ep_steps.pop_back();
                            continue;
                        }

                        if (engine::contains(nxt_dl->suspended, t))
                        {
                            const auto cyc_it = stack_pos.find(e.target);
                            if (cyc_it != stack_pos.end())
                            {
                                check_offcore_cycle(cyc_it->second);
                                offcore_rel.pop_back();
                                ep_steps.pop_back();
                                continue;
                            }

                            stack_pos[e.target] = ep_steps.size();
                            dfs_ep(e.target, merge_depth);
                            stack_pos.erase(e.target);
                        }

                        offcore_rel.pop_back();
                        ep_steps.pop_back();
                    }
                };

                stack_pos[vs] = 0;
                dfs_ep(vs, 0);
                stack_pos.erase(vs);
            }
        }

        if (any_raw_ub)
        {
            sm.has_raw_clock_ub = !raw_infinite;
            sm.raw_clock_ub = raw_infinite ? std::numeric_limits<double>::infinity() : max_raw_ub;
        }
        sm.has_max_continuous_ub = has_ub && !sm.max_continuous_ub_infinite;
        sm.max_continuous_ub = best_ub;
        sm.has_max_continuous_lb = has_lb;
        sm.max_continuous_lb = best_lb;
        if (sm.attainment == "none" && sm.has_max_continuous_ub && !sm.max_continuous_ub_infinite)
        {
            sm.attainment = "achievable_max";
        }
        sm.raw_vs_merged_discrepancy =
            sm.has_raw_clock_ub && sm.has_max_continuous_lb && (std::fabs(sm.raw_clock_ub - sm.max_continuous_lb) > 1e-6);

        const bool concrete_violation =
            sm.has_threshold && sm.has_max_continuous_lb && sm.witness.has_value() && sm.witness->prior_service > 1e-9 &&
            (sm.witness->unbounded || sm.witness->duration > sm.threshold + 1e-9);

        if (sm.permanent_suspension_certified || concrete_violation)
        {
            sm.verdict = SuspensionVerdict::Violated;
            if (sm.permanent_suspension_certified)
            {
                sm.verdict_reason = "permanent_suspension_certified";
            }
            else if (sm.ongoing_violation_found)
            {
                sm.verdict_reason = "ongoing_threshold_exceeded";
            }
            else
            {
                sm.verdict_reason = "threshold_exceeded_with_witness";
            }
        }
        else if (graph_complete() && !budget_exhausted && !has_unverified_cycle && !has_unclosed_frontier &&
                 sm.prefix_verified && sm.has_max_continuous_ub && !sm.max_continuous_ub_infinite &&
                 (!sm.has_threshold || sm.max_continuous_ub <= sm.threshold + 1e-9))
        {
            sm.verdict = SuspensionVerdict::Safe;
            sm.verdict_reason = sm.has_threshold ? "complete_coverage_within_threshold" : "bounded_suspension";
        }
        else
        {
            sm.verdict = SuspensionVerdict::Undecided;
            if (!graph_complete())
            {
                sm.verdict_reason = "graph_truncated";
            }
            else if (budget_exhausted)
            {
                sm.verdict_reason = "budget_exhausted";
            }
            else if (has_unverified_cycle)
            {
                sm.verdict_reason = "unverified_cycle";
            }
            else if (!sm.prefix_verified)
            {
                sm.verdict_reason = "prefix_unverified";
            }
            else if (has_unclosed_frontier || sm.max_continuous_ub_infinite)
            {
                sm.verdict_reason = "unbounded_or_unclosed_without_witness";
            }
            else
            {
                sm.verdict_reason = "dbm_exceeds_threshold_without_witness";
            }
        }
    }
}

} // namespace ptpn::verify
