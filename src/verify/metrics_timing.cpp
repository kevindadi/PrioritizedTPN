/// @file metrics_timing.cpp
/// @brief Exact polyhedral window LP and raw-DBM timing analysis for tasks and chains.
///
/// Computes formally sound WCRT, BCRT, jitter, interference/blocking/spin-wait,
/// preemption counts, response-time decomposition, and deadline/jitter verdicts
/// over the symbolic State-Class Graph `(ZoneGraph, petri::Net, LoweringTrace)`.
///
/// Key formal invariants:
/// - Fail-closed LP solving: any HiGHS `solver_error` escalates to `budget_exceeded`
///   and never prunes a branch as proven LP-infeasible.
/// - Sound prefix certification: non-initial release windows are verified against
///   concrete prefixes from `find_simple_prefixes`, treating truncated or cyclic
///   prefix search conservatively when no witness certifies reachability/optimality.
/// - Reachable deadlock sinks inside an active timing window prevent certifying a
///   finite upper bound (`has_deadlock_branch -> upper_bound_complete = false`)
///   while preserving `completed_wcrt_ub` / `completed_wcrt_lb` on completed branches.
/// - Causal handoff for `Precedence` chains uses explicit 2-phase tracking
///   (`InFlight` -> `WaitRelease` -> next stage) when `k >= 2`, preventing unrelated
///   earlier jobs of stage `s+1` from spuriously advancing or completing the chain.
/// - Raw-DBM fallback checks `reachable` explicitly (never mapping unreachable
///   completions to `WCRT = 0, Meets`) and refrains from claiming `exact_dbm` or
///   certifying `Misses` from `dwell_min` when stopwatch transitions (`t2 > 0`) exist.

#include "verify/metrics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "verify/path_witness_lp.h"

namespace ptpn::verify
{

namespace
{

struct DPResult
{
    bool reachable = false;
    bool infinite = false;
    long long value = 0;
};

DPResult combine_max(const DPResult &a, const DPResult &b)
{
    if (!a.reachable)
    {
        return b;
    }
    if (!b.reachable)
    {
        return a;
    }
    DPResult r;
    r.reachable = true;
    if (a.infinite || b.infinite)
    {
        r.infinite = true;
    }
    else
    {
        r.value = std::max(a.value, b.value);
    }
    return r;
}

TimeValue to_time(const DPResult &r)
{
    TimeValue t;
    t.infinite = r.infinite;
    t.value = r.value;
    return t;
}

std::string transition_name_or_id(const petri::Net &net, std::size_t transition_id)
{
    return transition_id < net.num_transitions() ? net.transition(TransitionId{transition_id}).name
                                                 : std::string("T") + std::to_string(transition_id);
}

std::vector<std::string> name_scg_steps(const petri::Net &net, const std::vector<ScgPathStep> &steps)
{
    std::vector<std::string> names;
    names.reserve(steps.size());
    for (const ScgPathStep &step : steps)
    {
        names.push_back(transition_name_or_id(net, step.transition_id));
    }
    return names;
}

std::vector<WitnessStep> build_witness_trace_steps(const petri::Net &net, const std::vector<ScgPathStep> &steps,
                                                   const std::vector<double> &durations, std::size_t offset = 0)
{
    std::vector<WitnessStep> out;
    out.reserve(steps.size());
    for (std::size_t i = 0; i < steps.size(); ++i)
    {
        const double dur = (offset + i < durations.size()) ? durations[offset + i] : 0.0;
        out.push_back(WitnessStep{transition_name_or_id(net, steps[i].transition_id), dur});
    }
    return out;
}

std::vector<WitnessStepRecord> build_step_records(const std::vector<ScgPathStep> &steps,
                                                  const std::vector<double> &durations, std::size_t offset = 0)
{
    std::vector<WitnessStepRecord> out;
    out.reserve(steps.size());
    for (std::size_t i = 0; i < steps.size(); ++i)
    {
        const double dur = (offset + i < durations.size()) ? durations[offset + i] : 0.0;
        out.push_back({steps[i].source_compact_id, steps[i].target_compact_id, steps[i].transition_id, dur});
    }
    return out;
}

NonCompletionCertificate build_non_completion_cert(const petri::Net &net, std::size_t initial_id,
                                                   const std::vector<ScgPathStep> &prefix_steps,
                                                   const std::vector<double> &prefix_durations,
                                                   const std::vector<ScgPathStep> &cycle_steps,
                                                   const std::vector<double> &cycle_durations, double cycle_duration)
{
    NonCompletionCertificate cert;
    cert.initial_state = initial_id;
    cert.cycle_duration = cycle_duration;
    cert.prefix.reserve(prefix_steps.size());
    for (std::size_t i = 0; i < prefix_steps.size(); ++i)
    {
        cert.prefix.push_back({prefix_steps[i].transition_id, transition_name_or_id(net, prefix_steps[i].transition_id),
                               i < prefix_durations.size() ? prefix_durations[i] : 0.0});
    }
    cert.cycle.reserve(cycle_steps.size());
    for (std::size_t i = 0; i < cycle_steps.size(); ++i)
    {
        cert.cycle.push_back({cycle_steps[i].transition_id, transition_name_or_id(net, cycle_steps[i].transition_id),
                              i < cycle_durations.size() ? cycle_durations[i] : 0.0});
    }
    return cert;
}

DeadlineVerdict compute_deadline_verdict(bool has_deadline, int deadline, const TimeValue &wcrt,
                                         const TimeValue &wcrt_lb, bool non_completion_certified, bool graph_complete,
                                         bool wcrt_lb_valid, bool infinite_proven, bool upper_bound_complete) noexcept
{
    if (!has_deadline)
    {
        return DeadlineVerdict::Unknown;
    }
    if (infinite_proven || non_completion_certified)
    {
        return DeadlineVerdict::Misses;
    }
    if (wcrt_lb_valid && !wcrt_lb.infinite && wcrt_lb.value > deadline)
    {
        return DeadlineVerdict::Misses;
    }
    if (graph_complete && upper_bound_complete && !wcrt.infinite && wcrt.value <= deadline)
    {
        return DeadlineVerdict::Meets;
    }
    return DeadlineVerdict::Unknown;
}

/// Shortest-hop BFS over the flattened SCG from any release vertex to `target_vertex`,
/// returning `(start_vertex, steps)` so callers can validate the concrete window path.
template <typename EdgeVecT>
std::pair<std::size_t, std::vector<ScgPathStep>> bfs_shortest_scg_steps(
    std::size_t num_vertices, const std::vector<EdgeVecT> &out_edges, const std::vector<std::size_t> &release_states,
    std::size_t target_vertex)
{
    constexpr std::size_t kNoParent = std::numeric_limits<std::size_t>::max();
    if (target_vertex >= num_vertices)
    {
        return {kNoParent, {}};
    }
    std::vector<std::size_t> parent(num_vertices, kNoParent);
    std::vector<std::size_t> parent_transition(num_vertices, 0);
    std::vector<std::size_t> queue;
    queue.reserve(num_vertices);
    for (std::size_t start : release_states)
    {
        if (start < num_vertices && parent[start] == kNoParent)
        {
            parent[start] = start;
            queue.push_back(start);
        }
    }
    bool found = false;
    for (std::size_t head = 0; head < queue.size(); ++head)
    {
        const std::size_t v = queue[head];
        if (v == target_vertex)
        {
            found = true;
            break;
        }
        for (const auto &e : out_edges[v])
        {
            if (e.target >= num_vertices || parent[e.target] != kNoParent)
            {
                continue;
            }
            parent[e.target] = v;
            parent_transition[e.target] = static_cast<std::size_t>(e.transition_id);
            queue.push_back(e.target);
        }
    }
    if (!found)
    {
        return {kNoParent, {}};
    }
    std::vector<ScgPathStep> steps;
    std::size_t v = target_vertex;
    while (parent[v] != v)
    {
        steps.push_back(ScgPathStep{parent[v], v, parent_transition[v]});
        v = parent[v];
    }
    std::reverse(steps.begin(), steps.end());
    return {v, std::move(steps)};
}

/// Translates a `WindowEvalResult` into sound WCRT / completed-branch / evidence fields.
/// Never certifies a finite upper bound or `wcrt_exact` when a reachable deadlock branch,
/// unverified cycle, or LP budget/solver failure occurred.
template <typename MetricT, typename EvalResultT>
void apply_lp_wcrt_fields(MetricT &m, const EvalResultT &res, bool graph_complete, bool exact_flag, bool wcrt_lb_valid,
                          bool &infinite_proven, bool &upper_bound_complete)
{
    m.worst_case_path = res.witness_path;
    m.worst_case_trace = res.witness_trace;
    if (res.has_completing_branch)
    {
        if constexpr (requires { m.has_completing_branch_bounds; })
        {
            m.has_completing_branch_bounds = true;
            m.completing_branch_min = TimeValue{std::max<long long>(m.bcet, res.completing_branch_min), false};
            m.completing_branch_max =
                TimeValue{std::max<long long>(m.completing_branch_min.value, res.completing_branch_max), false};
        }
    }
    if (res.has_verified_lb)
    {
        m.has_completed_wcrt_lb = true;
        m.completed_wcrt_lb = TimeValue{res.verified_lb, false};
    }
    else
    {
        m.has_completed_wcrt_lb = false;
        m.completed_wcrt_lb = TimeValue{0, false};
    }

    if (res.non_completion_certified)
    {
        m.wcrt = TimeValue{0, true};
        m.wcrt_lb = wcrt_lb_valid ? TimeValue{0, true} : TimeValue{0, false};
        m.has_completed_wcrt_ub = false;
        m.completed_wcrt_ub = TimeValue{0, true};
        m.non_completion_certified = true;
        m.non_completion_certificate = res.non_completion_certificate;
        m.wcrt_interval_tight = false;
        m.wcrt_exact = false;
        m.wcrt_evidence = "non_completion_certificate";
        m.undecided_reason.clear();
        infinite_proven = true;
        upper_bound_complete = true;
        return;
    }

    if (res.unbounded_completing)
    {
        m.wcrt = TimeValue{0, true};
        m.wcrt_lb = wcrt_lb_valid ? TimeValue{0, true} : TimeValue{0, false};
        m.has_completed_wcrt_ub = true;
        m.completed_wcrt_ub = TimeValue{0, true};
        m.wcrt_interval_tight = false;
        m.wcrt_exact = false;
        m.wcrt_evidence = "unbounded_completing_path";
        m.undecided_reason.clear();
        infinite_proven = true;
        upper_bound_complete = true;
        return;
    }

    if (res.has_deadlock_branch)
    {
        m.wcrt = TimeValue{0, true};
        m.wcrt_lb = (wcrt_lb_valid && res.has_verified_lb) ? TimeValue{res.verified_lb, false} : TimeValue{0, false};
        if (res.has_upper_bound && !res.budget_exceeded && !res.unverified_cycle)
        {
            m.has_completed_wcrt_ub = true;
            m.completed_wcrt_ub = TimeValue{res.upper_bound, false};
        }
        else
        {
            m.has_completed_wcrt_ub = false;
            m.completed_wcrt_ub = TimeValue{0, true};
        }
        m.wcrt_interval_tight = false;
        m.wcrt_exact = false;
        m.wcrt_evidence = "undecided";
        m.undecided_reason = graph_complete ? "deadlock_branch" : "graph_truncated";
        infinite_proven = false;
        upper_bound_complete = false;
        return;
    }

    if (res.budget_exceeded || res.unverified_cycle)
    {
        m.wcrt = TimeValue{0, true};
        m.wcrt_lb = (wcrt_lb_valid && res.has_verified_lb) ? TimeValue{res.verified_lb, false} : TimeValue{0, false};
        m.has_completed_wcrt_ub = false;
        m.completed_wcrt_ub = TimeValue{0, true};
        m.wcrt_interval_tight = false;
        m.wcrt_exact = false;
        m.wcrt_evidence = "undecided";
        m.undecided_reason = res.budget_exceeded ? "budget_exhausted" : "unverified_cycle";
        infinite_proven = false;
        upper_bound_complete = false;
        return;
    }

    if (!res.has_upper_bound)
    {
        m.wcrt = TimeValue{0, true};
        m.wcrt_lb = (wcrt_lb_valid && res.has_verified_lb) ? TimeValue{res.verified_lb, false} : TimeValue{0, false};
        m.has_completed_wcrt_ub = false;
        m.completed_wcrt_ub = TimeValue{0, true};
        m.wcrt_interval_tight = false;
        m.wcrt_exact = false;
        m.wcrt_evidence = "undecided";
        m.undecided_reason = res.prefix_unverified ? "prefix_unverified" : "no_completion_observed";
        infinite_proven = false;
        upper_bound_complete = false;
        return;
    }

    m.wcrt = TimeValue{res.upper_bound, false};
    m.has_completed_wcrt_ub = true;
    m.completed_wcrt_ub = TimeValue{res.upper_bound, false};
    m.wcrt_lb = (wcrt_lb_valid && res.has_verified_lb) ? TimeValue{res.verified_lb, false} : TimeValue{0, false};
    const bool tight = wcrt_lb_valid && res.has_verified_lb && (res.verified_lb == res.upper_bound);
    m.wcrt_interval_tight = tight;
    m.wcrt_exact = exact_flag && graph_complete && tight && !res.prefix_unverified;
    if (m.wcrt_exact)
    {
        m.wcrt_evidence = "exact_lp";
        m.undecided_reason.clear();
    }
    else
    {
        m.wcrt_evidence = res.has_verified_lb ? "bounded_interval" : "undecided";
        if (!graph_complete)
        {
            m.undecided_reason = "graph_truncated";
        }
        else if (res.prefix_unverified)
        {
            m.undecided_reason = "prefix_unverified";
        }
        else
        {
            m.undecided_reason = "inexact_graph";
        }
    }
    infinite_proven = false;
    upper_bound_complete = true;
}

// Exact DP over a directed state graph with direct completion edges:
// - maximize == false: reverse Dijkstra (exact even on cyclic graphs)
// - maximize == true: Tarjan SCC positive-cycle detection + DAG longest path
struct DpTransEdge
{
    std::size_t next = 0;
    bool completes = false;
    int weight = 0;
};

DPResult solve_exact_window_dp(std::size_t total_states, const std::vector<std::size_t> &starts,
                               const std::vector<std::vector<DpTransEdge>> &adj,
                               const std::vector<std::vector<std::size_t>> &rev_adj,
                               const std::vector<char> &active, bool maximize,
                               const std::vector<char> &ignore_non_completing_cycle = {})
{
    constexpr long long kInfBound = std::numeric_limits<long long>::max() / 4;
    if (!maximize)
    {
        std::vector<long long> dist(total_states, kInfBound);
        using P = std::pair<long long, std::size_t>;
        std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
        for (std::size_t st = 0; st < total_states; ++st)
        {
            if (!active[st])
            {
                continue;
            }
            for (const DpTransEdge &e : adj[st])
            {
                if (e.completes && !is_inf(e.weight))
                {
                    const long long w = static_cast<long long>(std::max(0, e.weight));
                    if (w < dist[st])
                    {
                        dist[st] = w;
                    }
                }
            }
            if (dist[st] < kInfBound)
            {
                pq.emplace(dist[st], st);
            }
        }
        while (!pq.empty())
        {
            const auto [d, st] = pq.top();
            pq.pop();
            if (d > dist[st])
            {
                continue;
            }
            for (const std::size_t prev : rev_adj[st])
            {
                for (const DpTransEdge &e : adj[prev])
                {
                    if (!e.completes && e.next == st && !is_inf(e.weight))
                    {
                        const long long nd = d + static_cast<long long>(std::max(0, e.weight));
                        if (nd < dist[prev])
                        {
                            dist[prev] = nd;
                            pq.emplace(nd, prev);
                        }
                    }
                }
            }
        }
        DPResult overall;
        for (const std::size_t s : starts)
        {
            if (s < total_states && dist[s] < kInfBound)
            {
                if (!overall.reachable || dist[s] < overall.value)
                {
                    overall.reachable = true;
                    overall.value = dist[s];
                }
            }
        }
        return overall;
    }

    // maximize == true:
    // 1. Backward reachability to any completion edge.
    std::vector<char> can_reach_comp(total_states, 0);
    std::queue<std::size_t> q;
    for (std::size_t st = 0; st < total_states; ++st)
    {
        if (!active[st])
        {
            continue;
        }
        for (const DpTransEdge &e : adj[st])
        {
            if (e.completes)
            {
                can_reach_comp[st] = 1;
                q.push(st);
                break;
            }
        }
    }
    while (!q.empty())
    {
        const std::size_t st = q.front();
        q.pop();
        for (const std::size_t prev : rev_adj[st])
        {
            if (!can_reach_comp[prev])
            {
                can_reach_comp[prev] = 1;
                q.push(prev);
            }
        }
    }

    // 2. Tarjan SCC on active subgraph to detect positive-weight cycles (both completing and non-completing).
    std::vector<char> scc_active = active;
    if (!ignore_non_completing_cycle.empty())
    {
        for (std::size_t st = 0; st < total_states; ++st)
        {
            if (scc_active[st] && st < ignore_non_completing_cycle.size() && ignore_non_completing_cycle[st] &&
                !can_reach_comp[st])
            {
                scc_active[st] = 0;
            }
        }
    }
    std::vector<std::vector<std::size_t>> scc_adj(total_states);
    for (std::size_t st = 0; st < total_states; ++st)
    {
        if (!scc_active[st])
        {
            continue;
        }
        for (const DpTransEdge &e : adj[st])
        {
            if (!e.completes && scc_active[e.next])
            {
                scc_adj[st].push_back(e.next);
            }
        }
    }
    const std::vector<long long> comp = tarjan_components(scc_adj, scc_active);
    long long num_comp = 0;
    for (const long long c : comp)
    {
        num_comp = std::max(num_comp, c + 1);
    }
    std::vector<char> comp_pos_cycle(static_cast<std::size_t>(num_comp), 0);
    for (std::size_t st = 0; st < total_states; ++st)
    {
        if (comp[st] < 0)
        {
            continue;
        }
        for (const DpTransEdge &e : adj[st])
        {
            if (!e.completes && comp[e.next] == comp[st] && (is_inf(e.weight) || e.weight > 0))
            {
                comp_pos_cycle[static_cast<std::size_t>(comp[st])] = 1;
            }
        }
    }
    // Reverse-propagate reachability to any positive-weight cycle.
    std::vector<char> reaches_pos_cycle(total_states, 0);
    for (std::size_t st = 0; st < total_states; ++st)
    {
        if (comp[st] >= 0 && comp_pos_cycle[static_cast<std::size_t>(comp[st])])
        {
            reaches_pos_cycle[st] = 1;
            q.push(st);
        }
    }
    while (!q.empty())
    {
        const std::size_t st = q.front();
        q.pop();
        for (const std::size_t prev : rev_adj[st])
        {
            if (!reaches_pos_cycle[prev])
            {
                reaches_pos_cycle[prev] = 1;
                q.push(prev);
            }
        }
    }

    // 3. Exact non-recursive longest path on SCC-contracted DAG (tarjan_components outputs
    //    reverse topological order: every inter-SCC edge u -> v has comp[v] < comp[u]).
    //    Any SCC not reaching a positive cycle contains only zero-weight internal edges, so
    //    all members of that SCC share the exact maximum over all exiting/completing edges.
    const std::size_t ncomp = static_cast<std::size_t>(num_comp);
    std::vector<std::vector<std::size_t>> comp_nodes(ncomp);
    for (std::size_t st = 0; st < total_states; ++st)
    {
        if (comp[st] >= 0)
        {
            comp_nodes[static_cast<std::size_t>(comp[st])].push_back(st);
        }
    }
    std::vector<DPResult> comp_dp(ncomp);
    for (std::size_t c = 0; c < ncomp; ++c)
    {
        DPResult best;
        for (const std::size_t st : comp_nodes[c])
        {
            if (reaches_pos_cycle[st])
            {
                best = DPResult{true, true, 0};
                break;
            }
            for (const DpTransEdge &e : adj[st])
            {
                if (e.completes)
                {
                    DPResult cand;
                    cand.reachable = true;
                    if (is_inf(e.weight))
                    {
                        cand.infinite = true;
                    }
                    else
                    {
                        cand.value = e.weight;
                    }
                    best = combine_max(best, cand);
                }
                else if (comp[e.next] >= 0 && static_cast<std::size_t>(comp[e.next]) != c)
                {
                    const DPResult &sub = comp_dp[static_cast<std::size_t>(comp[e.next])];
                    if (!sub.reachable)
                    {
                        continue;
                    }
                    DPResult cand;
                    cand.reachable = true;
                    if (is_inf(e.weight) || sub.infinite)
                    {
                        cand.infinite = true;
                    }
                    else
                    {
                        cand.value = static_cast<long long>(e.weight) + sub.value;
                    }
                    best = combine_max(best, cand);
                }
            }
        }
        comp_dp[c] = best;
    }

    DPResult overall;
    for (const std::size_t s : starts)
    {
        if (s < total_states && active[s] && comp[s] >= 0)
        {
            overall = combine_max(overall, comp_dp[static_cast<std::size_t>(comp[s])]);
        }
    }
    return overall;
}

} // namespace

MetricsAnalyzer::CompletionObservation MetricsAnalyzer::observe_completions(const TaskTopology &task, int cap) const
{
    CompletionObservation result;
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        for (const Edge &e : out_edges_[v])
        {
            if (!edge_completes_task(task, v, e))
            {
                continue;
            }
            if (e.observed_response < 0)
            {
                continue;
            }
            result.has_completion = true;
            if (is_inf(e.observed_response))
            {
                if (!is_inf(cap))
                {
                    result.capped = true;
                    if (result.value < cap)
                    {
                        result.value = cap;
                        result.witness_target = e.target;
                        result.witness_transition = static_cast<std::size_t>(e.transition_id);
                    }
                }
                result.infinite = true;
                continue;
            }
            if (!is_inf(cap) && e.observed_response >= cap)
            {
                result.capped = true;
            }
            if (e.observed_response > result.value)
            {
                result.value = e.observed_response;
                result.witness_target = e.target;
                result.witness_transition = static_cast<std::size_t>(e.transition_id);
            }
        }
    }
    return result;
}

std::vector<std::string> MetricsAnalyzer::build_witness_path(const std::vector<std::size_t> &release_states,
                                                             std::size_t target_vertex) const
{
    const auto [start_v, steps] = bfs_shortest_scg_steps(num_vertices_, out_edges_, release_states, target_vertex);
    if (start_v >= num_vertices_)
    {
        return {};
    }
    return name_scg_steps(net_, steps);
}

std::vector<std::size_t> MetricsAnalyzer::collect_release_states(const TaskTopology &task, int *activations_out) const
{
    std::vector<std::size_t> release_states;
    if (!task.has_entry && task.entry_places.empty())
    {
        return release_states;
    }
    std::set<std::size_t> uniq;
    bool released_at_zero = false;
    for (engine::SCVertex initial : initial_vertices_)
    {
        const std::size_t v = graph_.compact_vertex(initial).id;
        if (v >= discrete_of_.size() || discrete_of_[v] == nullptr)
        {
            continue;
        }
        if (task_at_entry(task, v))
        {
            uniq.insert(v);
            released_at_zero = true;
        }
    }
    if (released_at_zero && activations_out != nullptr)
    {
        (*activations_out)++;
    }
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        for (const Edge &e : out_edges_[v])
        {
            if (edge_releases_task(task, v, e))
            {
                uniq.insert(e.target);
                if (activations_out != nullptr)
                {
                    (*activations_out)++;
                }
            }
        }
    }
    release_states.assign(uniq.begin(), uniq.end());
    return release_states;
}

/// Evaluates exact polyhedral window bounds over symbolic paths for a single task
/// (`stage_tasks.size() == 1`) or multi-stage end-to-end chain (`Precedence`,
/// `DataAge`, or `ReactionTime`), combining SCC-contracted DBM branch-and-bound
/// pruning with `solve_scg_window_lp`, concrete prefix verification via
/// `find_simple_prefixes`, periodic non-completion certification, and deadlock-sink
/// reachability tracking.
MetricsAnalyzer::WindowEvalResult MetricsAnalyzer::evaluate_window_lp(
    const std::vector<const TaskTopology *> &stage_tasks, const std::vector<std::size_t> &starts,
    const std::function<double(std::size_t, const Edge &)> &weight_fn,
    const std::function<int(std::size_t, const Edge &)> &ub_fn,
    const std::function<int(std::size_t, const Edge &)> &lb_fn, bool maximize, bool track_witness, bool verify_prefixes,
    bool certify_cycles, bool compute_branch_min, double stop_at_lb, long long active_time_cap,
    tdg::ChainSemantics semantics, std::span<const std::optional<std::size_t>> commit_transitions,
    bool start_wait_next_release, std::span<const char> hop_is_dataflow, bool track_deadlocks) const
{
    WindowEvalResult res;
    if (starts.empty() || stage_tasks.empty() || num_vertices_ == 0)
    {
        return res;
    }

    const std::size_t k = stage_tasks.size();
    const bool cause_effect =
        (semantics == tdg::ChainSemantics::DataAge || semantics == tdg::ChainSemantics::ReactionTime);
    const bool prec_multi = !cause_effect && k >= 2;
    constexpr std::size_t kPhaseWait = 0;
    constexpr std::size_t kPhaseInFlight = 1;
    constexpr std::size_t kPhaseCommit = 2;
    constexpr std::size_t kPrecInFlight = 0;
    constexpr std::size_t kPrecWaitRelease = 1;
    const std::size_t phases = cause_effect ? 3 : (prec_multi ? 2 : 1);
    const std::size_t num_modes = k * phases;
    const std::size_t total_states = num_vertices_ * num_modes;
    auto enc = [&](std::size_t v, std::size_t mode) { return v * num_modes + mode; };
    const std::size_t start_mode =
        cause_effect ? ((semantics == tdg::ChainSemantics::ReactionTime && start_wait_next_release) ? kPhaseWait
                                                                                                    : kPhaseInFlight)
                     : kPrecInFlight;

    struct TransEdge
    {
        std::size_t next_state = 0;
        bool completes = false;
        Edge edge;
        int ub = 0;
        int lb = 0;
        int inactive_ub = 0;
        double weight = 0.0;
    };

    const bool use_active_cap = maximize && active_time_cap >= 0 && k == 1 && !cause_effect;

    // Forward BFS over active states (v, mode) from (start, start_mode).
    std::vector<char> active(total_states, 0);
    std::vector<std::size_t> order;
    std::vector<std::vector<TransEdge>> adj(total_states);
    std::vector<std::vector<std::size_t>> rev_adj(total_states);
    std::vector<char> has_direct_comp(total_states, 0);

    std::queue<std::size_t> bfs;
    for (std::size_t s : starts)
    {
        if (s < num_vertices_)
        {
            const std::size_t st = enc(s, start_mode);
            if (!active[st])
            {
                active[st] = 1;
                bfs.push(st);
            }
        }
    }

    auto emit_transition = [&](std::size_t st, std::size_t v, const Edge &e, bool is_task_active_v, bool completes,
                               std::size_t next_mode) {
        TransEdge te;
        te.completes = completes;
        te.edge = e;
        te.ub = ub_fn(v, e);
        te.lb = lb_fn(v, e);
        te.inactive_ub = is_task_active_v ? 0 : te.ub;
        te.weight = weight_fn(v, e);
        if (completes)
        {
            adj[st].push_back(te);
            has_direct_comp[st] = 1;
            return;
        }
        const std::size_t next_st = enc(e.target, next_mode);
        te.next_state = next_st;
        adj[st].push_back(te);
        rev_adj[next_st].push_back(st);
        if (!active[next_st])
        {
            active[next_st] = 1;
            bfs.push(next_st);
        }
    };

    while (!bfs.empty())
    {
        const std::size_t st = bfs.front();
        bfs.pop();
        order.push_back(st);
        const std::size_t v = st / num_modes;
        const std::size_t mode = st % num_modes;
        const std::size_t s = cause_effect ? (mode / 3) : (prec_multi ? (mode / 2) : mode);
        const std::size_t phase = cause_effect ? (mode % 3) : (prec_multi ? (mode % 2) : 0);
        const bool is_task_active_v = use_active_cap && task_active(*stage_tasks[0], v);
        for (const Edge &e : out_edges_[v])
        {
            if (!cause_effect && !prec_multi)
            {
                // Single-task window (k == 1): 1 phase, zero multi-stage overhead.
                if (edge_completes_task(*stage_tasks[0], v, e))
                {
                    emit_transition(st, v, e, is_task_active_v, true, 0);
                }
                else if (task_pending(*stage_tasks[0], e.target))
                {
                    emit_transition(st, v, e, is_task_active_v, false, 0);
                }
                continue;
            }

            if (prec_multi)
            {
                // Multi-stage Precedence chain (k >= 2): explicit 2-phase causal handoff
                // prevents unrelated earlier jobs of stage s+1 from spuriously completing stage s+1.
                if (phase == kPrecInFlight)
                {
                    if (edge_completes_task(*stage_tasks[s], v, e))
                    {
                        if (s + 1 == k)
                        {
                            emit_transition(st, v, e, false, true, 0);
                        }
                        else if (edge_releases_task(*stage_tasks[s + 1], v, e))
                        {
                            emit_transition(st, v, e, false, false, (s + 1) * 2 + kPrecInFlight);
                        }
                        else
                        {
                            emit_transition(st, v, e, false, false, s * 2 + kPrecWaitRelease);
                        }
                    }
                    else if (task_pending(*stage_tasks[s], e.target))
                    {
                        emit_transition(st, v, e, false, false, s * 2 + kPrecInFlight);
                    }
                }
                else if (s + 1 < k)
                {
                    // phase == kPrecWaitRelease: advance only when stage s+1 is causally released.
                    if (edge_releases_task(*stage_tasks[s + 1], v, e))
                    {
                        emit_transition(st, v, e, false, false, (s + 1) * 2 + kPrecInFlight);
                    }
                    else
                    {
                        emit_transition(st, v, e, false, false, s * 2 + kPrecWaitRelease);
                    }
                }
                continue;
            }

            if (phase == kPhaseInFlight)
            {
                const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
                if (completes_stage)
                {
                    if (s + 1 == k)
                    {
                        emit_transition(st, v, e, false, true, 0);
                    }
                    else if (s < commit_transitions.size() && commit_transitions[s].has_value())
                    {
                        emit_transition(st, v, e, false, false, s * 3 + kPhaseCommit);
                    }
                    else if (edge_releases_task(*stage_tasks[s + 1], v, e))
                    {
                        emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseInFlight);
                    }
                    else if (semantics == tdg::ChainSemantics::ReactionTime)
                    {
                        emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseWait);
                    }
                    else
                    {
                        // DataAge: sample now sits fresh in register s -> s+1.
                        emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                    }
                }
                else if (task_pending(*stage_tasks[s], e.target))
                {
                    emit_transition(st, v, e, false, false, s * 3 + kPhaseInFlight);
                }
            }
            else if (phase == kPhaseCommit)
            {
                const bool committed = s < commit_transitions.size() && commit_transitions[s].has_value() &&
                                       e.transition_id >= 0 &&
                                       static_cast<std::size_t>(e.transition_id) == *commit_transitions[s];
                if (committed)
                {
                    if (semantics == tdg::ChainSemantics::ReactionTime)
                    {
                        if (edge_releases_task(*stage_tasks[s + 1], v, e))
                        {
                            emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseInFlight);
                        }
                        else
                        {
                            emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseWait);
                        }
                    }
                    else
                    {
                        emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                    }
                }
                else
                {
                    emit_transition(st, v, e, false, false, s * 3 + kPhaseCommit);
                }
            }
            else
            {
                // phase == kPhaseWait
                if (semantics == tdg::ChainSemantics::ReactionTime)
                {
                    if (edge_releases_task(*stage_tasks[s], v, e))
                    {
                        emit_transition(st, v, e, false, false, s * 3 + kPhaseInFlight);
                    }
                    else
                    {
                        emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                    }
                }
                else if (s + 1 < k)
                {
                    // DataAge wait phase for hop s -> s+1: register dataflow hops keep a fresh
                    // sample until overwritten (and can be read by multiple releases of T_{s+1}),
                    // whereas precedence/channel hops use single-consumption wait.
                    const bool df_hop = (s >= hop_is_dataflow.size()) ? true : (hop_is_dataflow[s] != 0);
                    const bool reader_releases = edge_releases_task(*stage_tasks[s + 1], v, e);
                    if (!df_hop)
                    {
                        if (reader_releases)
                        {
                            emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseInFlight);
                        }
                        else
                        {
                            emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                        }
                    }
                    else
                    {
                        const bool has_commit = s < commit_transitions.size() && commit_transitions[s].has_value();
                        const bool overwritten =
                            has_commit ? (e.transition_id >= 0 &&
                                          static_cast<std::size_t>(e.transition_id) == *commit_transitions[s])
                                       : edge_completes_task(*stage_tasks[s], v, e);
                        if (reader_releases && !overwritten)
                        {
                            emit_transition(st, v, e, false, false, (s + 1) * 3 + kPhaseInFlight);
                            emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                        }
                        else if (!overwritten)
                        {
                            emit_transition(st, v, e, false, false, s * 3 + kPhaseWait);
                        }
                    }
                }
            }
        }
    }

    res.window_states = order.size();
    for (std::size_t st : order)
    {
        res.window_edges += adj[st].size();
    }

    // Backward reachability to completion.
    std::vector<char> can_reach_comp(total_states, 0);
    std::queue<std::size_t> rbfs;
    for (std::size_t st : order)
    {
        if (has_direct_comp[st])
        {
            can_reach_comp[st] = 1;
            rbfs.push(st);
        }
    }
    while (!rbfs.empty())
    {
        const std::size_t st = rbfs.front();
        rbfs.pop();
        for (std::size_t prev : rev_adj[st])
        {
            if (!can_reach_comp[prev])
            {
                can_reach_comp[prev] = 1;
                rbfs.push(prev);
            }
        }
    }

    constexpr long long kInfBound = std::numeric_limits<long long>::max() / 4;

    // Detect states that can reach ANY positive-weight cycle in the window (including
    // non-completing starvation cycles!) and compute exact SCC-contracted rem_ub / rem_inactive_ub
    // (reverse topological order from Tarjan SCCs eliminates zero-weight cycle memoization bugs).
    std::vector<char> can_reach_pos_cycle(total_states, 0);
    std::vector<long long> rem_ub(total_states, -1);
    std::vector<long long> rem_inactive_ub(total_states, -1);
    if (maximize)
    {
        // In DataAge kPhaseWait, a branch that stays in the register after no future read can
        // ever reach chain completion (!can_reach_comp) is NOT a starvation/non-completion cycle.
        std::vector<char> scc_active = active;
        if (semantics == tdg::ChainSemantics::DataAge)
        {
            for (const std::size_t st : order)
            {
                if (((st % num_modes) % 3) == kPhaseWait && !can_reach_comp[st])
                {
                    scc_active[st] = 0;
                }
            }
        }
        std::vector<std::vector<std::size_t>> scc_adj(total_states);
        for (const std::size_t st : order)
        {
            if (!scc_active[st])
            {
                continue;
            }
            scc_adj[st].reserve(adj[st].size());
            for (const TransEdge &te : adj[st])
            {
                if (!te.completes && scc_active[te.next_state])
                {
                    scc_adj[st].push_back(te.next_state);
                }
            }
        }
        const std::vector<long long> comp = tarjan_components(scc_adj, scc_active);
        long long num_comp = 0;
        for (const std::size_t st : order)
        {
            if (comp[st] >= 0)
            {
                num_comp = std::max(num_comp, comp[st] + 1);
            }
        }
        const std::size_t ncomp = static_cast<std::size_t>(num_comp);
        std::vector<std::vector<std::size_t>> comp_nodes(ncomp);
        std::vector<char> comp_pos_cycle(ncomp, 0);
        for (const std::size_t st : order)
        {
            if (comp[st] < 0)
            {
                continue;
            }
            const std::size_t cid = static_cast<std::size_t>(comp[st]);
            comp_nodes[cid].push_back(st);
            for (const TransEdge &te : adj[st])
            {
                if (!te.completes && comp[te.next_state] == comp[st] &&
                    (is_inf(te.ub) ? (te.weight > 0.0) : (te.ub > 0)))
                {
                    comp_pos_cycle[cid] = 1;
                }
            }
        }
        std::queue<std::size_t> cbfs;
        for (const std::size_t st : order)
        {
            if (comp[st] >= 0 && comp_pos_cycle[static_cast<std::size_t>(comp[st])])
            {
                can_reach_pos_cycle[st] = 1;
                cbfs.push(st);
            }
        }
        while (!cbfs.empty())
        {
            const std::size_t st = cbfs.front();
            cbfs.pop();
            for (const std::size_t prev : rev_adj[st])
            {
                if (!can_reach_pos_cycle[prev])
                {
                    can_reach_pos_cycle[prev] = 1;
                    cbfs.push(prev);
                }
            }
        }

        std::vector<long long> scc_rem_ub(ncomp, -1);
        for (std::size_t c = 0; c < ncomp; ++c)
        {
            long long best = -1;
            for (const std::size_t st : comp_nodes[c])
            {
                if (can_reach_pos_cycle[st])
                {
                    best = kInfBound;
                    break;
                }
                for (const TransEdge &te : adj[st])
                {
                    if (te.completes)
                    {
                        const long long cand = is_inf(te.ub) ? kInfBound : static_cast<long long>(te.ub);
                        best = std::max(best, cand);
                    }
                    else if (comp[te.next_state] >= 0 && static_cast<std::size_t>(comp[te.next_state]) != c)
                    {
                        const long long sub = scc_rem_ub[static_cast<std::size_t>(comp[te.next_state])];
                        if (sub >= 0)
                        {
                            best = (is_inf(te.ub) || sub >= kInfBound)
                                       ? kInfBound
                                       : std::max(best, static_cast<long long>(te.ub) + sub);
                        }
                    }
                }
            }
            scc_rem_ub[c] = best;
            for (const std::size_t st : comp_nodes[c])
            {
                rem_ub[st] = best;
            }
        }

        if (use_active_cap)
        {
            std::vector<long long> scc_rem_inact(ncomp, -1);
            for (std::size_t c = 0; c < ncomp; ++c)
            {
                long long best = -1;
                for (const std::size_t st : comp_nodes[c])
                {
                    if (can_reach_pos_cycle[st])
                    {
                        best = kInfBound;
                        break;
                    }
                    for (const TransEdge &te : adj[st])
                    {
                        if (te.completes)
                        {
                            const long long cand =
                                is_inf(te.inactive_ub) ? kInfBound : static_cast<long long>(te.inactive_ub);
                            best = std::max(best, cand);
                        }
                        else if (comp[te.next_state] >= 0 && static_cast<std::size_t>(comp[te.next_state]) != c)
                        {
                            const long long sub = scc_rem_inact[static_cast<std::size_t>(comp[te.next_state])];
                            if (sub >= 0)
                            {
                                best = (is_inf(te.inactive_ub) || sub >= kInfBound)
                                           ? kInfBound
                                           : std::max(best, static_cast<long long>(te.inactive_ub) + sub);
                            }
                        }
                    }
                }
                scc_rem_inact[c] = best;
                for (const std::size_t st : comp_nodes[c])
                {
                    rem_inactive_ub[st] = best;
                }
            }
        }
    }

    std::vector<long long> rem_lb(total_states, kInfBound);
    if (!maximize)
    {
        using P = std::pair<long long, std::size_t>;
        std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
        for (const std::size_t st : order)
        {
            for (const TransEdge &te : adj[st])
            {
                if (te.completes && !is_inf(te.lb))
                {
                    const long long w = static_cast<long long>(std::max(0, te.lb));
                    if (w < rem_lb[st])
                    {
                        rem_lb[st] = w;
                    }
                }
            }
            if (rem_lb[st] < kInfBound)
            {
                pq.emplace(rem_lb[st], st);
            }
        }
        while (!pq.empty())
        {
            const auto [d, st] = pq.top();
            pq.pop();
            if (d > rem_lb[st])
            {
                continue;
            }
            for (const std::size_t prev : rev_adj[st])
            {
                for (const TransEdge &te : adj[prev])
                {
                    if (!te.completes && te.next_state == st && !is_inf(te.lb))
                    {
                        const long long nd = d + static_cast<long long>(std::max(0, te.lb));
                        if (nd < rem_lb[prev])
                        {
                            rem_lb[prev] = nd;
                            pq.emplace(nd, prev);
                        }
                    }
                }
            }
        }
    }

    // Identify deadlock sinks (SCG states with no outgoing transitions while the tracked
    // task/chain is still pending) and propagate backward reachability when tracking deadlocks.
    std::vector<char> is_deadlock_sink;
    std::vector<char> can_reach_deadlock;
    if (track_deadlocks && maximize)
    {
        is_deadlock_sink.assign(total_states, 0);
        can_reach_deadlock.assign(total_states, 0);
        auto any_task_pending_at = [&](std::size_t v) -> bool {
            if (tasks_.empty())
            {
                for (int tok : discrete_of_[v]->marking)
                {
                    if (tok > 0)
                    {
                        return true;
                    }
                }
                return false;
            }
            for (const TaskTopology &t : tasks_)
            {
                if (task_pending(t, v))
                {
                    return true;
                }
            }
            return false;
        };

        std::queue<std::size_t> dbfs;
        for (const std::size_t st : order)
        {
            const std::size_t v = st / num_modes;
            if (!out_edges_[v].empty())
            {
                continue;
            }
            bool sink_deadlock = false;
            const std::size_t mode = st % num_modes;
            if (!cause_effect && !prec_multi)
            {
                sink_deadlock = true;
            }
            else if (prec_multi)
            {
                const std::size_t s = mode / 2;
                const std::size_t phase = mode % 2;
                if (phase == kPrecInFlight)
                {
                    sink_deadlock = true;
                }
                else
                {
                    sink_deadlock = any_task_pending_at(v);
                    if (!sink_deadlock && s + 1 < k)
                    {
                        const std::vector<int> &m = discrete_of_[v]->marking;
                        for (std::size_t ep : stage_tasks[s + 1]->entry_places)
                        {
                            if (ep < m.size() && m[ep] > 0)
                            {
                                sink_deadlock = true;
                                break;
                            }
                        }
                        if (!sink_deadlock && trace_ != nullptr)
                        {
                            for (const lower::ChannelTrace &ch : trace_->channels)
                            {
                                if (ch.source == stage_tasks[s]->name && ch.target == stage_tasks[s + 1]->name)
                                {
                                    const bool has_buf = ch.buffer_place.is_valid() &&
                                                         ch.buffer_place.index() < m.size() &&
                                                         m[ch.buffer_place.index()] > 0;
                                    const bool has_tx = ch.tx_place.is_valid() && ch.tx_place.index() < m.size() &&
                                                        m[ch.tx_place.index()] > 0;
                                    if (has_buf || has_tx)
                                    {
                                        sink_deadlock = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            else
            {
                const std::size_t phase = mode % 3;
                if (phase == kPhaseInFlight || phase == kPhaseCommit)
                {
                    sink_deadlock = true;
                }
                else if (semantics == tdg::ChainSemantics::ReactionTime)
                {
                    sink_deadlock = any_task_pending_at(v);
                }
            }
            if (sink_deadlock)
            {
                is_deadlock_sink[st] = 1;
                can_reach_deadlock[st] = 1;
                dbfs.push(st);
            }
        }
        while (!dbfs.empty())
        {
            const std::size_t st = dbfs.front();
            dbfs.pop();
            for (const std::size_t prev : rev_adj[st])
            {
                if (!can_reach_deadlock[prev])
                {
                    can_reach_deadlock[prev] = 1;
                    dbfs.push(prev);
                }
            }
        }
    }

    // Pre-sort adjacency lists once per state instead of allocating & sorting on every DFS visit.
    for (const std::size_t st : order)
    {
        if (adj[st].size() <= 1)
        {
            continue;
        }
        if (maximize)
        {
            std::stable_sort(adj[st].begin(), adj[st].end(), [&](const TransEdge &a, const TransEdge &b) {
                auto score = [&](const TransEdge &te) -> long long {
                    if (te.completes)
                    {
                        return is_inf(te.ub) ? kInfBound : te.ub;
                    }
                    if (can_reach_pos_cycle[te.next_state])
                    {
                        return kInfBound;
                    }
                    if (track_deadlocks && !can_reach_deadlock.empty() && can_reach_deadlock[te.next_state])
                    {
                        return kInfBound - 1;
                    }
                    if (!can_reach_comp[te.next_state])
                    {
                        return -1;
                    }
                    const long long rem = rem_ub[te.next_state];
                    if (is_inf(te.ub) || rem >= kInfBound)
                    {
                        return kInfBound;
                    }
                    return rem < 0 ? -1 : static_cast<long long>(te.ub) + rem;
                };
                const long long sa = score(a);
                const long long sb = score(b);
                if (sa == sb && a.completes != b.completes)
                {
                    return a.completes;
                }
                return sa > sb;
            });
        }
        else
        {
            std::stable_sort(adj[st].begin(), adj[st].end(), [&](const TransEdge &a, const TransEdge &b) {
                auto score = [&](const TransEdge &te) -> long long {
                    if (te.completes)
                    {
                        return is_inf(te.lb) ? kInfBound : te.lb;
                    }
                    if (!can_reach_comp[te.next_state])
                    {
                        return kInfBound;
                    }
                    const long long rem = rem_lb[te.next_state];
                    if (is_inf(te.lb) || rem >= kInfBound)
                    {
                        return kInfBound;
                    }
                    return static_cast<long long>(te.lb) + rem;
                };
                return score(a) < score(b);
            });
        }
    }

    const bool zones_available = has_valid_zones();
    bool has_window_ub = false;
    double best_window_ub = -1.0;
    bool window_ub_unbounded = false;
    bool has_verified_lb = false;
    double best_verified_lb = -1.0;
    bool has_best_min = false;
    double best_min = std::numeric_limits<double>::infinity();
    std::vector<ScgPathStep> best_ub_steps;
    std::vector<ScgPathStep> best_lb_steps;
    std::vector<WitnessStep> best_ub_trace;
    std::vector<WitnessStep> best_lb_trace;
    std::vector<WitnessStepRecord> best_ub_records;
    std::vector<WitnessStepRecord> best_lb_records;
    std::size_t lp_queries = 0;
    std::size_t dfs_steps = 0;
    const std::size_t max_dfs_steps = std::max<std::size_t>(lp_query_budget_ * 128, 262144);
    bool budget_exceeded = false;

    std::vector<ScgPathStep> path_steps;
    std::vector<double> path_weights;
    constexpr std::size_t kNotOnStack = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> stack_pos(total_states, kNotOnStack);
    std::size_t current_start_vertex = 0;

    bool has_verified_min = false;
    double best_verified_min = 0.0;

    auto should_stop = [&]() {
        if (budget_exceeded)
        {
            return true;
        }
        if (maximize)
        {
            return res.unbounded_completing || (res.non_completion_certified && num_vertices_ > 200);
        }
        if (verify_prefixes)
        {
            return stop_at_lb >= 0.0 && has_verified_min && best_verified_min <= stop_at_lb + 1e-6;
        }
        return stop_at_lb >= 0.0 && has_best_min && best_min <= stop_at_lb + 1e-6;
    };

    auto effective_subtree_ub = [&](std::size_t st, long long prefix_ub, long long prefix_inactive_ub) -> long long {
        if (can_reach_pos_cycle[st] || !can_reach_comp[st] || rem_ub[st] < 0 || rem_ub[st] >= kInfBound ||
            prefix_ub >= kInfBound)
        {
            return kInfBound;
        }
        long long total = prefix_ub + rem_ub[st];
        if (use_active_cap && rem_inactive_ub[st] >= 0 && rem_inactive_ub[st] < kInfBound &&
            prefix_inactive_ub < kInfBound)
        {
            total = std::min(total, active_time_cap + prefix_inactive_ub + rem_inactive_ub[st]);
        }
        return total;
    };

    auto effective_leaf_ub = [&](long long prefix_ub, long long prefix_inactive_ub, const TransEdge &te) -> long long {
        long long total =
            (is_inf(te.ub) || prefix_ub >= kInfBound) ? kInfBound : prefix_ub + static_cast<long long>(te.ub);
        if (use_active_cap && !is_inf(te.inactive_ub) && prefix_inactive_ub < kInfBound)
        {
            total = std::min(total, active_time_cap + prefix_inactive_ub + static_cast<long long>(te.inactive_ub));
        }
        return total;
    };

    auto can_prune_max = [&](long long bound_candidate) -> bool {
        if (bound_candidate >= kInfBound || window_ub_unbounded)
        {
            return false;
        }
        const double bc = static_cast<double>(bound_candidate);
        if (verify_prefixes)
        {
            return has_verified_lb && bc <= best_verified_lb + 1e-6 &&
                   (!has_window_ub || bc <= best_window_ub + 1e-6);
        }
        return has_window_ub && bc <= best_window_ub + 1e-6;
    };

    // Dual of `can_prune_max`: when prefix verification is active, never prune against an
    // unverified local minimum that has not yet been matched by a prefix-feasible path.
    auto can_prune_min = [&](long long bound_candidate) -> bool {
        if (bound_candidate >= kInfBound)
        {
            return false;
        }
        const double bc = static_cast<double>(bound_candidate);
        if (verify_prefixes)
        {
            return has_verified_min && bc >= best_verified_min - 1e-6 &&
                   (!has_best_min || bc >= best_min - 1e-6);
        }
        return has_best_min && bc >= best_min - 1e-6;
    };

    std::function<void(std::size_t, long long, long long, long long)> dfs =
        [&](std::size_t st, long long prefix_ub, long long prefix_lb, long long prefix_inactive_ub) {
            if (should_stop())
            {
                return;
            }
            const bool need_deadlock =
                track_deadlocks && maximize && !res.has_deadlock_branch && !can_reach_deadlock.empty() &&
                can_reach_deadlock[st];
            if (!can_reach_comp[st] && (!maximize || (!can_reach_pos_cycle[st] && !need_deadlock)))
            {
                return;
            }
            if (++dfs_steps > max_dfs_steps)
            {
                budget_exceeded = true;
                return;
            }
            if (track_deadlocks && maximize && !res.has_deadlock_branch && !is_deadlock_sink.empty() &&
                is_deadlock_sink[st])
            {
                const bool start_is_initial = initial_compact_set_.contains(current_start_vertex);
                if (!zones_available)
                {
                    res.has_deadlock_branch = true;
                }
                else
                {
                    bool window_feasible = true;
                    if (!path_steps.empty())
                    {
                        if (lp_queries >= lp_query_budget_)
                        {
                            budget_exceeded = true;
                            return;
                        }
                        ++lp_queries;
                        const std::vector<double> zero_w(path_steps.size(), 0.0);
                        const PathTimingResult dl_lp = solve_scg_window_lp(
                            net_, graph_, trace_, current_start_vertex, path_steps, 0, zero_w, true, false,
                            scvertex_of_);
                        if (dl_lp.solver_error)
                        {
                            budget_exceeded = true;
                            return;
                        }
                        window_feasible = dl_lp.feasible;
                    }
                    if (window_feasible)
                    {
                        if (!verify_prefixes || start_is_initial)
                        {
                            res.has_deadlock_branch = true;
                        }
                        else
                        {
                            const CachedPrefixEntry &pref_entry = find_simple_prefixes(current_start_vertex);
                            bool prefix_feasible = false;
                            for (const CachedPrefix &p0 : pref_entry.prefixes)
                            {
                                if (lp_queries >= lp_query_budget_)
                                {
                                    budget_exceeded = true;
                                    break;
                                }
                                std::vector<ScgPathStep> full_steps = p0.steps;
                                full_steps.insert(full_steps.end(), path_steps.begin(), path_steps.end());
                                if (full_steps.empty())
                                {
                                    prefix_feasible = true;
                                    break;
                                }
                                ++lp_queries;
                                const std::vector<double> zero_w(full_steps.size(), 0.0);
                                const PathTimingResult full_dl = solve_scg_window_lp(
                                    net_, graph_, trace_, p0.initial_id, full_steps, p0.steps.size(), zero_w, true,
                                    false, scvertex_of_);
                                if (full_dl.solver_error)
                                {
                                    budget_exceeded = true;
                                    break;
                                }
                                if (full_dl.feasible)
                                {
                                    prefix_feasible = true;
                                    break;
                                }
                            }
                            if (budget_exceeded)
                            {
                                return;
                            }
                            if (prefix_feasible || pref_entry.search_truncated || pref_entry.has_cycle_on_reach)
                            {
                                res.has_deadlock_branch = true;
                            }
                        }
                    }
                }
                return;
            }
            if (maximize)
            {
                if (!need_deadlock)
                {
                    const long long sub_ub = effective_subtree_ub(st, prefix_ub, prefix_inactive_ub);
                    if (can_prune_max(sub_ub))
                    {
                        return;
                    }
                }
                // Partial-path LP pruning on high-fanout branches when budget allows:
                // prunes infeasible prefixes and tightens loose DBM prefix_ub sums.
                if (lp_queries >= 16 && lp_query_budget_ >= 64 && lp_queries + 1 < lp_query_budget_ &&
                    path_steps.size() >= 2 && adj[st].size() >= 2 && !can_reach_pos_cycle[st] && !need_deadlock &&
                    can_reach_comp[st] && rem_ub[st] >= 0 && rem_ub[st] < kInfBound && prefix_ub < kInfBound &&
                    (verify_prefixes ? has_verified_lb : has_window_ub))
                {
                    ++lp_queries;
                    const PathTimingResult partial =
                        solve_scg_window_lp(net_, graph_, trace_, current_start_vertex, path_steps, 0, path_weights,
                                            false, true, scvertex_of_);
                    if (partial.solver_error)
                    {
                        budget_exceeded = true;
                        return;
                    }
                    if (!partial.feasible)
                    {
                        return;
                    }
                    if (!partial.unbounded)
                    {
                        const long long tight_pref =
                            std::max<long long>(0, static_cast<long long>(std::ceil(partial.max_response - 1e-6)));
                        prefix_ub = std::min(prefix_ub, tight_pref);
                        if (can_prune_max(effective_subtree_ub(st, prefix_ub, prefix_inactive_ub)))
                        {
                            return;
                        }
                    }
                }
            }
            else if (can_reach_comp[st] && rem_lb[st] < kInfBound && prefix_lb < kInfBound)
            {
                if (can_prune_min(prefix_lb + rem_lb[st]))
                {
                    return;
                }
            }

            const auto &branches = adj[st];
            for (const TransEdge &te : branches)
            {
                if (should_stop())
                {
                    return;
                }
                const ScgPathStep step{st / num_modes, te.edge.target, static_cast<std::size_t>(te.edge.transition_id)};

                if (te.completes)
                {
                    const long long leaf_ub = effective_leaf_ub(prefix_ub, prefix_inactive_ub, te);
                    const long long leaf_lb = (is_inf(te.lb) || prefix_lb >= kInfBound)
                                                  ? kInfBound
                                                  : prefix_lb + static_cast<long long>(te.lb);
                    if (maximize)
                    {
                        if (can_prune_max(leaf_ub))
                        {
                            continue;
                        }
                    }
                    else if (can_prune_min(leaf_lb))
                    {
                        continue;
                    }

                    if (lp_queries >= lp_query_budget_)
                    {
                        budget_exceeded = true;
                        return;
                    }
                    path_steps.push_back(step);
                    path_weights.push_back(te.weight);
                    const bool start_is_initial = initial_compact_set_.contains(current_start_vertex);
                    const bool solve_win_min = !maximize || (compute_branch_min && verify_prefixes && start_is_initial);
                    ++lp_queries;
                    const PathTimingResult window_lp =
                        solve_scg_window_lp(net_, graph_, trace_, current_start_vertex, path_steps, 0, path_weights,
                                            solve_win_min, maximize, scvertex_of_);
                    if (window_lp.solver_error)
                    {
                        budget_exceeded = true;
                        path_steps.pop_back();
                        path_weights.pop_back();
                        return;
                    }
                    if (window_lp.feasible)
                    {
                        res.reachable = true;
                        if (maximize)
                        {
                            if (window_lp.unbounded)
                            {
                                if (!verify_prefixes || start_is_initial)
                                {
                                    res.unbounded_completing = true;
                                    res.infinite = true;
                                    if (track_witness)
                                    {
                                        res.witness_path = name_scg_steps(net_, path_steps);
                                        res.witness_trace =
                                            build_witness_trace_steps(net_, path_steps, window_lp.step_durations);
                                    }
                                    path_steps.pop_back();
                                    path_weights.pop_back();
                                    return;
                                }
                                bool concrete_unbounded = false;
                                const CachedPrefixEntry &pref_entry = find_simple_prefixes(current_start_vertex);
                                for (const CachedPrefix &p0 : pref_entry.prefixes)
                                {
                                    if (lp_queries >= lp_query_budget_)
                                    {
                                        budget_exceeded = true;
                                        break;
                                    }
                                    std::vector<ScgPathStep> full_steps = p0.steps;
                                    full_steps.insert(full_steps.end(), path_steps.begin(), path_steps.end());
                                    std::vector<double> full_weights(p0.steps.size(), 0.0);
                                    full_weights.insert(full_weights.end(), path_weights.begin(), path_weights.end());
                                    ++lp_queries;
                                    const PathTimingResult full_lp = solve_scg_window_lp(
                                        net_, graph_, trace_, p0.initial_id, full_steps, p0.steps.size(), full_weights,
                                        false, true, scvertex_of_);
                                    if (full_lp.solver_error)
                                    {
                                        budget_exceeded = true;
                                        break;
                                    }
                                    if (full_lp.feasible)
                                    {
                                        if (full_lp.unbounded)
                                        {
                                            concrete_unbounded = true;
                                            break;
                                        }
                                        if (!res.non_completion_certified &&
                                            (!has_verified_lb || full_lp.max_response > best_verified_lb))
                                        {
                                            has_verified_lb = true;
                                            best_verified_lb = full_lp.max_response;
                                            if (track_witness)
                                            {
                                                best_lb_steps = path_steps;
                                                best_lb_trace = build_witness_trace_steps(
                                                    net_, path_steps, full_lp.step_durations, p0.steps.size());
                                            }
                                        }
                                    }
                                }
                                if (budget_exceeded)
                                {
                                    path_steps.pop_back();
                                    path_weights.pop_back();
                                    return;
                                }
                                if (concrete_unbounded)
                                {
                                    res.unbounded_completing = true;
                                    res.infinite = true;
                                    if (track_witness)
                                    {
                                        res.witness_path = name_scg_steps(net_, path_steps);
                                        res.witness_trace = build_witness_trace_steps(net_, path_steps, {});
                                    }
                                    path_steps.pop_back();
                                    path_weights.pop_back();
                                    return;
                                }
                                window_ub_unbounded = true;
                                res.prefix_unverified = true;
                                path_steps.pop_back();
                                path_weights.pop_back();
                                continue;
                            }

                            if (!res.non_completion_certified &&
                                (!has_window_ub || window_lp.max_response > best_window_ub))
                            {
                                has_window_ub = true;
                                best_window_ub = window_lp.max_response;
                                if (track_witness)
                                {
                                    best_ub_steps = path_steps;
                                    best_ub_trace =
                                        build_witness_trace_steps(net_, path_steps, window_lp.step_durations);
                                    best_ub_records = build_step_records(path_steps, window_lp.step_durations);
                                }
                            }

                            if (!verify_prefixes || start_is_initial)
                            {
                                if (!res.non_completion_certified &&
                                    (!has_verified_lb || window_lp.max_response > best_verified_lb))
                                {
                                    has_verified_lb = true;
                                    best_verified_lb = window_lp.max_response;
                                    if (track_witness)
                                    {
                                        best_lb_steps = path_steps;
                                        best_lb_trace =
                                            build_witness_trace_steps(net_, path_steps, window_lp.step_durations);
                                        best_lb_records = build_step_records(path_steps, window_lp.step_durations);
                                    }
                                }
                                if (compute_branch_min && verify_prefixes)
                                {
                                    const long long br_max = std::max<long long>(
                                        0, static_cast<long long>(std::ceil(window_lp.max_response - 1e-6)));
                                    const long long br_min = std::max<long long>(
                                        0, static_cast<long long>(std::floor(window_lp.min_response + 1e-6)));
                                    if (!res.has_completing_branch)
                                    {
                                        res.has_completing_branch = true;
                                        res.completing_branch_min = br_min;
                                        res.completing_branch_max = br_max;
                                    }
                                    else
                                    {
                                        res.completing_branch_min = std::min(res.completing_branch_min, br_min);
                                        res.completing_branch_max = std::max(res.completing_branch_max, br_max);
                                    }
                                }
                            }
                            else if (!has_verified_lb || window_lp.max_response > best_verified_lb + 1e-6)
                            {
                                const CachedPrefixEntry &pref_entry = find_simple_prefixes(current_start_vertex);
                                for (const CachedPrefix &p0 : pref_entry.prefixes)
                                {
                                    if (lp_queries >= lp_query_budget_)
                                    {
                                        budget_exceeded = true;
                                        break;
                                    }
                                    std::vector<ScgPathStep> full_steps = p0.steps;
                                    full_steps.insert(full_steps.end(), path_steps.begin(), path_steps.end());
                                    std::vector<double> full_weights(p0.steps.size(), 0.0);
                                    full_weights.insert(full_weights.end(), path_weights.begin(), path_weights.end());
                                    ++lp_queries;
                                    const PathTimingResult full_lp = solve_scg_window_lp(
                                        net_, graph_, trace_, p0.initial_id, full_steps, p0.steps.size(), full_weights,
                                        compute_branch_min, true, scvertex_of_);
                                    if (full_lp.solver_error)
                                    {
                                        budget_exceeded = true;
                                        break;
                                    }
                                    if (full_lp.feasible)
                                    {
                                        if (full_lp.unbounded)
                                        {
                                            res.unbounded_completing = true;
                                            res.infinite = true;
                                            if (track_witness)
                                            {
                                                res.witness_path = name_scg_steps(net_, path_steps);
                                                res.witness_trace = build_witness_trace_steps(
                                                    net_, path_steps, full_lp.step_durations, p0.steps.size());
                                                res.witness_step_records = build_step_records(
                                                    path_steps, full_lp.step_durations, p0.steps.size());
                                            }
                                            path_steps.pop_back();
                                            path_weights.pop_back();
                                            return;
                                        }
                                        if (compute_branch_min)
                                        {
                                            const long long br_max = std::max<long long>(
                                                0, static_cast<long long>(std::ceil(full_lp.max_response - 1e-6)));
                                            const long long br_min = std::max<long long>(
                                                0, static_cast<long long>(std::floor(full_lp.min_response + 1e-6)));
                                            if (!res.has_completing_branch)
                                            {
                                                res.has_completing_branch = true;
                                                res.completing_branch_min = br_min;
                                                res.completing_branch_max = br_max;
                                            }
                                            else
                                            {
                                                res.completing_branch_min = std::min(res.completing_branch_min, br_min);
                                                res.completing_branch_max = std::max(res.completing_branch_max, br_max);
                                            }
                                        }
                                        if (!res.non_completion_certified &&
                                            (!has_verified_lb || full_lp.max_response > best_verified_lb))
                                        {
                                            has_verified_lb = true;
                                            best_verified_lb = full_lp.max_response;
                                            if (track_witness)
                                            {
                                                best_lb_steps = path_steps;
                                                best_lb_trace = build_witness_trace_steps(
                                                    net_, path_steps, full_lp.step_durations, p0.steps.size());
                                                best_lb_records = build_step_records(
                                                    path_steps, full_lp.step_durations, p0.steps.size());
                                            }
                                        }
                                        if (best_verified_lb >= window_lp.max_response - 1e-6)
                                        {
                                            break;
                                        }
                                    }
                                }
                                if (budget_exceeded)
                                {
                                    path_steps.pop_back();
                                    path_weights.pop_back();
                                    return;
                                }
                                if (!has_verified_lb || best_verified_lb < window_lp.max_response - 1e-6)
                                {
                                    res.prefix_unverified = true;
                                }
                            }
                        }
                        else
                        {
                            if (!has_best_min || window_lp.min_response < best_min)
                            {
                                has_best_min = true;
                                best_min = window_lp.min_response;
                            }
                            if (verify_prefixes &&
                                (!has_verified_min || window_lp.min_response < best_verified_min - 1e-6))
                            {
                                if (start_is_initial)
                                {
                                    has_verified_min = true;
                                    best_verified_min = window_lp.min_response;
                                }
                                else
                                {
                                    const CachedPrefixEntry &pref_entry = find_simple_prefixes(current_start_vertex);
                                    for (const CachedPrefix &p0 : pref_entry.prefixes)
                                    {
                                        if (lp_queries >= lp_query_budget_)
                                        {
                                            budget_exceeded = true;
                                            break;
                                        }
                                        std::vector<ScgPathStep> full_steps = p0.steps;
                                        full_steps.insert(full_steps.end(), path_steps.begin(), path_steps.end());
                                        std::vector<double> full_weights(p0.steps.size(), 0.0);
                                        full_weights.insert(full_weights.end(), path_weights.begin(),
                                                            path_weights.end());
                                        ++lp_queries;
                                        const PathTimingResult full_lp = solve_scg_window_lp(
                                            net_, graph_, trace_, p0.initial_id, full_steps, p0.steps.size(),
                                            full_weights, true, false, scvertex_of_);
                                        if (full_lp.solver_error)
                                        {
                                            budget_exceeded = true;
                                            break;
                                        }
                                        if (full_lp.feasible &&
                                            (!has_verified_min || full_lp.min_response < best_verified_min))
                                        {
                                            has_verified_min = true;
                                            best_verified_min = full_lp.min_response;
                                            if (best_verified_min <= window_lp.min_response + 1e-6)
                                            {
                                                break;
                                            }
                                        }
                                    }
                                    if (budget_exceeded)
                                    {
                                        path_steps.pop_back();
                                        path_weights.pop_back();
                                        return;
                                    }
                                }
                            }
                        }
                    }
                    path_steps.pop_back();
                    path_weights.pop_back();
                    continue;
                }

                // Internal edge to te.next_state.
                const std::size_t on_stack = stack_pos[te.next_state];
                if (on_stack != kNotOnStack)
                {
                    if (!maximize || res.non_completion_certified)
                    {
                        continue;
                    }
                    const std::size_t cyc_start = on_stack;
                    bool has_pos_ub = !is_inf(te.ub) ? (te.ub > 0) : (te.weight > 0.0);
                    if (!has_pos_ub)
                    {
                        for (std::size_t j = cyc_start; j < path_weights.size(); ++j)
                        {
                            if (path_weights[j] > 0.0)
                            {
                                has_pos_ub = true;
                                break;
                            }
                        }
                    }
                    if (!has_pos_ub)
                    {
                        continue;
                    }
                    if (lp_queries >= lp_query_budget_)
                    {
                        budget_exceeded = true;
                        return;
                    }
                    std::vector<ScgPathStep> cyc_test = path_steps;
                    cyc_test.push_back(step);
                    std::vector<double> cyc_weights(cyc_test.size(), 0.0);
                    for (std::size_t j = cyc_start; j < path_weights.size(); ++j)
                    {
                        cyc_weights[j] = path_weights[j];
                    }
                    cyc_weights.back() = te.weight;

                    ++lp_queries;
                    const PathTimingResult lp1 =
                        solve_scg_window_lp(net_, graph_, trace_, current_start_vertex, cyc_test, 0, cyc_weights, false,
                                            true, scvertex_of_);
                    if (lp1.solver_error)
                    {
                        budget_exceeded = true;
                        return;
                    }
                    if (!lp1.feasible || (!lp1.unbounded && lp1.max_response <= 1e-6))
                    {
                        continue;
                    }

                    if (!certify_cycles)
                    {
                        res.unverified_cycle = true;
                        continue;
                    }

                    std::vector<ScgPathStep> in_flight_prefix(
                        cyc_test.begin(), cyc_test.begin() + static_cast<std::ptrdiff_t>(cyc_start));
                    std::vector<ScgPathStep> cycle_steps(
                        cyc_test.begin() + static_cast<std::ptrdiff_t>(cyc_start), cyc_test.end());
                    std::vector<double> cycle_only_weights(
                        cyc_weights.begin() + static_cast<std::ptrdiff_t>(cyc_start), cyc_weights.end());

                    const CachedPrefixEntry &pref_entry = find_simple_prefixes(current_start_vertex);
                    for (const CachedPrefix &p0 : pref_entry.prefixes)
                    {
                        if (lp_queries >= lp_query_budget_)
                        {
                            budget_exceeded = true;
                            break;
                        }
                        std::vector<ScgPathStep> full_prefix = p0.steps;
                        full_prefix.insert(full_prefix.end(), in_flight_prefix.begin(), in_flight_prefix.end());
                        ++lp_queries;
                        const PeriodicCycleLpResult cert =
                            solve_scg_periodic_cycle_lp(net_, graph_, trace_, p0.initial_id, full_prefix, cycle_steps,
                                                        cycle_only_weights, scvertex_of_);
                        if (cert.solver_error)
                        {
                            budget_exceeded = true;
                            break;
                        }
                        if (cert.certified)
                        {
                            res.reachable = true;
                            res.infinite = true;
                            if (semantics == tdg::ChainSemantics::DataAge && can_reach_comp[te.next_state])
                            {
                                // Completing DataAge cycle (e.g. one-shot writer read repeatedly by a
                                // periodic reader): latency grows without bound, though reads still complete.
                                res.unbounded_completing = true;
                                if (track_witness)
                                {
                                    res.witness_path = name_scg_steps(net_, cyc_test);
                                }
                                return;
                            }
                            res.non_completion_certified = true;
                            res.non_completion_certificate =
                                build_non_completion_cert(net_, p0.initial_id, full_prefix, cert.prefix_durations,
                                                          cycle_steps, cert.cycle_durations, cert.cycle_duration);
                            if (track_witness)
                            {
                                res.witness_path = name_scg_steps(net_, cyc_test);
                            }
                            if (num_vertices_ > 200)
                            {
                                return;
                            }
                            break;
                        }
                    }
                    if (res.non_completion_certified || res.unbounded_completing)
                    {
                        continue;
                    }
                    if (budget_exceeded)
                    {
                        return;
                    }
                    res.unverified_cycle = true;
                    continue;
                }

                const bool next_need_deadlock =
                    track_deadlocks && maximize && !res.has_deadlock_branch && !can_reach_deadlock.empty() &&
                    can_reach_deadlock[te.next_state];
                if (!can_reach_comp[te.next_state] &&
                    (!maximize || ((!can_reach_pos_cycle[te.next_state] || (!certify_cycles && res.unverified_cycle)) &&
                                   !next_need_deadlock)))
                {
                    continue;
                }
                const long long next_ub =
                    (is_inf(te.ub) || prefix_ub >= kInfBound) ? kInfBound : prefix_ub + static_cast<long long>(te.ub);
                const long long next_lb =
                    (is_inf(te.lb) || prefix_lb >= kInfBound) ? kInfBound : prefix_lb + static_cast<long long>(te.lb);
                const long long next_inact_ub = (is_inf(te.inactive_ub) || prefix_inactive_ub >= kInfBound)
                                                    ? kInfBound
                                                    : prefix_inactive_ub + static_cast<long long>(te.inactive_ub);

                const std::size_t pos = path_steps.size();
                path_steps.push_back(step);
                path_weights.push_back(te.weight);
                stack_pos[te.next_state] = pos + 1;
                dfs(te.next_state, next_ub, next_lb, next_inact_ub);
                stack_pos[te.next_state] = kNotOnStack;
                path_steps.pop_back();
                path_weights.pop_back();
            }
        };

    for (std::size_t s : starts)
    {
        if (s >= num_vertices_ || should_stop())
        {
            break;
        }
        current_start_vertex = s;
        const std::size_t start_st = enc(s, start_mode);
        path_steps.clear();
        path_weights.clear();
        stack_pos[start_st] = 0;
        dfs(start_st, 0, 0, 0);
        stack_pos[start_st] = kNotOnStack;
    }

    // If a prefix-verified concrete path achieved the global window upper bound, clear any
    // earlier prefix_unverified flag raised on strictly smaller window paths.
    if (maximize && has_verified_lb && has_window_ub && !window_ub_unbounded &&
        best_verified_lb >= best_window_ub - 1e-6)
    {
        res.prefix_unverified = false;
    }

    res.budget_exceeded = budget_exceeded;
    res.exact = !budget_exceeded && !res.unverified_cycle && !res.prefix_unverified && !res.has_deadlock_branch;
    if (maximize)
    {
        res.has_verified_lb = has_verified_lb;
        if (has_verified_lb)
        {
            // Sound integer lower bound: floor(+1e-6) matches exact integer optima while
            // never rounding fractional continuous optima upward.
            res.verified_lb = std::max<long long>(0, static_cast<long long>(std::floor(best_verified_lb + 1e-6)));
        }
        if (res.non_completion_certified || res.unbounded_completing)
        {
            res.infinite = true;
            return res;
        }
        if (budget_exceeded || res.unverified_cycle || window_ub_unbounded || !has_window_ub)
        {
            res.has_upper_bound = false;
            res.infinite = true;
            if (track_witness && has_verified_lb)
            {
                res.witness_path = name_scg_steps(net_, best_lb_steps);
                res.witness_trace = best_lb_trace;
                res.witness_step_records = best_lb_records;
            }
            return res;
        }
        res.has_upper_bound = true;
        res.upper_bound = std::max<long long>(0, static_cast<long long>(std::ceil(best_window_ub - 1e-6)));
        res.value = res.upper_bound;
        if (res.has_deadlock_branch)
        {
            res.infinite = true;
        }
        if (track_witness)
        {
            const bool prefer_verified =
                has_verified_lb && !best_lb_steps.empty() && best_verified_lb >= best_window_ub - 1e-6;
            const auto &chosen_steps =
                prefer_verified ? best_lb_steps : (!best_ub_steps.empty() ? best_ub_steps : best_lb_steps);
            res.witness_path = name_scg_steps(net_, chosen_steps);
            res.witness_trace =
                prefer_verified ? best_lb_trace : (!best_ub_steps.empty() ? best_ub_trace : best_lb_trace);
            res.witness_step_records =
                prefer_verified ? best_lb_records : (!best_ub_steps.empty() ? best_ub_records : best_lb_records);
        }
        return res;
    }

    if (has_best_min)
    {
        res.has_upper_bound = true;
        res.value = std::max<long long>(0, static_cast<long long>(std::floor(best_min + 1e-6)));
        res.upper_bound = res.value;
        if (verify_prefixes)
        {
            if (has_verified_min)
            {
                res.verified_lb = std::max<long long>(0, static_cast<long long>(std::ceil(best_verified_min - 1e-6)));
                res.has_verified_lb = true;
                res.prefix_unverified = false;
            }
            else
            {
                res.prefix_unverified = true;
            }
        }
        else
        {
            res.verified_lb = res.value;
            res.has_verified_lb = true;
        }
    }
    return res;
}

/// Computes per-task timing metrics (WCRT/BCRT/jitter/interference/blocking/spin-wait/
/// preemptions/decomposition/verdicts) and records BCRT verification state for symmetry pooling.
void MetricsAnalyzer::compute_task_timing(MetricsReport &report)
{
    task_bcrt_lb_complete_.clear();
    task_bcrt_verified_.clear();
    task_verified_bcrt_ub_.clear();

    auto run_dp = [&](const TaskTopology &task, const std::function<int(std::size_t, const Edge &)> &weight,
                      bool maximize, const std::vector<std::size_t> &starts) -> DPResult {
        if (starts.empty() || num_vertices_ == 0)
        {
            return {};
        }
        std::vector<char> active(num_vertices_, 0);
        std::vector<std::vector<DpTransEdge>> adj(num_vertices_);
        std::vector<std::vector<std::size_t>> rev_adj(num_vertices_);
        std::queue<std::size_t> q;
        for (const std::size_t s : starts)
        {
            if (s < num_vertices_ && !active[s])
            {
                active[s] = 1;
                q.push(s);
            }
        }
        while (!q.empty())
        {
            const std::size_t v = q.front();
            q.pop();
            for (const Edge &e : out_edges_[v])
            {
                const int w = weight(v, e);
                if (edge_completes_task(task, v, e))
                {
                    adj[v].push_back(DpTransEdge{0, true, w});
                }
                else if (task_pending(task, e.target))
                {
                    adj[v].push_back(DpTransEdge{e.target, false, w});
                    rev_adj[e.target].push_back(v);
                    if (!active[e.target])
                    {
                        active[e.target] = 1;
                        q.push(e.target);
                    }
                }
            }
        }
        return solve_exact_window_dp(num_vertices_, starts, adj, rev_adj, active, maximize);
    };

    const bool has_zones = has_valid_zones();

    for (const TaskTopology &task : tasks_)
    {
        TaskMetrics tm;
        tm.name = task.name;
        tm.core = task.core;
        tm.priority = task.priority;
        tm.wcet = task.wcet;
        tm.bcet = task.bcet;
        tm.period = task.period;
        tm.deadline = task.deadline;
        tm.is_isr = task.is_isr;
        tm.irq_priority = task.irq_priority;
        tm.maskable = task.maskable;
        tm.nested = task.nested;
        tm.has_deadline = task.deadline > 0;
        tm.has_max_response_jitter = task.max_response_jitter.has_value();
        tm.max_response_jitter = task.max_response_jitter.value_or(0);
        const bool cli_susp_applies =
            check_max_suspension_ && suspension_threshold_.has_value() &&
            (suspension_focus_task_.empty() || task.name == suspension_focus_task_);
        tm.has_max_suspension_bound = task.max_suspension.has_value() || cli_susp_applies;

        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            tm.max_in_flight = std::max(tm.max_in_flight, count_task_in_flight(task, v));
        }
        const bool multi_job_overlap = tm.max_in_flight > 1;
        const bool observation_usable = observation_ && !multi_job_overlap;

        const std::vector<std::size_t> release_states = collect_release_states(task, &tm.activations);
        tm.observed = !release_states.empty();

        if (tm.observed)
        {
            const auto w_dwell_max = [&](std::size_t, const Edge &e) { return e.dwell_max; };
            const auto w_dwell_min = [&](std::size_t, const Edge &e) { return e.dwell_min; };
            const auto w_interf = [&](std::size_t v, const Edge &e) {
                return task_interfered(task, v) ? e.dwell_max : 0;
            };
            const auto w_block = [&](std::size_t v, const Edge &e) {
                return task_blocked_by_lower(task, v) ? e.dwell_max : 0;
            };
            const auto w_init_wait = [&](std::size_t v, const Edge &e) {
                return task_waiting_initial(task, v) ? e.dwell_max : 0;
            };
            const auto w_spin = [&](std::size_t v, const Edge &e) { return task_spinning(task, v) ? e.dwell_max : 0; };
            const auto w_preempt = [&](std::size_t v, const Edge &e) {
                return (task_active(task, v) && !task_has_active_recovery(task, v) && task_suspended(task, e.target))
                           ? 1
                           : 0;
            };

            // Sound upper bound on total active time of a single non-restarted job without recovery transitions.
            long long task_active_cap = -1;
            const bool is_restart_core =
                trace_ != nullptr && trace_->policy_for_core(task.core) == tdg::SchedulePolicy::FixedRestart;
            if (!multi_job_overlap && !is_restart_core && task.recovery_transitions.empty() &&
                !task.all_transitions.empty())
            {
                bool all_finite = true;
                long long sum_latest = 0;
                for (const std::size_t tid : task.all_transitions)
                {
                    if (tid >= net_.num_transitions())
                    {
                        all_finite = false;
                        break;
                    }
                    const int lat = net_.transition(TransitionId{tid}).time_interval.effective_latest();
                    if (is_inf(lat))
                    {
                        all_finite = false;
                        break;
                    }
                    sum_latest += lat;
                }
                if (all_finite)
                {
                    task_active_cap = sum_latest;
                }
            }

            bool scg_lp_used = false;
            bool capped = false;
            bool infinite_proven = false;
            bool upper_bound_complete = true;
            bool bcrt_verified = false;
            bool bcrt_lb_complete = false;
            long long verified_bcrt_ub = 0;
            const long long bcrt_floor = static_cast<long long>(tm.bcet) + task.suspend_min;
            std::optional<std::chrono::steady_clock::time_point> lp_t0;

            const auto dbm_t0 = std::chrono::steady_clock::now();
            const DPResult dp_max = run_dp(task, w_dwell_max, true, release_states);
            const DPResult dp_lb = wcrt_lb_valid_ ? run_dp(task, w_dwell_min, true, release_states) : DPResult{};
            const DPResult dp_min = run_dp(task, w_dwell_min, false, release_states);
            const auto dbm_t1 = std::chrono::steady_clock::now();
            report.dbm_query_ms += std::chrono::duration<double, std::milli>(dbm_t1 - dbm_t0).count();

            tm.raw_dbm_wcrt = dp_max.reachable ? to_time(dp_max) : TimeValue{0, true};
            tm.raw_dbm_wcrt_lb = (wcrt_lb_valid_ && dp_lb.reachable) ? to_time(dp_lb) : TimeValue{0, false};
            tm.raw_dbm_bcrt = dp_min.reachable ? to_time(dp_min) : TimeValue{0, true};
            if (!tm.raw_dbm_bcrt.infinite && bcrt_floor > tm.raw_dbm_bcrt.value)
            {
                tm.raw_dbm_bcrt.value = bcrt_floor;
            }

            auto populate_decomposition = [&](const WindowEvalResult &wcrt_res) {
                int inferred_delta = 0;
                for (std::size_t r_tid : task.recovery_transitions)
                {
                    if (r_tid < net_.num_transitions())
                    {
                        inferred_delta = net_.transition(TransitionId{r_tid}).time_interval.effective_earliest();
                        break;
                    }
                }
                tm.wcrt_decomposition.recovery_cost_param = inferred_delta;
                if (tm.non_completion_certified || tm.wcrt.infinite)
                {
                    tm.wcrt_decomposition.available = true;
                    tm.wcrt_decomposition.completed = false;
                }
                else if (!wcrt_res.witness_step_records.empty())
                {
                    WitnessDecomposition &decomp = tm.wcrt_decomposition;
                    decomp.available = true;
                    decomp.completed = true;
                    double t_now = 0.0;
                    bool seen_first_dispatch = false;
                    bool seen_positive_service = false;
                    bool in_post_service_interruption = false;
                    bool had_positive_offcore_in_episode = false;

                    auto contains_tid = [](const std::vector<std::size_t> &vec, std::size_t val) {
                        return std::find(vec.begin(), vec.end(), val) != vec.end();
                    };

                    for (std::size_t k_idx = 0; k_idx < wcrt_res.witness_step_records.size(); ++k_idx)
                    {
                        const auto &rec = wcrt_res.witness_step_records[k_idx];
                        const std::size_t v = rec.source_compact_id;
                        const double d = std::max(0.0, rec.duration);
                        const double t_start = t_now;
                        const double t_end = t_now + d;
                        t_now = t_end;

                        std::string category = "other_wait";
                        if (v < num_vertices_)
                        {
                            const engine::DiscreteLayout *dl = discrete_of_[v];
                            bool active_recovery = false;
                            for (std::size_t r_tid : task.recovery_transitions)
                            {
                                if (engine::contains(dl->priority_enabled, r_tid))
                                {
                                    active_recovery = true;
                                    break;
                                }
                            }
                            bool active_exec = false;
                            if (!active_recovery)
                            {
                                for (std::size_t e_tid : task.exec_transitions)
                                {
                                    if (engine::contains(dl->priority_enabled, e_tid))
                                    {
                                        active_exec = true;
                                        break;
                                    }
                                }
                            }
                            bool active_spin = false;
                            for (std::size_t sa_tid : task.spin_acquire_transitions)
                            {
                                if (engine::contains(dl->priority_enabled, sa_tid))
                                {
                                    active_spin = true;
                                    break;
                                }
                            }
                            bool active_self_suspend = false;
                            for (std::size_t ss_tid : task.suspend_transitions)
                            {
                                if (engine::contains(dl->priority_enabled, ss_tid))
                                {
                                    active_self_suspend = true;
                                    break;
                                }
                            }
                            bool waiting_on_mutex = false;
                            for (std::size_t rp : task.lock_request_places)
                            {
                                if (rp < dl->marking.size() && dl->marking[rp] > 0)
                                {
                                    waiting_on_mutex = true;
                                    break;
                                }
                            }

                            if (active_recovery)
                            {
                                category = "recovery";
                                if (!seen_first_dispatch)
                                {
                                    seen_first_dispatch = true;
                                    decomp.first_dispatch_time = t_start;
                                }
                                if (d > 1e-9 && in_post_service_interruption && had_positive_offcore_in_episode)
                                {
                                    ++decomp.true_resumptions;
                                    in_post_service_interruption = false;
                                    had_positive_offcore_in_episode = false;
                                }
                                decomp.recovery_time += d;
                                if (contains_tid(task.recovery_transitions, rec.transition_id))
                                {
                                    ++decomp.recovery_firings;
                                }
                            }
                            else if (active_exec)
                            {
                                category = "service";
                                if (!seen_first_dispatch)
                                {
                                    seen_first_dispatch = true;
                                    decomp.first_dispatch_time = t_start;
                                }
                                if (d > 1e-9)
                                {
                                    if (in_post_service_interruption && had_positive_offcore_in_episode)
                                    {
                                        ++decomp.true_resumptions;
                                    }
                                    in_post_service_interruption = false;
                                    had_positive_offcore_in_episode = false;
                                    seen_positive_service = true;
                                }
                                decomp.service_time += d;
                            }
                            else if (active_self_suspend)
                            {
                                category = "self_suspend";
                                decomp.inter_segment_wait += d;
                            }
                            else if (active_spin || task_spinning(task, v))
                            {
                                category = "spin_wait";
                                decomp.spin_wait += d;
                            }
                            else if (waiting_on_mutex && !task_suspended(task, v))
                            {
                                category = "lock_wait";
                                decomp.lock_wait += d;
                            }
                            else if (!seen_first_dispatch)
                            {
                                bool lock_missing = false;
                                for (std::size_t lp : task.lock_places)
                                {
                                    if (lp < dl->marking.size() && dl->marking[lp] == 0)
                                    {
                                        lock_missing = true;
                                        break;
                                    }
                                }
                                if (lock_missing && !task_at_entry(task, v))
                                {
                                    category = "lock_wait";
                                    decomp.lock_wait += d;
                                }
                                else
                                {
                                    category = "initial_queue";
                                    decomp.initial_queue += d;
                                }
                            }
                            else if (task_suspended(task, v) || task_at_entry(task, v) || seen_positive_service)
                            {
                                category = "interruption";
                                if (seen_positive_service)
                                {
                                    if (!in_post_service_interruption)
                                    {
                                        in_post_service_interruption = true;
                                        had_positive_offcore_in_episode = false;
                                        ++decomp.preemption_episodes;
                                    }
                                    if (d > 1e-9)
                                    {
                                        had_positive_offcore_in_episode = true;
                                    }
                                }
                                decomp.interruption_time += d;
                            }
                            else if (!task.locks.empty())
                            {
                                category = "lock_wait";
                                decomp.lock_wait += d;
                            }
                            else
                            {
                                category = "inter_segment_wait";
                                decomp.inter_segment_wait += d;
                            }
                        }
                        else
                        {
                            decomp.other_wait += d;
                        }

                        decomp.events.push_back(WitnessDecompositionEvent{
                            k_idx, transition_name_or_id(net_, rec.transition_id), std::move(category), t_start, t_end,
                            d});
                    }

                    decomp.total_response = t_now;
                    decomp.first_dispatch_to_completion =
                        seen_first_dispatch ? std::max(0.0, t_now - decomp.first_dispatch_time) : 0.0;
                    const double parts_sum = decomp.initial_queue + decomp.service_time + decomp.interruption_time +
                                             decomp.recovery_time + decomp.spin_wait + decomp.lock_wait +
                                             decomp.inter_segment_wait + decomp.other_wait;
                    decomp.identity_residual = std::fabs(decomp.total_response - parts_sum);
                }
            };

            auto classify_prefix_status = [](const WindowEvalResult &r) -> std::string {
                if (r.non_completion_certified)
                {
                    return "non_completion";
                }
                if (r.has_deadlock_branch)
                {
                    return "deadlock_branch";
                }
                if (r.budget_exceeded)
                {
                    return "budget_exceeded";
                }
                if (r.unverified_cycle)
                {
                    return "unverified_cycle";
                }
                if (r.prefix_unverified)
                {
                    return "prefix_unverified";
                }
                return "verified";
            };

            if (observation_usable)
            {
                int cap = kInfTime;
                if (saturate_observation_)
                {
                    cap = engine::task_observation_cap(tm.deadline, tm.period);
                    if (is_inf(cap))
                    {
                        cap = engine::fallback_observation_cap(net_, probes_);
                    }
                }
                const CompletionObservation obs = observe_completions(task, cap);
                if (!obs.has_completion)
                {
                    tm.wcrt.infinite = true;
                    upper_bound_complete = false;
                    infinite_proven = false;
                    tm.wcrt_evidence = "undecided";
                    tm.undecided_reason = "no_completion_observed";
                }
                else if (obs.infinite)
                {
                    tm.wcrt.infinite = true;
                    infinite_proven = wcrt_lb_valid_;
                    if (obs.capped)
                    {
                        capped = true;
                        tm.wcrt_capped = true;
                        tm.wcrt.value = obs.value;
                    }
                    if (tm.has_deadline && obs.capped)
                    {
                        tm.worst_case_path = build_witness_path(release_states, obs.witness_target);
                    }
                }
                else
                {
                    tm.wcrt.value = obs.value;
                    if (obs.capped)
                    {
                        capped = true;
                        tm.wcrt_capped = true;
                        tm.wcrt.infinite = true;
                        infinite_proven = wcrt_lb_valid_;
                    }
                    if (tm.has_deadline && (obs.capped || obs.value > tm.deadline))
                    {
                        const auto [witness_start, witness_steps] =
                            bfs_shortest_scg_steps(num_vertices_, out_edges_, release_states, obs.witness_target);
                        if (witness_start < num_vertices_)
                        {
                            tm.worst_case_path = name_scg_steps(net_, witness_steps);
                        }
                        if (!exact_ && !witness_steps.empty())
                        {
                            if (has_zones)
                            {
                                const std::vector<double> zero_w(witness_steps.size(), 0.0);
                                const PathTimingResult lp_res = solve_scg_window_lp(
                                    net_, graph_, trace_, witness_start, witness_steps, 0, zero_w, true, false,
                                    scvertex_of_);
                                if (!lp_res.solver_error && !lp_res.feasible)
                                {
                                    tm.worst_case_path.clear();
                                }
                            }
                            else if (initial_compact_set_.contains(witness_start) && trace_ != nullptr &&
                                     !trace_->has_interrupts() &&
                                     (trace_->policy == tdg::SchedulePolicy::Fixed ||
                                      trace_->policy == tdg::SchedulePolicy::FixedResume) &&
                                     std::all_of(trace_->core_policies.begin(), trace_->core_policies.end(),
                                                 [](const auto &kv) {
                                                     return kv.second == tdg::SchedulePolicy::Fixed ||
                                                            kv.second == tdg::SchedulePolicy::FixedResume;
                                                 }))
                            {
                                std::vector<std::size_t> seq;
                                seq.reserve(witness_steps.size());
                                for (const ScgPathStep &st : witness_steps)
                                {
                                    seq.push_back(st.transition_id);
                                }
                                const PathTimingResult lp_res = verify_path_timing_lp(net_, seq);
                                if (!lp_res.solver_error && !lp_res.feasible)
                                {
                                    tm.worst_case_path.clear();
                                }
                            }
                        }
                    }
                }
                if (wcrt_lb_valid_)
                {
                    if (capped || !tm.wcrt.infinite)
                    {
                        tm.wcrt_lb.value = tm.wcrt.value;
                        tm.wcrt_lb.infinite = false;
                        tm.has_completed_wcrt_lb = true;
                        tm.completed_wcrt_lb = tm.wcrt_lb;
                    }
                    else
                    {
                        tm.wcrt_lb.infinite = true;
                    }
                }
                if (!tm.wcrt.infinite)
                {
                    tm.has_completed_wcrt_ub = true;
                    tm.completed_wcrt_ub = tm.wcrt;
                }
                tm.wcrt_interval_tight =
                    wcrt_lb_valid_ && !tm.wcrt.infinite && !tm.wcrt_lb.infinite && tm.wcrt.value == tm.wcrt_lb.value;
                tm.wcrt_exact = !capped && !tm.wcrt.infinite && exact_;
                if (tm.wcrt_evidence.empty())
                {
                    tm.wcrt_evidence =
                        tm.wcrt_exact ? "exact_observation" : (capped ? "observation_capped" : "bounded_interval");
                }
                if (!tm.wcrt_exact && tm.undecided_reason.empty())
                {
                    tm.undecided_reason = capped ? "observation_capped"
                                                 : (!graph_complete() ? "graph_truncated" : "dbm_overapproximation");
                }
            }
            else if (exact_wcrt_ && has_zones && wcrt_lb_valid_)
            {
                scg_lp_used = true;
                lp_t0 = std::chrono::steady_clock::now();
                const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
                const WindowEvalResult wcrt_res =
                    evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max, w_dwell_min, true, true, true,
                                       true, /*compute_branch_min=*/true, /*stop_at_lb=*/-1.0, task_active_cap);
                apply_lp_wcrt_fields(tm, wcrt_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                     upper_bound_complete);
                tm.window_states = wcrt_res.window_states;
                tm.window_edges = wcrt_res.window_edges;
                tm.prefix_verified =
                    !wcrt_res.prefix_unverified && !wcrt_res.unverified_cycle && !wcrt_res.budget_exceeded;
                tm.prefix_status = classify_prefix_status(wcrt_res);
                populate_decomposition(wcrt_res);
            }
            else
            {
                tm.prefix_verified = false;
                tm.prefix_status = "raw_dbm_only";
                infinite_proven = false;
                if (!dp_max.reachable)
                {
                    tm.wcrt = TimeValue{0, true};
                    tm.wcrt_lb = TimeValue{0, false};
                    upper_bound_complete = false;
                    tm.has_completed_wcrt_lb = false;
                    tm.completed_wcrt_lb = TimeValue{0, false};
                    tm.has_completed_wcrt_ub = false;
                    tm.completed_wcrt_ub = TimeValue{0, true};
                    tm.wcrt_interval_tight = false;
                    tm.wcrt_exact = false;
                    tm.wcrt_evidence = "undecided";
                    tm.undecided_reason = "unreachable_completion";
                }
                else
                {
                    // Raw DBM dwell_min paths are only concretely certified on non-stopwatch nets (t2 == 0).
                    const bool dbm_lb_certified = wcrt_lb_valid_ && report.t2_transitions == 0 && dp_lb.reachable;
                    tm.wcrt = to_time(dp_max);
                    tm.wcrt_lb = dbm_lb_certified ? to_time(dp_lb) : TimeValue{0, false};
                    upper_bound_complete = !tm.wcrt.infinite;
                    tm.has_completed_wcrt_lb = dbm_lb_certified && !tm.wcrt_lb.infinite;
                    tm.completed_wcrt_lb = tm.has_completed_wcrt_lb ? tm.wcrt_lb : TimeValue{0, false};
                    tm.has_completed_wcrt_ub = !tm.wcrt.infinite;
                    tm.completed_wcrt_ub = tm.wcrt;
                    tm.wcrt_interval_tight = dbm_lb_certified && !tm.wcrt.infinite && !tm.wcrt_lb.infinite &&
                                             tm.wcrt.value == tm.wcrt_lb.value;
                    tm.wcrt_exact = tm.wcrt_interval_tight && exact_ && graph_complete();
                    tm.wcrt_evidence =
                        tm.wcrt_exact ? "exact_dbm" : (tm.wcrt.infinite ? "undecided" : "bounded_interval");
                    if (!tm.wcrt_exact)
                    {
                        tm.undecided_reason = tm.wcrt.infinite
                                                  ? "unverified_cycle"
                                                  : (!graph_complete() ? "graph_truncated" : "dbm_overapproximation");
                    }
                }
            }

            // Single-completion window truncation cannot certify a sound finite upper bound when
            // multiple jobs of the same task overlap in flight simultaneously (e.g. task_place_capacity > 1).
            if (multi_job_overlap && !infinite_proven && !tm.non_completion_certified)
            {
                upper_bound_complete = false;
                tm.wcrt_exact = false;
                tm.has_completed_wcrt_ub = false;
                if (tm.wcrt_evidence == "exact_lp" || tm.wcrt_evidence == "exact_dbm" ||
                    tm.wcrt_evidence == "exact_observation" || tm.wcrt_evidence == "bounded_interval")
                {
                    tm.wcrt_evidence = "undecided";
                    tm.undecided_reason = "multi_job_overlap";
                }
            }

            if (scg_lp_used)
            {
                const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
                const bool bcrt_verify_prefixes = tm.has_max_response_jitter;
                const WindowEvalResult bcrt_res =
                    evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max, w_dwell_min, false, false,
                                       /*verify_prefixes=*/bcrt_verify_prefixes, false, false,
                                       static_cast<double>(bcrt_floor));
                if (!bcrt_res.reachable || !bcrt_res.has_upper_bound)
                {
                    tm.bcrt.infinite = true;
                }
                else
                {
                    tm.bcrt.value = bcrt_res.value;
                    bcrt_lb_complete = !bcrt_res.budget_exceeded;
                    if (bcrt_verify_prefixes && !multi_job_overlap && bcrt_res.has_verified_lb &&
                        !bcrt_res.prefix_unverified)
                    {
                        bcrt_verified = true;
                        verified_bcrt_ub = bcrt_res.verified_lb;
                    }
                }

                // Fast-path secondary metrics when the O(|V|+|E|) DBM DP upper bound is already 0.
                const auto zero_lb = [](std::size_t, const Edge &) { return 0; };
                const DPResult interf_dp = run_dp(task, w_interf, true, release_states);
                if (interf_dp.infinite || interf_dp.value > 0)
                {
                    const auto interf_w = [&](std::size_t v, const Edge &) {
                        return task_interfered(task, v) ? 1.0 : 0.0;
                    };
                    const WindowEvalResult interf_res =
                        evaluate_window_lp({&task}, release_states, interf_w, w_interf, zero_lb, true, false, false,
                                           true, false, -1.0, -1, tdg::ChainSemantics::Precedence, {}, false, {},
                                           /*track_deadlocks=*/false);
                    if (interf_res.infinite)
                    {
                        tm.worst_interference.infinite = true;
                    }
                    else if (interf_res.reachable && interf_res.has_upper_bound)
                    {
                        tm.worst_interference.value = interf_res.upper_bound;
                    }
                }

                const DPResult block_dp = run_dp(task, w_block, true, release_states);
                if (block_dp.infinite || block_dp.value > 0)
                {
                    const auto block_w = [&](std::size_t v, const Edge &) {
                        return task_blocked_by_lower(task, v) ? 1.0 : 0.0;
                    };
                    const WindowEvalResult block_res =
                        evaluate_window_lp({&task}, release_states, block_w, w_block, zero_lb, true, false, false, true,
                                           false, -1.0, -1, tdg::ChainSemantics::Precedence, {}, false, {},
                                           /*track_deadlocks=*/false);
                    if (block_res.infinite)
                    {
                        tm.worst_blocking.infinite = true;
                    }
                    else if (block_res.reachable && block_res.has_upper_bound)
                    {
                        tm.worst_blocking.value = block_res.upper_bound;
                    }
                }

                const DPResult init_wait_dp = run_dp(task, w_init_wait, true, release_states);
                if (init_wait_dp.infinite || init_wait_dp.value > 0)
                {
                    const auto init_wait_w = [&](std::size_t v, const Edge &) {
                        return task_waiting_initial(task, v) ? 1.0 : 0.0;
                    };
                    const WindowEvalResult init_wait_res =
                        evaluate_window_lp({&task}, release_states, init_wait_w, w_init_wait, zero_lb, true, false,
                                           false, true, false, -1.0, -1, tdg::ChainSemantics::Precedence, {}, false, {},
                                           /*track_deadlocks=*/false);
                    if (init_wait_res.infinite)
                    {
                        tm.worst_initial_wait.infinite = true;
                    }
                    else if (init_wait_res.reachable && init_wait_res.has_upper_bound)
                    {
                        tm.worst_initial_wait.value = init_wait_res.upper_bound;
                    }
                }

                if (!task.spin_wait_places.empty())
                {
                    const DPResult spin_dp = run_dp(task, w_spin, true, release_states);
                    if (spin_dp.infinite || spin_dp.value > 0)
                    {
                        const auto spin_w = [&](std::size_t v, const Edge &) {
                            return task_spinning(task, v) ? 1.0 : 0.0;
                        };
                        const WindowEvalResult spin_res =
                            evaluate_window_lp({&task}, release_states, spin_w, w_spin, zero_lb, true, false, false,
                                               true, false, -1.0, -1, tdg::ChainSemantics::Precedence, {}, false, {},
                                               /*track_deadlocks=*/false);
                        if (spin_res.infinite)
                        {
                            tm.worst_spin_wait.infinite = true;
                        }
                        else if (spin_res.reachable && spin_res.has_upper_bound)
                        {
                            tm.worst_spin_wait.value = spin_res.upper_bound;
                        }
                    }
                }

                // R_disp interval [min, max]: first dispatch to completion.
                // When initial wait is identically 0 across the entire window, R_disp == [BCRT, WCRT].
                if (!init_wait_dp.infinite && init_wait_dp.value == 0)
                {
                    tm.r_disp_min = tm.bcrt;
                    if (!tm.r_disp_min.infinite && tm.r_disp_min.value < bcrt_floor)
                    {
                        tm.r_disp_min.value = bcrt_floor;
                    }
                    tm.r_disp_max = tm.wcrt;
                    if (!tm.r_disp_max.infinite && !tm.r_disp_min.infinite &&
                        tm.r_disp_max.value < tm.r_disp_min.value)
                    {
                        tm.r_disp_max.value = tm.r_disp_min.value;
                    }
                }
                else
                {
                    const auto rdisp_w = [&](std::size_t v, const Edge &) {
                        return task_waiting_initial(task, v) ? 0.0 : 1.0;
                    };
                    const auto w_rdisp_max = [&](std::size_t v, const Edge &e) {
                        return task_waiting_initial(task, v) ? 0 : e.dwell_max;
                    };
                    const auto w_rdisp_min = [&](std::size_t v, const Edge &e) {
                        return task_waiting_initial(task, v) ? 0 : e.dwell_min;
                    };
                    const WindowEvalResult rdisp_min_res =
                        evaluate_window_lp({&task}, release_states, rdisp_w, w_rdisp_max, w_rdisp_min, false, false,
                                           false, false, false, static_cast<double>(bcrt_floor));
                    if (!rdisp_min_res.reachable || !rdisp_min_res.has_upper_bound)
                    {
                        tm.r_disp_min.infinite = true;
                    }
                    else
                    {
                        tm.r_disp_min.value = std::max<long long>(bcrt_floor, rdisp_min_res.value);
                    }
                    if (tm.non_completion_certified || tm.wcrt.infinite)
                    {
                        tm.r_disp_max.infinite = true;
                    }
                    else
                    {
                        const WindowEvalResult rdisp_max_res =
                            evaluate_window_lp({&task}, release_states, rdisp_w, w_rdisp_max, w_rdisp_min, true, false,
                                               true, true, /*compute_branch_min=*/false, /*stop_at_lb=*/-1.0,
                                               task_active_cap);
                        if (rdisp_max_res.infinite || !rdisp_max_res.has_upper_bound)
                        {
                            tm.r_disp_max.infinite = true;
                        }
                        else
                        {
                            tm.r_disp_max.value = std::max<long long>(
                                tm.r_disp_min.infinite ? bcrt_floor : tm.r_disp_min.value, rdisp_max_res.upper_bound);
                        }
                    }
                }

                if (lp_t0.has_value())
                {
                    report.path_lp_ms +=
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - *lp_t0).count();
                }
            }
            else
            {
                const auto dbm_t2 = std::chrono::steady_clock::now();
                if (!dp_min.reachable)
                {
                    tm.bcrt = TimeValue{0, true};
                    bcrt_lb_complete = false;
                }
                else
                {
                    tm.bcrt = tm.raw_dbm_bcrt;
                    bcrt_lb_complete = !tm.bcrt.infinite;
                }
                tm.worst_interference = to_time(run_dp(task, w_interf, true, release_states));
                tm.worst_blocking = to_time(run_dp(task, w_block, true, release_states));
                tm.worst_initial_wait = to_time(run_dp(task, w_init_wait, true, release_states));
                if (!task.spin_wait_places.empty())
                {
                    tm.worst_spin_wait = to_time(run_dp(task, w_spin, true, release_states));
                }
                const auto w_rdisp_max = [&](std::size_t v, const Edge &e) {
                    return task_waiting_initial(task, v) ? 0 : e.dwell_max;
                };
                const auto w_rdisp_min = [&](std::size_t v, const Edge &e) {
                    return task_waiting_initial(task, v) ? 0 : e.dwell_min;
                };
                const DPResult rdisp_min_dp = run_dp(task, w_rdisp_min, false, release_states);
                tm.r_disp_min = rdisp_min_dp.reachable ? to_time(rdisp_min_dp) : TimeValue{0, true};
                if (!tm.r_disp_min.infinite && tm.r_disp_min.value < bcrt_floor)
                {
                    tm.r_disp_min.value = bcrt_floor;
                }
                const DPResult rdisp_max_dp = run_dp(task, w_rdisp_max, true, release_states);
                tm.r_disp_max = rdisp_max_dp.reachable ? to_time(rdisp_max_dp) : TimeValue{0, true};
                if (!tm.r_disp_max.infinite && !tm.r_disp_min.infinite && tm.r_disp_max.value < tm.r_disp_min.value)
                {
                    tm.r_disp_max.value = tm.r_disp_min.value;
                }
                report.dbm_query_ms +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dbm_t2).count();
            }

            if (!ablate_target_task_.empty() && task.name == ablate_target_task_ && has_zones)
            {
                TargetTaskAblation &ab = report.target_ablation;
                ab.evaluated = true;
                ab.task = task.name;

                const auto t_dbm0 = std::chrono::steady_clock::now();
                const DPResult ab_dp_max = run_dp(task, w_dwell_max, true, release_states);
                const DPResult ab_dp_min = run_dp(task, w_dwell_min, false, release_states);
                const auto t_dbm1 = std::chrono::steady_clock::now();
                ab.engine_dbm_ms = std::chrono::duration<double, std::milli>(t_dbm1 - t_dbm0).count();
                ab.dbm_wcrt = ab_dp_max.reachable ? to_time(ab_dp_max) : TimeValue{0, true};
                ab.dbm_bcrt = ab_dp_min.reachable ? to_time(ab_dp_min) : TimeValue{0, true};
                if (!ab.dbm_bcrt.infinite && bcrt_floor > ab.dbm_bcrt.value)
                {
                    ab.dbm_bcrt.value = bcrt_floor;
                }

                const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
                const auto t_loc0 = std::chrono::steady_clock::now();
                const WindowEvalResult local_res =
                    evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max, w_dwell_min, true, false, false,
                                       false, false, -1.0, task_active_cap);
                const auto t_loc1 = std::chrono::steady_clock::now();
                ab.engine_local_lp_ms = std::chrono::duration<double, std::milli>(t_loc1 - t_loc0).count();
                ab.window_states = local_res.window_states;
                ab.window_edges = local_res.window_edges;
                ab.local_lp_wcrt = (local_res.has_upper_bound && !local_res.has_deadlock_branch)
                                       ? TimeValue{local_res.upper_bound, false}
                                       : TimeValue{0, true};

                const auto t_ful0 = std::chrono::steady_clock::now();
                const WindowEvalResult full_res =
                    evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max, w_dwell_min, true, true, true,
                                       true, /*compute_branch_min=*/true, -1.0, task_active_cap);
                const WindowEvalResult full_min =
                    evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max, w_dwell_min, false, false,
                                       /*verify_prefixes=*/tm.has_max_response_jitter, false, false,
                                       static_cast<double>(bcrt_floor));
                const auto t_ful1 = std::chrono::steady_clock::now();
                ab.engine_full_lp_ms = std::chrono::duration<double, std::milli>(t_ful1 - t_ful0).count();
                ab.lp_wcrt = (full_res.has_upper_bound && !full_res.has_deadlock_branch)
                                 ? TimeValue{full_res.upper_bound, false}
                                 : TimeValue{0, true};
                ab.lp_bcrt = (full_min.reachable && full_min.has_upper_bound) ? TimeValue{full_min.value, false}
                                                                              : TimeValue{0, true};
                if (!ab.lp_bcrt.infinite && bcrt_floor > ab.lp_bcrt.value)
                {
                    ab.lp_bcrt.value = bcrt_floor;
                }
                ab.prefix_verified =
                    !full_res.prefix_unverified && !full_res.unverified_cycle && !full_res.budget_exceeded;
                ab.prefix_status = classify_prefix_status(full_res);
                if (!scg_lp_used)
                {
                    apply_lp_wcrt_fields(tm, full_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                         upper_bound_complete);
                    if (multi_job_overlap && !infinite_proven && !tm.non_completion_certified)
                    {
                        upper_bound_complete = false;
                        tm.wcrt_exact = false;
                        tm.has_completed_wcrt_ub = false;
                        if (tm.wcrt_evidence == "exact_lp" || tm.wcrt_evidence == "exact_dbm" ||
                            tm.wcrt_evidence == "exact_observation" || tm.wcrt_evidence == "bounded_interval")
                        {
                            tm.wcrt_evidence = "undecided";
                            tm.undecided_reason = "multi_job_overlap";
                        }
                    }
                    tm.window_states = full_res.window_states;
                    tm.window_edges = full_res.window_edges;
                    tm.prefix_verified = ab.prefix_verified;
                    tm.prefix_status = ab.prefix_status;
                    tm.bcrt = ab.lp_bcrt;
                    bcrt_lb_complete = full_min.reachable && full_min.has_upper_bound && !full_min.budget_exceeded;
                    bcrt_verified = tm.has_max_response_jitter && !multi_job_overlap && full_min.reachable &&
                                    full_min.has_upper_bound && full_min.has_verified_lb && !full_min.prefix_unverified;
                    verified_bcrt_ub = bcrt_verified ? full_min.verified_lb : 0;
                    populate_decomposition(full_res);
                }
            }

            if (!tm.bcrt.infinite && bcrt_floor > tm.bcrt.value)
            {
                tm.bcrt.value = bcrt_floor;
            }
            if (bcrt_verified && bcrt_floor > verified_bcrt_ub)
            {
                verified_bcrt_ub = bcrt_floor;
            }
            task_bcrt_lb_complete_[tm.name] = bcrt_lb_complete;
            task_bcrt_verified_[tm.name] = bcrt_verified;
            if (bcrt_verified)
            {
                task_verified_bcrt_ub_[tm.name] = verified_bcrt_ub;
            }
            tm.jitter.infinite = tm.wcrt.infinite || tm.bcrt.infinite;
            if (!tm.wcrt.infinite && !tm.bcrt.infinite)
            {
                tm.jitter.value = std::max<long long>(0, tm.wcrt.value - tm.bcrt.value);
            }
            if (tm.has_max_response_jitter)
            {
                if (infinite_proven || tm.non_completion_certified)
                {
                    tm.jitter_verdict = DeadlineVerdict::Misses;
                }
                else if (wcrt_lb_valid_ && bcrt_verified && !tm.wcrt_lb.infinite &&
                         std::max<long long>(0, tm.wcrt_lb.value - verified_bcrt_ub) > tm.max_response_jitter)
                {
                    tm.jitter_verdict = DeadlineVerdict::Misses;
                }
                else if (graph_complete() && upper_bound_complete && bcrt_lb_complete && !tm.wcrt.infinite &&
                         !tm.bcrt.infinite &&
                         std::max<long long>(0, tm.wcrt.value - tm.bcrt.value) <= tm.max_response_jitter)
                {
                    tm.jitter_verdict = DeadlineVerdict::Meets;
                }
                else
                {
                    tm.jitter_verdict = DeadlineVerdict::Unknown;
                }
                tm.jitter_violated = (tm.jitter_verdict == DeadlineVerdict::Misses);
            }
            const DPResult preempt = run_dp(task, w_preempt, true, release_states);
            tm.max_preemptions = preempt.infinite ? -1 : static_cast<int>(preempt.value);

            if (tm.has_deadline)
            {
                tm.verdict = deadline_verdict_from_bounds(tm, graph_complete(), wcrt_lb_valid_, infinite_proven,
                                                          upper_bound_complete);
                tm.deadline_missed = tm.verdict == DeadlineVerdict::Misses;
                tm.slack.infinite = tm.wcrt.infinite;
                if (!tm.wcrt.infinite)
                {
                    tm.slack.value = static_cast<long long>(tm.deadline) - tm.wcrt.value;
                }
            }
        }
        else
        {
            task_bcrt_lb_complete_[tm.name] = false;
            task_bcrt_verified_[tm.name] = false;
        }

        report.tasks.push_back(std::move(tm));
    }
}

/// Computes end-to-end timing metrics and deadline verdicts for declared task chains
/// under `Precedence`, `DataAge`, and `ReactionTime` semantics, accounting for
/// stage overlap, FIFO channel queueing overlap, and register-commit overlap.
void MetricsAnalyzer::compute_chain_timing(MetricsReport &report)
{
    if (trace_ == nullptr || trace_->chains.empty())
    {
        return;
    }

    std::unordered_map<std::string, const TaskTopology *> topo_by_name;
    for (const TaskTopology &topo : tasks_)
    {
        topo_by_name.emplace(topo.name, &topo);
    }

    const bool has_zones = has_valid_zones();

    for (const lower::ChainTrace &chain : trace_->chains)
    {
        ChainMetrics cm;
        cm.id = chain.id;
        cm.tasks = chain.tasks;
        cm.semantics = chain.semantics;
        cm.deadline = chain.deadline;
        cm.has_deadline = chain.has_deadline;

        std::vector<const TaskTopology *> stage_tasks;
        stage_tasks.reserve(chain.tasks.size());
        bool valid = !chain.tasks.empty();
        for (const std::string &tname : chain.tasks)
        {
            const auto it = topo_by_name.find(tname);
            if (it == topo_by_name.end())
            {
                valid = false;
                break;
            }
            stage_tasks.push_back(it->second);
        }
        if (!valid)
        {
            report.chains.push_back(std::move(cm));
            continue;
        }

        const TaskTopology &first_task = *stage_tasks.front();
        const std::vector<std::size_t> release_states = collect_release_states(first_task);
        cm.observed = !release_states.empty();
        if (!cm.observed)
        {
            report.chains.push_back(std::move(cm));
            continue;
        }

        // Resolve optional delayed register-commit transitions and per-hop dataflow classification.
        const std::size_t k = stage_tasks.size();
        std::vector<std::optional<std::size_t>> commit_transitions(k > 0 ? k - 1 : 0, std::nullopt);
        std::vector<PlaceId> commit_tx_places(k > 0 ? k - 1 : 0, kInvalidPlace);
        std::vector<char> hop_is_dataflow(k > 0 ? k - 1 : 0, 1);
        if (chain.semantics == tdg::ChainSemantics::DataAge || chain.semantics == tdg::ChainSemantics::ReactionTime)
        {
            for (std::size_t s = 0; s + 1 < k; ++s)
            {
                bool found_register = false;
                for (const lower::DataEdgeTrace &de : trace_->data_edges)
                {
                    if (de.source == chain.tasks[s] && de.target == chain.tasks[s + 1])
                    {
                        found_register = true;
                        if (de.commit_transition.has_value())
                        {
                            commit_transitions[s] = de.commit_transition->index();
                        }
                        if (de.tx_place.is_valid())
                        {
                            commit_tx_places[s] = de.tx_place;
                        }
                        break;
                    }
                }
                if (found_register)
                {
                    hop_is_dataflow[s] = 1;
                    continue;
                }
                bool found_channel = false;
                for (const lower::ChannelTrace &ch : trace_->channels)
                {
                    if (ch.source == chain.tasks[s] && ch.target == chain.tasks[s + 1])
                    {
                        found_channel = true;
                        break;
                    }
                }
                if (found_channel)
                {
                    hop_is_dataflow[s] = 0;
                }
                else
                {
                    hop_is_dataflow[s] = stage_tasks[s + 1]->periodic_transition.has_value() ? 1 : 0;
                }
            }
        }
        bool first_strictly_periodic = false;
        if (first_task.periodic_transition.has_value())
        {
            const std::size_t pt = *first_task.periodic_transition;
            if (pt < net_.num_transitions() &&
                !is_inf(net_.transition(TransitionId{pt}).time_interval.effective_latest()))
            {
                first_strictly_periodic = true;
            }
        }
        const bool reaction_wait_next =
            chain.semantics == tdg::ChainSemantics::ReactionTime && first_strictly_periodic;

        // For ReactionTime with a strictly periodic first stage, include initial states where
        // T0 is not yet at entry (e.g. offset > period) so startup reaction time is captured.
        std::vector<std::size_t> max_starts = release_states;
        if (reaction_wait_next)
        {
            std::set<std::size_t> uniq(max_starts.begin(), max_starts.end());
            for (engine::SCVertex initial : initial_vertices_)
            {
                const std::size_t init_id = graph_.compact_vertex(initial).id;
                if (init_id < num_vertices_ && !task_at_entry(first_task, init_id) && uniq.insert(init_id).second)
                {
                    max_starts.push_back(init_id);
                }
            }
        }

        struct StageChannelRef
        {
            std::size_t next_stage = 0;
            std::optional<std::size_t> buffer_place;
            std::optional<std::size_t> tx_place;
            bool buffer_in_next_in_flight = false;
        };
        std::vector<StageChannelRef> stage_channels;
        for (std::size_t s = 0; s + 1 < k; ++s)
        {
            for (const lower::ChannelTrace &ch : trace_->channels)
            {
                if (ch.source != chain.tasks[s] || ch.target != chain.tasks[s + 1])
                {
                    continue;
                }
                if (!ch.buffer_place.is_valid() && !ch.tx_place.is_valid())
                {
                    continue;
                }
                StageChannelRef ref;
                ref.next_stage = s + 1;
                if (ch.buffer_place.is_valid())
                {
                    ref.buffer_place = ch.buffer_place.index();
                    const auto &next_if = stage_tasks[s + 1]->in_flight_places;
                    ref.buffer_in_next_in_flight =
                        std::find(next_if.begin(), next_if.end(), *ref.buffer_place) != next_if.end();
                }
                if (ch.tx_place.is_valid())
                {
                    ref.tx_place = ch.tx_place.index();
                }
                stage_channels.push_back(ref);
            }
        }

        bool chain_overlap = false;
        bool register_commit_overlap = false;
        for (std::size_t v = 0; v < num_vertices_ && (!chain_overlap || !register_commit_overlap); ++v)
        {
            const std::vector<int> &m = discrete_of_[v]->marking;
            if (!chain_overlap)
            {
                for (const TaskTopology *st : stage_tasks)
                {
                    if (count_task_in_flight(*st, v) > 1)
                    {
                        chain_overlap = true;
                        break;
                    }
                }
            }
            if (!chain_overlap && !stage_channels.empty())
            {
                for (const StageChannelRef &ch_ref : stage_channels)
                {
                    const int buf_tok =
                        (ch_ref.buffer_place.has_value() && *ch_ref.buffer_place < m.size()) ? m[*ch_ref.buffer_place]
                                                                                             : 0;
                    const int tx_tok =
                        (ch_ref.tx_place.has_value() && *ch_ref.tx_place < m.size()) ? m[*ch_ref.tx_place] : 0;
                    const int occ = buf_tok + tx_tok;
                    const int next_in_flight = count_task_in_flight(*stage_tasks[ch_ref.next_stage], v);
                    const int effective_extra = ch_ref.buffer_in_next_in_flight ? tx_tok : occ;
                    if (occ > 1 || (effective_extra >= 1 && next_in_flight >= 1))
                    {
                        chain_overlap = true;
                        break;
                    }
                }
            }
            if (!register_commit_overlap)
            {
                for (std::size_t s = 0; s + 1 < k; ++s)
                {
                    if (!commit_tx_places[s].is_valid() || commit_tx_places[s].index() >= m.size() ||
                        m[commit_tx_places[s].index()] <= 0)
                    {
                        continue;
                    }
                    for (const Edge &e : out_edges_[v])
                    {
                        if (edge_completes_task(*stage_tasks[s], v, e))
                        {
                            register_commit_overlap = true;
                            break;
                        }
                    }
                    if (register_commit_overlap)
                    {
                        break;
                    }
                }
            }
        }

        const bool use_lp = exact_wcrt_ && has_zones && wcrt_lb_valid_;

        auto run_chain_dp = [&](bool maximize, bool use_min_dwell) -> DPResult {
            const bool cause_effect = (chain.semantics == tdg::ChainSemantics::DataAge ||
                                       chain.semantics == tdg::ChainSemantics::ReactionTime);
            const bool prec_multi = !cause_effect && k >= 2;
            constexpr std::size_t kPhaseWait = 0;
            constexpr std::size_t kPhaseInFlight = 1;
            constexpr std::size_t kPhaseCommit = 2;
            constexpr std::size_t kPrecInFlight = 0;
            constexpr std::size_t kPrecWaitRelease = 1;
            const std::size_t phases = cause_effect ? 3 : (prec_multi ? 2 : 1);
            const std::size_t num_modes = k * phases;
            const std::size_t total_states = num_vertices_ * num_modes;
            const std::size_t start_mode =
                cause_effect ? ((maximize && reaction_wait_next) ? kPhaseWait : kPhaseInFlight) : kPrecInFlight;
            const std::vector<std::size_t> &dp_starts = (maximize && reaction_wait_next) ? max_starts : release_states;

            std::vector<char> active(total_states, 0);
            std::vector<std::vector<DpTransEdge>> adj(total_states);
            std::vector<std::vector<std::size_t>> rev_adj(total_states);
            std::vector<std::size_t> start_states;
            std::queue<std::size_t> q;
            for (const std::size_t s : dp_starts)
            {
                if (s < num_vertices_)
                {
                    const std::size_t st = s * num_modes + start_mode;
                    if (!active[st])
                    {
                        active[st] = 1;
                        start_states.push_back(st);
                        q.push(st);
                    }
                }
            }
            auto push_dp_edge = [&](std::size_t st, std::size_t target_v, int w, bool completes,
                                    std::size_t next_mode) {
                if (completes)
                {
                    adj[st].push_back(DpTransEdge{0, true, w});
                    return;
                }
                const std::size_t next_st = target_v * num_modes + next_mode;
                adj[st].push_back(DpTransEdge{next_st, false, w});
                rev_adj[next_st].push_back(st);
                if (!active[next_st])
                {
                    active[next_st] = 1;
                    q.push(next_st);
                }
            };
            while (!q.empty())
            {
                const std::size_t st = q.front();
                q.pop();
                const std::size_t v = st / num_modes;
                const std::size_t mode = st % num_modes;
                const std::size_t s = cause_effect ? (mode / 3) : (prec_multi ? (mode / 2) : mode);
                const std::size_t phase = cause_effect ? (mode % 3) : (prec_multi ? (mode % 2) : 0);
                for (const Edge &e : out_edges_[v])
                {
                    const int w = use_min_dwell ? e.dwell_min : e.dwell_max;
                    if (!cause_effect && !prec_multi)
                    {
                        if (edge_completes_task(*stage_tasks[0], v, e))
                        {
                            push_dp_edge(st, e.target, w, true, 0);
                        }
                        else if (task_pending(*stage_tasks[0], e.target))
                        {
                            push_dp_edge(st, e.target, w, false, 0);
                        }
                        continue;
                    }

                    if (prec_multi)
                    {
                        if (phase == kPrecInFlight)
                        {
                            if (edge_completes_task(*stage_tasks[s], v, e))
                            {
                                if (s + 1 == k)
                                {
                                    push_dp_edge(st, e.target, w, true, 0);
                                }
                                else if (edge_releases_task(*stage_tasks[s + 1], v, e))
                                {
                                    push_dp_edge(st, e.target, w, false, (s + 1) * 2 + kPrecInFlight);
                                }
                                else
                                {
                                    push_dp_edge(st, e.target, w, false, s * 2 + kPrecWaitRelease);
                                }
                            }
                            else if (task_pending(*stage_tasks[s], e.target))
                            {
                                push_dp_edge(st, e.target, w, false, s * 2 + kPrecInFlight);
                            }
                        }
                        else if (s + 1 < k)
                        {
                            if (edge_releases_task(*stage_tasks[s + 1], v, e))
                            {
                                push_dp_edge(st, e.target, w, false, (s + 1) * 2 + kPrecInFlight);
                            }
                            else
                            {
                                push_dp_edge(st, e.target, w, false, s * 2 + kPrecWaitRelease);
                            }
                        }
                        continue;
                    }

                    if (phase == kPhaseInFlight)
                    {
                        if (edge_completes_task(*stage_tasks[s], v, e))
                        {
                            if (s + 1 == k)
                            {
                                push_dp_edge(st, e.target, w, true, 0);
                            }
                            else if (s < commit_transitions.size() && commit_transitions[s].has_value())
                            {
                                push_dp_edge(st, e.target, w, false, s * 3 + kPhaseCommit);
                            }
                            else if (edge_releases_task(*stage_tasks[s + 1], v, e))
                            {
                                push_dp_edge(st, e.target, w, false, (s + 1) * 3 + kPhaseInFlight);
                            }
                            else if (chain.semantics == tdg::ChainSemantics::ReactionTime)
                            {
                                push_dp_edge(st, e.target, w, false, (s + 1) * 3 + kPhaseWait);
                            }
                            else
                            {
                                push_dp_edge(st, e.target, w, false, s * 3 + kPhaseWait);
                            }
                        }
                        else if (task_pending(*stage_tasks[s], e.target))
                        {
                            push_dp_edge(st, e.target, w, false, s * 3 + kPhaseInFlight);
                        }
                    }
                    else if (phase == kPhaseCommit)
                    {
                        const bool committed = s < commit_transitions.size() && commit_transitions[s].has_value() &&
                                               e.transition_id >= 0 &&
                                               static_cast<std::size_t>(e.transition_id) == *commit_transitions[s];
                        if (committed)
                        {
                            if (chain.semantics == tdg::ChainSemantics::ReactionTime)
                            {
                                push_dp_edge(st, e.target, w, false,
                                             edge_releases_task(*stage_tasks[s + 1], v, e)
                                                 ? ((s + 1) * 3 + kPhaseInFlight)
                                                 : ((s + 1) * 3 + kPhaseWait));
                            }
                            else
                            {
                                push_dp_edge(st, e.target, w, false, s * 3 + kPhaseWait);
                            }
                        }
                        else
                        {
                            push_dp_edge(st, e.target, w, false, s * 3 + kPhaseCommit);
                        }
                    }
                    else
                    {
                        if (chain.semantics == tdg::ChainSemantics::ReactionTime)
                        {
                            push_dp_edge(st, e.target, w, false,
                                         edge_releases_task(*stage_tasks[s], v, e) ? (s * 3 + kPhaseInFlight)
                                                                                   : (s * 3 + kPhaseWait));
                        }
                        else if (s + 1 < k)
                        {
                            const bool df_hop = (s >= hop_is_dataflow.size()) ? true : (hop_is_dataflow[s] != 0);
                            const bool reader_releases = edge_releases_task(*stage_tasks[s + 1], v, e);
                            if (!df_hop)
                            {
                                if (reader_releases)
                                {
                                    push_dp_edge(st, e.target, w, false, (s + 1) * 3 + kPhaseInFlight);
                                }
                                else
                                {
                                    push_dp_edge(st, e.target, w, false, s * 3 + kPhaseWait);
                                }
                            }
                            else
                            {
                                const bool has_commit =
                                    s < commit_transitions.size() && commit_transitions[s].has_value();
                                const bool overwritten =
                                    has_commit ? (e.transition_id >= 0 &&
                                                  static_cast<std::size_t>(e.transition_id) == *commit_transitions[s])
                                               : edge_completes_task(*stage_tasks[s], v, e);
                                if (reader_releases && !overwritten)
                                {
                                    push_dp_edge(st, e.target, w, false, (s + 1) * 3 + kPhaseInFlight);
                                    push_dp_edge(st, e.target, w, false, s * 3 + kPhaseWait);
                                }
                                else if (!overwritten)
                                {
                                    push_dp_edge(st, e.target, w, false, s * 3 + kPhaseWait);
                                }
                            }
                        }
                    }
                }
            }
            std::vector<char> ignore_wait_dead;
            if (chain.semantics == tdg::ChainSemantics::DataAge && maximize)
            {
                ignore_wait_dead.assign(total_states, 0);
                for (std::size_t st = 0; st < total_states; ++st)
                {
                    if (active[st] && ((st % num_modes) % 3) == kPhaseWait)
                    {
                        ignore_wait_dead[st] = 1;
                    }
                }
            }
            return solve_exact_window_dp(total_states, start_states, adj, rev_adj, active, maximize, ignore_wait_dead);
        };

        bool infinite_proven = false;
        bool upper_bound_complete = true;
        if (use_lp)
        {
            const auto lp_t0 = std::chrono::steady_clock::now();
            const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
            const auto w_dwell_max = [](std::size_t, const Edge &e) { return e.dwell_max; };
            const auto w_dwell_min = [](std::size_t, const Edge &e) { return e.dwell_min; };
            const WindowEvalResult max_res = evaluate_window_lp(
                stage_tasks, max_starts, unit_w, w_dwell_max, w_dwell_min, true, true, true, true,
                /*compute_branch_min=*/false, /*stop_at_lb=*/-1.0, /*active_time_cap=*/-1, chain.semantics,
                commit_transitions, reaction_wait_next, hop_is_dataflow);
            apply_lp_wcrt_fields(cm, max_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                 upper_bound_complete);

            const WindowEvalResult min_res = evaluate_window_lp(
                stage_tasks, release_states, unit_w, w_dwell_max, w_dwell_min, false, false, false, false,
                /*compute_branch_min=*/false, /*stop_at_lb=*/-1.0, /*active_time_cap=*/-1, chain.semantics,
                commit_transitions, /*start_wait_next_release=*/false, hop_is_dataflow);
            if (!min_res.reachable || !min_res.has_upper_bound)
            {
                cm.bcrt.infinite = true;
            }
            else
            {
                cm.bcrt.value = min_res.value;
            }
            report.path_lp_ms +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lp_t0).count();
        }
        else
        {
            const DPResult dp_max = run_chain_dp(true, false);
            const DPResult dp_lb = wcrt_lb_valid_ ? run_chain_dp(true, true) : DPResult{};
            const DPResult dp_min = run_chain_dp(false, true);
            cm.bcrt = dp_min.reachable ? to_time(dp_min) : TimeValue{0, true};
            infinite_proven = false;
            if (!dp_max.reachable)
            {
                cm.wcrt = TimeValue{0, true};
                cm.wcrt_lb = TimeValue{0, false};
                upper_bound_complete = false;
                cm.has_completed_wcrt_lb = false;
                cm.completed_wcrt_lb = TimeValue{0, false};
                cm.has_completed_wcrt_ub = false;
                cm.completed_wcrt_ub = TimeValue{0, true};
                cm.wcrt_interval_tight = false;
                cm.wcrt_exact = false;
                cm.wcrt_evidence = "undecided";
                cm.undecided_reason = "unreachable_completion";
            }
            else
            {
                // Raw DBM dwell_min paths are only concretely certified on non-stopwatch nets (t2 == 0).
                const bool dbm_lb_certified = wcrt_lb_valid_ && report.t2_transitions == 0 && dp_lb.reachable;
                cm.wcrt = to_time(dp_max);
                cm.wcrt_lb = dbm_lb_certified ? to_time(dp_lb) : TimeValue{0, false};
                upper_bound_complete = !cm.wcrt.infinite;
                cm.has_completed_wcrt_lb = dbm_lb_certified && !cm.wcrt_lb.infinite;
                cm.completed_wcrt_lb = cm.has_completed_wcrt_lb ? cm.wcrt_lb : TimeValue{0, false};
                cm.has_completed_wcrt_ub = !cm.wcrt.infinite;
                cm.completed_wcrt_ub = cm.wcrt;
                cm.wcrt_interval_tight =
                    dbm_lb_certified && !cm.wcrt.infinite && !cm.wcrt_lb.infinite && cm.wcrt.value == cm.wcrt_lb.value;
                cm.wcrt_exact = cm.wcrt_interval_tight && exact_ && graph_complete();
                cm.wcrt_evidence = cm.wcrt_exact ? "exact_dbm" : (cm.wcrt.infinite ? "undecided" : "bounded_interval");
                if (!cm.wcrt_exact)
                {
                    cm.undecided_reason = cm.wcrt.infinite
                                              ? "unverified_cycle"
                                              : (!graph_complete() ? "graph_truncated" : "dbm_overapproximation");
                }
            }
        }

        if ((chain_overlap || register_commit_overlap) && !infinite_proven && !cm.non_completion_certified)
        {
            upper_bound_complete = false;
            cm.wcrt_exact = false;
            cm.has_completed_wcrt_ub = false;
            if (cm.wcrt_evidence == "exact_lp" || cm.wcrt_evidence == "exact_dbm" ||
                cm.wcrt_evidence == "bounded_interval")
            {
                cm.wcrt_evidence = "undecided";
                cm.undecided_reason = chain_overlap ? "multi_job_overlap" : "register_commit_overlap";
            }
        }

        cm.jitter.infinite = cm.wcrt.infinite || cm.bcrt.infinite;
        if (!cm.wcrt.infinite && !cm.bcrt.infinite)
        {
            cm.jitter.value = std::max<long long>(0, cm.wcrt.value - cm.bcrt.value);
        }

        if (cm.has_deadline)
        {
            cm.verdict =
                compute_deadline_verdict(cm.has_deadline, cm.deadline, cm.wcrt, cm.wcrt_lb, cm.non_completion_certified,
                                         graph_complete(), wcrt_lb_valid_, infinite_proven, upper_bound_complete);
            cm.deadline_missed = cm.verdict == DeadlineVerdict::Misses;
            cm.slack.infinite = cm.wcrt.infinite;
            if (!cm.wcrt.infinite)
            {
                cm.slack.value = static_cast<long long>(cm.deadline) - cm.wcrt.value;
            }
        }

        report.chains.push_back(std::move(cm));
    }
}

} // namespace ptpn::verify
