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

DPResult combine_min(const DPResult &a, const DPResult &b)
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
    if (a.infinite && b.infinite)
    {
        r.infinite = true;
    }
    else if (a.infinite)
    {
        r = b;
    }
    else if (b.infinite)
    {
        r = a;
    }
    else
    {
        r.value = std::min(a.value, b.value);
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

struct PrefixCandidate
{
    std::size_t initial_id = 0;
    std::vector<ScgPathStep> steps;
};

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
            m.completing_branch_max = TimeValue{std::max<long long>(m.completing_branch_min.value, res.completing_branch_max), false};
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
    std::vector<std::string> path;
    if (target_vertex >= num_vertices_)
    {
        return path;
    }
    constexpr std::size_t kNoParent = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> parent(num_vertices_, kNoParent);
    std::vector<std::size_t> parent_transition(num_vertices_, 0);
    std::vector<std::size_t> queue;
    queue.reserve(num_vertices_);
    for (std::size_t start : release_states)
    {
        if (start < num_vertices_ && parent[start] == kNoParent)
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
        for (const Edge &e : out_edges_[v])
        {
            if (parent[e.target] != kNoParent)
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
        return path;
    }
    std::vector<std::string> reversed;
    for (std::size_t v = target_vertex; parent[v] != v; v = parent[v])
    {
        reversed.push_back(transition_name_or_id(net_, parent_transition[v]));
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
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

MetricsAnalyzer::WindowEvalResult MetricsAnalyzer::evaluate_window_lp(
    const std::vector<const TaskTopology *> &stage_tasks, const std::vector<std::size_t> &starts,
    const std::function<double(std::size_t, const Edge &)> &weight_fn,
    const std::function<int(std::size_t, const Edge &)> &ub_fn,
    const std::function<int(std::size_t, const Edge &)> &lb_fn, bool maximize, bool track_witness, bool verify_prefixes,
    bool certify_cycles) const
{
    WindowEvalResult res;
    if (starts.empty() || stage_tasks.empty() || num_vertices_ == 0)
    {
        return res;
    }

    const std::size_t k = stage_tasks.size();
    const std::size_t total_states = num_vertices_ * k;
    auto enc = [&](std::size_t v, std::size_t stage) { return v * k + stage; };

    struct TransEdge
    {
        std::size_t next_state = 0;
        bool completes = false;
        Edge edge;
        int ub = 0;
        int lb = 0;
        double weight = 0.0;
    };

    // Forward BFS over active states (v, stage) from (start, 0).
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
            const std::size_t st = enc(s, 0);
            if (!active[st])
            {
                active[st] = 1;
                bfs.push(st);
            }
        }
    }
    while (!bfs.empty())
    {
        const std::size_t st = bfs.front();
        bfs.pop();
        order.push_back(st);
        const std::size_t v = st / k;
        const std::size_t s = st % k;
        for (const Edge &e : out_edges_[v])
        {
            const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
            if (s + 1 == k && completes_stage)
            {
                TransEdge te;
                te.completes = true;
                te.edge = e;
                te.ub = ub_fn(v, e);
                te.lb = lb_fn(v, e);
                te.weight = weight_fn(v, e);
                adj[st].push_back(te);
                has_direct_comp[st] = 1;
                continue;
            }
            const std::size_t next_s = (completes_stage && s + 1 < k) ? (s + 1) : s;
            if (next_s == 0 && !task_pending(*stage_tasks[0], e.target))
            {
                continue;
            }
            const std::size_t next_st = enc(e.target, next_s);
            TransEdge te;
            te.next_state = next_st;
            te.completes = false;
            te.edge = e;
            te.ub = ub_fn(v, e);
            te.lb = lb_fn(v, e);
            te.weight = weight_fn(v, e);
            adj[st].push_back(te);
            rev_adj[next_st].push_back(st);
            if (!active[next_st])
            {
                active[next_st] = 1;
                bfs.push(next_st);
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

    // Compute remaining bounds rem_ub (for max) and rem_lb (for min).
    std::vector<int> color(total_states, 0);
    std::vector<long long> rem_ub(total_states, -1);
    constexpr long long kInfBound = std::numeric_limits<long long>::max() / 4;
    std::function<long long(std::size_t)> calc_ub = [&](std::size_t st) -> long long {
        if (!can_reach_comp[st])
        {
            return -1;
        }
        if (color[st] == 2)
        {
            return rem_ub[st];
        }
        if (color[st] == 1)
        {
            return kInfBound;
        }
        color[st] = 1;
        long long best = -1;
        for (const TransEdge &te : adj[st])
        {
            if (te.completes)
            {
                const long long cand = is_inf(te.ub) ? kInfBound : static_cast<long long>(te.ub);
                best = std::max(best, cand);
            }
            else if (can_reach_comp[te.next_state])
            {
                const long long sub = calc_ub(te.next_state);
                if (sub >= 0)
                {
                    if (is_inf(te.ub) || sub >= kInfBound)
                    {
                        best = kInfBound;
                    }
                    else
                    {
                        best = std::max(best, static_cast<long long>(te.ub) + sub);
                    }
                }
            }
        }
        color[st] = 2;
        rem_ub[st] = best;
        return best;
    };
    if (maximize)
    {
        for (std::size_t st : order)
        {
            if (can_reach_comp[st] && color[st] == 0)
            {
                calc_ub(st);
            }
        }
    }

    std::vector<long long> rem_lb(total_states, kInfBound);
    if (!maximize)
    {
        using P = std::pair<long long, std::size_t>;
        std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
        for (std::size_t st : order)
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
            for (std::size_t prev : rev_adj[st])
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

    // Initial compact vertices & lazy reverse graph for simple-prefix lookup.
    std::vector<std::size_t> initial_compact_ids;
    std::unordered_set<std::size_t> initial_compact_set;
    for (engine::SCVertex iv : initial_vertices_)
    {
        const std::size_t cid = graph_.compact_vertex(iv).id;
        if (cid < num_vertices_ && initial_compact_set.insert(cid).second)
        {
            initial_compact_ids.push_back(cid);
        }
    }
    std::vector<std::vector<std::size_t>> graph_rev_adj;
    bool graph_rev_built = false;
    std::unordered_map<std::size_t, std::vector<PrefixCandidate>> prefix_cache;

    auto get_prefixes = [&](std::size_t target_v) -> const std::vector<PrefixCandidate> & {
        const auto it = prefix_cache.find(target_v);
        if (it != prefix_cache.end())
        {
            return it->second;
        }
        std::vector<PrefixCandidate> found;
        if (initial_compact_set.contains(target_v))
        {
            found.push_back({target_v, {}});
            return prefix_cache.emplace(target_v, std::move(found)).first->second;
        }
        if (initial_compact_ids.empty())
        {
            return prefix_cache.emplace(target_v, std::move(found)).first->second;
        }
        if (!graph_rev_built)
        {
            graph_rev_adj.assign(num_vertices_, {});
            for (std::size_t u = 0; u < num_vertices_; ++u)
            {
                for (const Edge &e : out_edges_[u])
                {
                    if (e.target < num_vertices_)
                    {
                        graph_rev_adj[e.target].push_back(u);
                    }
                }
            }
            graph_rev_built = true;
        }

        std::vector<char> can_reach_target(num_vertices_, 0);
        std::vector<std::size_t> dist_to_target(num_vertices_, std::numeric_limits<std::size_t>::max());
        std::queue<std::size_t> rb;
        can_reach_target[target_v] = 1;
        dist_to_target[target_v] = 0;
        rb.push(target_v);
        while (!rb.empty())
        {
            const std::size_t cur = rb.front();
            rb.pop();
            for (std::size_t prev : graph_rev_adj[cur])
            {
                if (!can_reach_target[prev])
                {
                    can_reach_target[prev] = 1;
                    dist_to_target[prev] = dist_to_target[cur] + 1;
                    rb.push(prev);
                }
            }
        }

        struct PrefixSearchState
        {
            std::size_t f_score = 0;
            std::size_t dist_rem = 0;
            std::size_t initial_id = 0;
            std::size_t current_v = 0;
            std::vector<ScgPathStep> steps;

            bool operator>(const PrefixSearchState &other) const noexcept
            {
                if (f_score != other.f_score)
                {
                    return f_score > other.f_score;
                }
                if (dist_rem != other.dist_rem)
                {
                    return dist_rem > other.dist_rem;
                }
                return steps.size() > other.steps.size();
            }
        };
        std::priority_queue<PrefixSearchState, std::vector<PrefixSearchState>, std::greater<PrefixSearchState>> q;
        for (std::size_t init_id : initial_compact_ids)
        {
            if (init_id < num_vertices_ && can_reach_target[init_id])
            {
                const std::size_t d = dist_to_target[init_id];
                q.push({d, d, init_id, init_id, {}});
            }
        }
        constexpr std::size_t kMaxPrefixes = 16;
        constexpr std::size_t kMaxPrefixDepth = 1024;
        constexpr std::size_t kMaxExpansions = 65536;
        std::size_t expansions = 0;
        while (!q.empty() && found.size() < kMaxPrefixes && expansions < kMaxExpansions)
        {
            PrefixSearchState cur = q.top();
            q.pop();
            ++expansions;
            for (const Edge &e : out_edges_[cur.current_v])
            {
                if (e.target >= num_vertices_ || !can_reach_target[e.target])
                {
                    continue;
                }
                const ScgPathStep step{cur.current_v, e.target, static_cast<std::size_t>(e.transition_id)};
                if (e.target == target_v)
                {
                    PrefixCandidate cand;
                    cand.initial_id = cur.initial_id;
                    cand.steps = cur.steps;
                    cand.steps.push_back(step);
                    found.push_back(std::move(cand));
                    if (found.size() >= kMaxPrefixes)
                    {
                        break;
                    }
                    continue;
                }
                if (cur.steps.size() + 1 >= kMaxPrefixDepth)
                {
                    continue;
                }
                bool visited = (e.target == cur.initial_id);
                for (const ScgPathStep &prev_step : cur.steps)
                {
                    if (prev_step.target_compact_id == e.target)
                    {
                        visited = true;
                        break;
                    }
                }
                if (visited)
                {
                    continue;
                }
                PrefixSearchState nxt;
                nxt.initial_id = cur.initial_id;
                nxt.current_v = e.target;
                nxt.steps = cur.steps;
                nxt.steps.push_back(step);
                const std::size_t d_rem = dist_to_target[e.target];
                nxt.dist_rem = d_rem;
                nxt.f_score = nxt.steps.size() + d_rem;
                q.push(std::move(nxt));
            }
        }
        return prefix_cache.emplace(target_v, std::move(found)).first->second;
    };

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
    std::unordered_map<std::size_t, std::size_t> stack_pos;
    std::size_t current_start_vertex = 0;

    auto should_stop = [&]() {
        return budget_exceeded ||
               (maximize && (res.unbounded_completing || (res.non_completion_certified && num_vertices_ > 200)));
    };

    std::function<void(std::size_t, long long, long long)> dfs = [&](std::size_t st, long long prefix_ub,
                                                                     long long prefix_lb) {
        if (should_stop())
        {
            return;
        }
        if (++dfs_steps > max_dfs_steps)
        {
            budget_exceeded = true;
            return;
        }
        if (maximize)
        {
            const bool can_prune = verify_prefixes ? (has_verified_lb && !window_ub_unbounded &&
                                                      (!has_window_ub || best_window_ub <= best_verified_lb + 1e-6))
                                                   : has_window_ub;
            const double bound_ref = verify_prefixes ? best_verified_lb : best_window_ub;
            if (can_prune && can_reach_comp[st] && rem_ub[st] >= 0 && rem_ub[st] < kInfBound && prefix_ub < kInfBound &&
                static_cast<double>(prefix_ub + rem_ub[st]) <= bound_ref + 1e-6)
            {
                return;
            }
            if (has_verified_lb && can_reach_comp[st] && rem_ub[st] >= 0 && rem_ub[st] < kInfBound &&
                prefix_ub < kInfBound && !window_ub_unbounded &&
                (!has_window_ub || static_cast<double>(prefix_ub + rem_ub[st]) <= best_window_ub + 1e-6) &&
                static_cast<double>(prefix_ub + rem_ub[st]) <= best_verified_lb + 1e-6)
            {
                return;
            }
        }
        else if (has_best_min)
        {
            if (can_reach_comp[st] && rem_lb[st] < kInfBound &&
                static_cast<double>(prefix_lb + rem_lb[st]) >= best_min - 1e-6)
            {
                return;
            }
        }

        std::vector<const TransEdge *> branches;
        branches.reserve(adj[st].size());
        for (const TransEdge &te : adj[st])
        {
            branches.push_back(&te);
        }
        if (maximize)
        {
            std::stable_sort(branches.begin(), branches.end(), [&](const TransEdge *a, const TransEdge *b) {
                auto score = [&](const TransEdge *te) -> long long {
                    if (te->completes)
                    {
                        return is_inf(te->ub) ? kInfBound : te->ub;
                    }
                    if (!can_reach_comp[te->next_state])
                    {
                        return -1;
                    }
                    const long long rem = rem_ub[te->next_state];
                    if (is_inf(te->ub) || rem >= kInfBound)
                    {
                        return kInfBound;
                    }
                    return rem < 0 ? -1 : static_cast<long long>(te->ub) + rem;
                };
                if (a->completes != b->completes && (score(a) == score(b)))
                {
                    return a->completes;
                }
                return score(a) > score(b);
            });
        }
        else
        {
            std::stable_sort(branches.begin(), branches.end(), [&](const TransEdge *a, const TransEdge *b) {
                auto score = [&](const TransEdge *te) -> long long {
                    if (te->completes)
                    {
                        return is_inf(te->lb) ? kInfBound : te->lb;
                    }
                    if (!can_reach_comp[te->next_state])
                    {
                        return kInfBound;
                    }
                    const long long rem = rem_lb[te->next_state];
                    if (is_inf(te->lb) || rem >= kInfBound)
                    {
                        return kInfBound;
                    }
                    return static_cast<long long>(te->lb) + rem;
                };
                return score(a) < score(b);
            });
        }

        for (const TransEdge *te : branches)
        {
            if (should_stop())
            {
                return;
            }
            const ScgPathStep step{st / k, te->edge.target, static_cast<std::size_t>(te->edge.transition_id)};

            if (te->completes)
            {
                const long long leaf_ub =
                    (is_inf(te->ub) || prefix_ub >= kInfBound) ? kInfBound : prefix_ub + static_cast<long long>(te->ub);
                const long long leaf_lb =
                    (is_inf(te->lb) || prefix_lb >= kInfBound) ? kInfBound : prefix_lb + static_cast<long long>(te->lb);
                if (maximize)
                {
                    if (has_verified_lb && !window_ub_unbounded && leaf_ub < kInfBound &&
                        static_cast<double>(leaf_ub) <= best_verified_lb + 1e-6 &&
                        (!has_window_ub || static_cast<double>(leaf_ub) <= best_window_ub + 1e-6))
                    {
                        continue;
                    }
                    if (!verify_prefixes && has_window_ub && leaf_ub < kInfBound &&
                        static_cast<double>(leaf_ub) <= best_window_ub + 1e-6)
                    {
                        continue;
                    }
                }
                else if (has_best_min && leaf_lb < kInfBound && static_cast<double>(leaf_lb) >= best_min - 1e-6)
                {
                    continue;
                }

                if (lp_queries >= lp_query_budget_)
                {
                    budget_exceeded = true;
                    return;
                }
                path_steps.push_back(step);
                path_weights.push_back(te->weight);
                ++lp_queries;
                const PathTimingResult window_lp = solve_scg_window_lp(
                    net_, graph_, trace_, current_start_vertex, path_steps, 0, path_weights, !maximize, maximize);
                if (window_lp.feasible)
                {
                    res.reachable = true;
                    if (maximize)
                    {
                        if (window_lp.unbounded)
                        {
                            if (!verify_prefixes || initial_compact_set.contains(current_start_vertex))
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
                            for (const PrefixCandidate &p0 : get_prefixes(current_start_vertex))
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
                                const PathTimingResult full_lp =
                                    solve_scg_window_lp(net_, graph_, trace_, p0.initial_id, full_steps,
                                                        p0.steps.size(), full_weights, false, true);
                                if (full_lp.feasible)
                                {
                                    if (full_lp.unbounded)
                                    {
                                        concrete_unbounded = true;
                                        break;
                                    }
                                    if (!res.non_completion_certified && (!has_verified_lb || full_lp.max_response > best_verified_lb))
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

                        if (!res.non_completion_certified && (!has_window_ub || window_lp.max_response > best_window_ub))
                        {
                            has_window_ub = true;
                            best_window_ub = window_lp.max_response;
                            if (track_witness)
                            {
                                best_ub_steps = path_steps;
                                best_ub_trace = build_witness_trace_steps(net_, path_steps, window_lp.step_durations);
                                best_ub_records = build_step_records(path_steps, window_lp.step_durations);
                            }
                        }

                        if (!verify_prefixes || initial_compact_set.contains(current_start_vertex))
                        {
                            if (!res.non_completion_certified && (!has_verified_lb || window_lp.max_response > best_verified_lb))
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
                            if (verify_prefixes)
                            {
                                const PathTimingResult win_min_lp = solve_scg_window_lp(
                                    net_, graph_, trace_, current_start_vertex, path_steps, 0, path_weights, true, false);
                                if (win_min_lp.feasible)
                                {
                                    const long long br_max = std::max<long long>(
                                        0, static_cast<long long>(std::ceil(window_lp.max_response - 1e-6)));
                                    const long long br_min = std::max<long long>(
                                        0, static_cast<long long>(std::floor(win_min_lp.min_response + 1e-6)));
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
                        }
                        else if (!has_verified_lb || window_lp.max_response > best_verified_lb + 1e-6)
                        {
                            const auto &prefixes = get_prefixes(current_start_vertex);
                            for (const PrefixCandidate &p0 : prefixes)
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
                                const PathTimingResult full_lp =
                                    solve_scg_window_lp(net_, graph_, trace_, p0.initial_id, full_steps,
                                                        p0.steps.size(), full_weights, false, true);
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
                                            res.witness_step_records =
                                                build_step_records(path_steps, full_lp.step_durations, p0.steps.size());
                                        }
                                        path_steps.pop_back();
                                        path_weights.pop_back();
                                        return;
                                    }
                                    const PathTimingResult full_min_lp =
                                        solve_scg_window_lp(net_, graph_, trace_, p0.initial_id, full_steps,
                                                            p0.steps.size(), full_weights, true, false);
                                    const long long br_max = std::max<long long>(
                                        0, static_cast<long long>(std::ceil(full_lp.max_response - 1e-6)));
                                    const long long br_min = full_min_lp.feasible
                                                                 ? std::max<long long>(0, static_cast<long long>(
                                                                                              std::floor(full_min_lp.min_response + 1e-6)))
                                                                 : br_max;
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
                                    if (!res.non_completion_certified && (!has_verified_lb || full_lp.max_response > best_verified_lb))
                                    {
                                        has_verified_lb = true;
                                        best_verified_lb = full_lp.max_response;
                                        if (track_witness)
                                        {
                                            best_lb_steps = path_steps;
                                            best_lb_trace = build_witness_trace_steps(
                                                net_, path_steps, full_lp.step_durations, p0.steps.size());
                                            best_lb_records =
                                                build_step_records(path_steps, full_lp.step_durations, p0.steps.size());
                                        }
                                    }
                                    if (best_verified_lb >= window_lp.max_response - 1e-6)
                                    {
                                        break;
                                    }
                                }
                            }
                            if (!budget_exceeded &&
                                (!has_verified_lb || best_verified_lb < window_lp.max_response - 1e-6))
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
                    }
                }
                path_steps.pop_back();
                path_weights.pop_back();
                continue;
            }

            // Internal edge to te->next_state.
            const auto sit = stack_pos.find(te->next_state);
            if (sit != stack_pos.end())
            {
                if (!maximize || res.non_completion_certified)
                {
                    continue;
                }
                const std::size_t cyc_start = sit->second;
                bool has_pos_ub = !is_inf(te->ub) ? (te->ub > 0) : (te->weight > 0.0);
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
                cyc_weights.back() = te->weight;

                ++lp_queries;
                const PathTimingResult lp1 = solve_scg_window_lp(net_, graph_, trace_, current_start_vertex, cyc_test,
                                                                 0, cyc_weights, false, true);
                if (!lp1.feasible || (!lp1.unbounded && lp1.max_response <= 1e-6))
                {
                    continue;
                }

                if (!certify_cycles)
                {
                    res.unverified_cycle = true;
                    continue;
                }

                std::vector<ScgPathStep> in_flight_prefix(cyc_test.begin(),
                                                          cyc_test.begin() + static_cast<std::ptrdiff_t>(cyc_start));
                std::vector<ScgPathStep> cycle_steps(cyc_test.begin() + static_cast<std::ptrdiff_t>(cyc_start),
                                                     cyc_test.end());
                std::vector<double> cycle_only_weights(cyc_weights.begin() + static_cast<std::ptrdiff_t>(cyc_start),
                                                       cyc_weights.end());

                const auto &prefixes = get_prefixes(current_start_vertex);
                for (const PrefixCandidate &p0 : prefixes)
                {
                    if (lp_queries >= lp_query_budget_)
                    {
                        budget_exceeded = true;
                        break;
                    }
                    std::vector<ScgPathStep> full_prefix = p0.steps;
                    full_prefix.insert(full_prefix.end(), in_flight_prefix.begin(), in_flight_prefix.end());
                    ++lp_queries;
                    const PeriodicCycleLpResult cert = solve_scg_periodic_cycle_lp(
                        net_, graph_, trace_, p0.initial_id, full_prefix, cycle_steps, cycle_only_weights);
                    if (cert.certified)
                    {
                        res.reachable = true;
                        res.infinite = true;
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
                if (res.non_completion_certified)
                {
                    continue;
                }
                if (budget_exceeded)
                {
                    return;
                }
                // Do not mark infinite from an uncertified symbolic cycle; keep exploring
                // remaining paths so any concrete finite completion LB is still recorded.
                res.unverified_cycle = true;
                continue;
            }

            if (!can_reach_comp[te->next_state] && (!maximize || (!certify_cycles && res.unverified_cycle)))
            {
                continue;
            }
            const long long next_ub =
                (is_inf(te->ub) || prefix_ub >= kInfBound) ? kInfBound : prefix_ub + static_cast<long long>(te->ub);
            const long long next_lb =
                (is_inf(te->lb) || prefix_lb >= kInfBound) ? kInfBound : prefix_lb + static_cast<long long>(te->lb);

            const std::size_t pos = path_steps.size();
            path_steps.push_back(step);
            path_weights.push_back(te->weight);
            stack_pos[te->next_state] = pos + 1;
            dfs(te->next_state, next_ub, next_lb);
            stack_pos.erase(te->next_state);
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
        const std::size_t start_st = enc(s, 0);
        stack_pos.clear();
        path_steps.clear();
        path_weights.clear();
        stack_pos[start_st] = 0;
        dfs(start_st, 0, 0);
        stack_pos.erase(start_st);
    }

    res.budget_exceeded = budget_exceeded;
    res.exact = !budget_exceeded && !res.unverified_cycle && !res.prefix_unverified;
    if (maximize)
    {
        res.has_verified_lb = has_verified_lb;
        if (has_verified_lb)
        {
            res.verified_lb = std::max<long long>(0, static_cast<long long>(std::ceil(best_verified_lb - 1e-6)));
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
        if (track_witness)
        {
            res.witness_path = name_scg_steps(net_, !best_ub_steps.empty() ? best_ub_steps : best_lb_steps);
            res.witness_trace = !best_ub_steps.empty() ? best_ub_trace : best_lb_trace;
            res.witness_step_records = !best_ub_steps.empty() ? best_ub_records : best_lb_records;
        }
        return res;
    }

    if (has_best_min)
    {
        res.has_upper_bound = true;
        res.value = std::max<long long>(0, static_cast<long long>(std::floor(best_min + 1e-6)));
        res.upper_bound = res.value;
        res.verified_lb = res.value;
        res.has_verified_lb = true;
    }
    return res;
}

void MetricsAnalyzer::compute_task_timing(MetricsReport &report)
{
    auto run_dp = [&](const TaskTopology &task, const std::function<int(std::size_t, const Edge &)> &weight,
                      bool maximize, const std::vector<std::size_t> &starts) {
        std::vector<DPResult> memo(num_vertices_);
        std::vector<char> color(num_vertices_, 0);

        std::function<DPResult(std::size_t)> dfs = [&](std::size_t v) -> DPResult {
            if (color[v] == 2)
            {
                return memo[v];
            }
            if (color[v] == 1)
            {
                DPResult r;
                if (maximize)
                {
                    r.reachable = true;
                    r.infinite = true;
                }
                return r;
            }
            color[v] = 1;
            DPResult best;
            for (const Edge &e : out_edges_[v])
            {
                const int w = weight(v, e);
                if (edge_completes_task(task, v, e))
                {
                    DPResult cand;
                    cand.reachable = true;
                    if (is_inf(w))
                    {
                        cand.infinite = true;
                    }
                    else
                    {
                        cand.value = w;
                    }
                    best = maximize ? combine_max(best, cand) : combine_min(best, cand);
                }
                else if (task_pending(task, e.target))
                {
                    const DPResult sub = dfs(e.target);
                    if (!sub.reachable)
                    {
                        continue;
                    }
                    DPResult cand;
                    cand.reachable = true;
                    if (is_inf(w) || sub.infinite)
                    {
                        cand.infinite = true;
                    }
                    else
                    {
                        cand.value = static_cast<long long>(w) + sub.value;
                    }
                    best = maximize ? combine_max(best, cand) : combine_min(best, cand);
                }
            }
            color[v] = 2;
            memo[v] = best;
            return best;
        };

        DPResult overall;
        for (std::size_t s : starts)
        {
            const DPResult r = dfs(s);
            if (!r.reachable)
            {
                continue;
            }
            overall = maximize ? combine_max(overall, r) : combine_min(overall, r);
        }
        return overall;
    };

    bool has_zones = num_vertices_ > 0;
    for (std::size_t sid = 0; sid < num_vertices_ && has_zones; ++sid)
    {
        if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0)
        {
            has_zones = false;
        }
    }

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
        tm.has_deadline = task.deadline > 0;

        bool observation_usable = observation_;
        if (observation_usable)
        {
            for (std::size_t v = 0; v < num_vertices_ && observation_usable; ++v)
            {
                int in_flight = 0;
                for (std::size_t p : task.in_flight_places)
                {
                    if (p < discrete_of_[v]->marking.size())
                    {
                        in_flight += discrete_of_[v]->marking[p];
                    }
                }
                observation_usable = in_flight <= 1;
            }
        }

        const std::vector<std::size_t> release_states = collect_release_states(task, &tm.activations);
        tm.observed = !release_states.empty();

        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            int sum = 0;
            for (std::size_t p : task.all_places)
            {
                if (p < discrete_of_[v]->marking.size())
                {
                    sum += discrete_of_[v]->marking[p];
                }
            }
            tm.max_in_flight = std::max(tm.max_in_flight, sum);
        }

        if (tm.observed)
        {
            const auto w_dwell_max = [&](std::size_t, const Edge &e) { return e.dwell_max; };
            const auto w_dwell_min = [&](std::size_t, const Edge &e) { return e.dwell_min; };
            const auto w_interf = [&](std::size_t v, const Edge &e) {
                return task_suspended(task, v) ? e.dwell_max : 0;
            };
            const auto w_block = [&](std::size_t v, const Edge &e) {
                return task_blocked_by_lower(task, v) ? e.dwell_max : 0;
            };
            const auto w_init_wait = [&](std::size_t v, const Edge &e) {
                return task_waiting_initial(task, v) ? e.dwell_max : 0;
            };
            const auto w_spin = [&](std::size_t v, const Edge &e) { return task_spinning(task, v) ? e.dwell_max : 0; };
            const auto w_preempt = [&](std::size_t v, const Edge &e) {
                return (task_active(task, v) && task_suspended(task, e.target)) ? 1 : 0;
            };

            bool observation_used = false;
            bool scg_lp_used = false;
            bool capped = false;
            bool infinite_proven = false;
            bool upper_bound_complete = true;
            std::optional<std::chrono::steady_clock::time_point> lp_t0;

            {
                const auto dbm_t0 = std::chrono::steady_clock::now();
                const DPResult dp_max = run_dp(task, w_dwell_max, true, release_states);
                const DPResult dp_lb = wcrt_lb_valid_ ? run_dp(task, w_dwell_min, true, release_states) : DPResult{};
                const DPResult dp_min = run_dp(task, w_dwell_min, false, release_states);
                const auto dbm_t1 = std::chrono::steady_clock::now();
                report.dbm_query_ms += std::chrono::duration<double, std::milli>(dbm_t1 - dbm_t0).count();

                tm.raw_dbm_wcrt = to_time(dp_max);
                tm.raw_dbm_wcrt_lb = wcrt_lb_valid_ ? to_time(dp_lb) : TimeValue{0, false};
                tm.raw_dbm_bcrt = to_time(dp_min);
                if (!tm.raw_dbm_bcrt.infinite && tm.bcet > tm.raw_dbm_bcrt.value)
                {
                    tm.raw_dbm_bcrt.value = tm.bcet;
                }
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
                            else if (active_spin || task_spinning(task, v))
                            {
                                category = "spin_wait";
                                decomp.spin_wait += d;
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
                            k_idx, transition_name_or_id(net_, rec.transition_id), std::move(category), t_start, t_end, d});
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
                observation_used = true;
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
                    infinite_proven = true;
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
                        tm.worst_case_path = build_witness_path(release_states, obs.witness_target);
                        if (!exact_ && !tm.worst_case_path.empty() && trace_ != nullptr &&
                            (trace_->policy == tdg::SchedulePolicy::Fixed ||
                             trace_->policy == tdg::SchedulePolicy::FixedResume))
                        {
                            std::vector<std::size_t> seq;
                            seq.reserve(tm.worst_case_path.size());
                            for (const std::string &tname : tm.worst_case_path)
                            {
                                for (std::size_t tid = 0; tid < net_.num_transitions(); ++tid)
                                {
                                    if (net_.transition(TransitionId{tid}).name == tname)
                                    {
                                        seq.push_back(tid);
                                        break;
                                    }
                                }
                            }
                            if (seq.size() == tm.worst_case_path.size())
                            {
                                const auto lp_res = verify_path_timing_lp(net_, seq);
                                if (!lp_res.feasible)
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
                const WindowEvalResult wcrt_res = evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max,
                                                                     w_dwell_min, true, true, true, true);
                apply_lp_wcrt_fields(tm, wcrt_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                     upper_bound_complete);
                tm.window_states = wcrt_res.window_states;
                tm.window_edges = wcrt_res.window_edges;
                tm.prefix_verified = !wcrt_res.prefix_unverified && !wcrt_res.unverified_cycle && !wcrt_res.budget_exceeded;
                tm.prefix_status = classify_prefix_status(wcrt_res);
                populate_decomposition(wcrt_res);
            }
            else
            {
                tm.wcrt = tm.raw_dbm_wcrt;
                tm.wcrt_lb = tm.raw_dbm_wcrt_lb;
                tm.prefix_verified = false;
                tm.prefix_status = "raw_dbm_only";
                // Uncertified symbolic cycles in pure DBM DP must not claim proven infinity.
                infinite_proven = false;
                upper_bound_complete = !tm.wcrt.infinite;
                tm.has_completed_wcrt_lb = wcrt_lb_valid_ && !tm.wcrt_lb.infinite;
                tm.completed_wcrt_lb = tm.wcrt_lb;
                tm.has_completed_wcrt_ub = !tm.wcrt.infinite;
                tm.completed_wcrt_ub = tm.wcrt;
                tm.wcrt_interval_tight =
                    wcrt_lb_valid_ && !tm.wcrt.infinite && !tm.wcrt_lb.infinite && tm.wcrt.value == tm.wcrt_lb.value;
                tm.wcrt_exact = tm.wcrt_interval_tight && exact_ && graph_complete();
                tm.wcrt_evidence = tm.wcrt_exact ? "exact_dbm" : (tm.wcrt.infinite ? "undecided" : "bounded_interval");
                if (!tm.wcrt_exact)
                {
                    tm.undecided_reason = tm.wcrt.infinite
                                              ? "unverified_cycle"
                                              : (!graph_complete() ? "graph_truncated" : "dbm_overapproximation");
                }
            }

            if (scg_lp_used)
            {
                const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
                const WindowEvalResult bcrt_res = evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max,
                                                                     w_dwell_min, false, false, false, false);
                if (!bcrt_res.reachable || !bcrt_res.has_upper_bound)
                {
                    tm.bcrt.infinite = true;
                }
                else
                {
                    tm.bcrt.value = bcrt_res.value;
                }

                const auto interf_w = [&](std::size_t v, const Edge &) { return task_suspended(task, v) ? 1.0 : 0.0; };
                const auto zero_lb = [](std::size_t, const Edge &) { return 0; };
                const WindowEvalResult interf_res =
                    evaluate_window_lp({&task}, release_states, interf_w, w_interf, zero_lb, true, false, false, true);
                if (interf_res.infinite)
                {
                    tm.worst_interference.infinite = true;
                }
                else if (interf_res.reachable && interf_res.has_upper_bound)
                {
                    tm.worst_interference.value = interf_res.upper_bound;
                }

                const auto block_w = [&](std::size_t v, const Edge &) {
                    return task_blocked_by_lower(task, v) ? 1.0 : 0.0;
                };
                const WindowEvalResult block_res =
                    evaluate_window_lp({&task}, release_states, block_w, w_block, zero_lb, true, false, false, true);
                if (block_res.infinite)
                {
                    tm.worst_blocking.infinite = true;
                }
                else if (block_res.reachable && block_res.has_upper_bound)
                {
                    tm.worst_blocking.value = block_res.upper_bound;
                }

                const auto init_wait_w = [&](std::size_t v, const Edge &) {
                    return task_waiting_initial(task, v) ? 1.0 : 0.0;
                };
                const WindowEvalResult init_wait_res =
                    evaluate_window_lp({&task}, release_states, init_wait_w, w_init_wait, zero_lb, true, false, false, true);
                if (init_wait_res.infinite)
                {
                    tm.worst_initial_wait.infinite = true;
                }
                else if (init_wait_res.reachable && init_wait_res.has_upper_bound)
                {
                    tm.worst_initial_wait.value = init_wait_res.upper_bound;
                }

                if (!task.spin_wait_places.empty())
                {
                    const auto spin_w = [&](std::size_t v, const Edge &) { return task_spinning(task, v) ? 1.0 : 0.0; };
                    const WindowEvalResult spin_res =
                        evaluate_window_lp({&task}, release_states, spin_w, w_spin, zero_lb, true, false, false, true);
                    if (spin_res.infinite)
                    {
                        tm.worst_spin_wait.infinite = true;
                    }
                    else if (spin_res.reachable && spin_res.has_upper_bound)
                    {
                        tm.worst_spin_wait.value = spin_res.upper_bound;
                    }
                }
                if (lp_t0.has_value())
                {
                    report.path_lp_ms +=
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - *lp_t0).count();
                }

                // R_disp interval [min, max]: first dispatch to completion
                const auto rdisp_w = [&](std::size_t v, const Edge &) { return task_waiting_initial(task, v) ? 0.0 : 1.0; };
                const auto w_rdisp_max = [&](std::size_t v, const Edge &e) {
                    return task_waiting_initial(task, v) ? 0 : e.dwell_max;
                };
                const auto w_rdisp_min = [&](std::size_t v, const Edge &e) {
                    return task_waiting_initial(task, v) ? 0 : e.dwell_min;
                };
                const WindowEvalResult rdisp_min_res =
                    evaluate_window_lp({&task}, release_states, rdisp_w, w_rdisp_max, w_rdisp_min, false, false, false, false);
                if (!rdisp_min_res.reachable || !rdisp_min_res.has_upper_bound)
                {
                    tm.r_disp_min.infinite = true;
                }
                else
                {
                    tm.r_disp_min.value = std::max<long long>(tm.bcet, rdisp_min_res.value);
                }
                if (tm.non_completion_certified || tm.wcrt.infinite)
                {
                    tm.r_disp_max.infinite = true;
                }
                else
                {
                    const WindowEvalResult rdisp_max_res = evaluate_window_lp(
                        {&task}, release_states, rdisp_w, w_rdisp_max, w_rdisp_min, true, false, true, true);
                    if (rdisp_max_res.infinite || !rdisp_max_res.has_upper_bound)
                    {
                        tm.r_disp_max.infinite = true;
                    }
                    else
                    {
                        tm.r_disp_max.value = std::max<long long>(tm.r_disp_min.infinite ? tm.bcet : tm.r_disp_min.value,
                                                                  rdisp_max_res.upper_bound);
                    }
                }
            }
            else
            {
                const auto dbm_t2 = std::chrono::steady_clock::now();
                tm.bcrt = tm.raw_dbm_bcrt;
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
                tm.r_disp_min = to_time(run_dp(task, w_rdisp_min, false, release_states));
                if (!tm.r_disp_min.infinite && tm.r_disp_min.value < tm.bcet)
                {
                    tm.r_disp_min.value = tm.bcet;
                }
                tm.r_disp_max = to_time(run_dp(task, w_rdisp_max, true, release_states));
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
                ab.dbm_wcrt = to_time(ab_dp_max);
                ab.dbm_bcrt = to_time(ab_dp_min);
                if (!ab.dbm_bcrt.infinite && tm.bcet > ab.dbm_bcrt.value)
                {
                    ab.dbm_bcrt.value = tm.bcet;
                }

                const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
                const auto t_loc0 = std::chrono::steady_clock::now();
                const WindowEvalResult local_res = evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max,
                                                                      w_dwell_min, true, false, false, false);
                const auto t_loc1 = std::chrono::steady_clock::now();
                ab.engine_local_lp_ms = std::chrono::duration<double, std::milli>(t_loc1 - t_loc0).count();
                ab.window_states = local_res.window_states;
                ab.window_edges = local_res.window_edges;
                ab.local_lp_wcrt = local_res.has_upper_bound ? TimeValue{local_res.upper_bound, false}
                                                             : TimeValue{0, true};

                const auto t_ful0 = std::chrono::steady_clock::now();
                const WindowEvalResult full_res = evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max,
                                                                     w_dwell_min, true, true, true, true);
                const WindowEvalResult full_min = evaluate_window_lp({&task}, release_states, unit_w, w_dwell_max,
                                                                     w_dwell_min, false, false, false, false);
                const auto t_ful1 = std::chrono::steady_clock::now();
                ab.engine_full_lp_ms = std::chrono::duration<double, std::milli>(t_ful1 - t_ful0).count();
                ab.lp_wcrt = full_res.has_upper_bound ? TimeValue{full_res.upper_bound, false} : TimeValue{0, true};
                ab.lp_bcrt = (full_min.reachable && full_min.has_upper_bound) ? TimeValue{full_min.value, false}
                                                                              : TimeValue{0, true};
                if (!ab.lp_bcrt.infinite && tm.bcet > ab.lp_bcrt.value)
                {
                    ab.lp_bcrt.value = tm.bcet;
                }
                ab.prefix_verified =
                    !full_res.prefix_unverified && !full_res.unverified_cycle && !full_res.budget_exceeded;
                ab.prefix_status = classify_prefix_status(full_res);
                if (!scg_lp_used)
                {
                    apply_lp_wcrt_fields(tm, full_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                         upper_bound_complete);
                    tm.window_states = full_res.window_states;
                    tm.window_edges = full_res.window_edges;
                    tm.prefix_verified = ab.prefix_verified;
                    tm.prefix_status = ab.prefix_status;
                    tm.bcrt = ab.lp_bcrt;
                    populate_decomposition(full_res);
                }
            }

            if (!tm.bcrt.infinite && tm.bcet > tm.bcrt.value)
            {
                tm.bcrt.value = tm.bcet;
            }
            tm.jitter.infinite = tm.wcrt.infinite;
            if (!tm.wcrt.infinite && !tm.bcrt.infinite)
            {
                tm.jitter.value = std::max<long long>(0, tm.wcrt.value - tm.bcrt.value);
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

        report.tasks.push_back(std::move(tm));
    }
}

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

    bool has_zones = num_vertices_ > 0;
    for (std::size_t sid = 0; sid < num_vertices_ && has_zones; ++sid)
    {
        if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0)
        {
            has_zones = false;
        }
    }

    for (const lower::ChainTrace &chain : trace_->chains)
    {
        ChainMetrics cm;
        cm.id = chain.id;
        cm.tasks = chain.tasks;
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

        const std::size_t k = stage_tasks.size();
        const bool use_lp = exact_wcrt_ && has_zones && wcrt_lb_valid_;

        auto run_chain_dp = [&](bool maximize, bool use_min_dwell) -> DPResult {
            const std::size_t total_states = num_vertices_ * k;
            std::vector<DPResult> memo(total_states);
            std::vector<char> color(total_states, 0);
            std::function<DPResult(std::size_t, std::size_t)> dfs = [&](std::size_t v, std::size_t s) -> DPResult {
                const std::size_t st = v * k + s;
                if (color[st] == 2)
                {
                    return memo[st];
                }
                if (color[st] == 1)
                {
                    DPResult r;
                    if (maximize)
                    {
                        r.reachable = true;
                        r.infinite = true;
                    }
                    return r;
                }
                color[st] = 1;
                DPResult best;
                for (const Edge &e : out_edges_[v])
                {
                    const int w = use_min_dwell ? e.dwell_min : e.dwell_max;
                    const bool completes_stage = edge_completes_task(*stage_tasks[s], v, e);
                    if (s + 1 == k && completes_stage)
                    {
                        DPResult cand;
                        cand.reachable = true;
                        if (is_inf(w))
                        {
                            cand.infinite = true;
                        }
                        else
                        {
                            cand.value = w;
                        }
                        best = maximize ? combine_max(best, cand) : combine_min(best, cand);
                    }
                    else
                    {
                        const std::size_t next_s = (completes_stage && s + 1 < k) ? (s + 1) : s;
                        if (next_s == 0 && !task_pending(*stage_tasks[0], e.target))
                        {
                            continue;
                        }
                        const DPResult sub = dfs(e.target, next_s);
                        if (!sub.reachable)
                        {
                            continue;
                        }
                        DPResult cand;
                        cand.reachable = true;
                        if (is_inf(w) || sub.infinite)
                        {
                            cand.infinite = true;
                        }
                        else
                        {
                            cand.value = static_cast<long long>(w) + sub.value;
                        }
                        best = maximize ? combine_max(best, cand) : combine_min(best, cand);
                    }
                }
                color[st] = 2;
                memo[st] = best;
                return best;
            };
            DPResult overall;
            for (std::size_t s : release_states)
            {
                const DPResult r = dfs(s, 0);
                if (r.reachable)
                {
                    overall = maximize ? combine_max(overall, r) : combine_min(overall, r);
                }
            }
            return overall;
        };

        bool infinite_proven = false;
        bool upper_bound_complete = true;
        if (use_lp)
        {
            const auto unit_w = [](std::size_t, const Edge &) { return 1.0; };
            const auto w_dwell_max = [](std::size_t, const Edge &e) { return e.dwell_max; };
            const auto w_dwell_min = [](std::size_t, const Edge &e) { return e.dwell_min; };
            const WindowEvalResult max_res = evaluate_window_lp(stage_tasks, release_states, unit_w, w_dwell_max,
                                                                w_dwell_min, true, true, true, true);
            apply_lp_wcrt_fields(cm, max_res, graph_complete(), exact_, wcrt_lb_valid_, infinite_proven,
                                 upper_bound_complete);

            const WindowEvalResult min_res = evaluate_window_lp(stage_tasks, release_states, unit_w, w_dwell_max,
                                                                w_dwell_min, false, false, false, false);
            if (!min_res.reachable || !min_res.has_upper_bound)
            {
                cm.bcrt.infinite = true;
            }
            else
            {
                cm.bcrt.value = min_res.value;
            }
        }
        else
        {
            cm.wcrt = to_time(run_chain_dp(true, false));
            if (wcrt_lb_valid_)
            {
                cm.wcrt_lb = to_time(run_chain_dp(true, true));
            }
            cm.bcrt = to_time(run_chain_dp(false, true));
            infinite_proven = false;
            upper_bound_complete = !cm.wcrt.infinite;
            cm.has_completed_wcrt_lb = wcrt_lb_valid_ && !cm.wcrt_lb.infinite;
            cm.completed_wcrt_lb = cm.wcrt_lb;
            cm.has_completed_wcrt_ub = !cm.wcrt.infinite;
            cm.completed_wcrt_ub = cm.wcrt;
            cm.wcrt_interval_tight =
                wcrt_lb_valid_ && !cm.wcrt.infinite && !cm.wcrt_lb.infinite && cm.wcrt.value == cm.wcrt_lb.value;
            cm.wcrt_exact = cm.wcrt_interval_tight && exact_ && graph_complete();
            cm.wcrt_evidence = cm.wcrt_exact ? "exact_dbm" : (cm.wcrt.infinite ? "undecided" : "bounded_interval");
            if (!cm.wcrt_exact)
            {
                cm.undecided_reason = cm.wcrt.infinite
                                          ? "unverified_cycle"
                                          : (!graph_complete() ? "graph_truncated" : "dbm_overapproximation");
            }
        }

        cm.jitter.infinite = cm.wcrt.infinite;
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
