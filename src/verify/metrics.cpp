/// @file metrics.cpp
/// @brief Core structural, schedulability, lock, utilization, and symmetry metrics
///        for `MetricsAnalyzer` over symbolic P-TPN ZoneGraphs.
///
/// Key formal invariants enforced here:
/// - `report.deadlock_analysis_certified` requires `!graph_truncated_ && !horizon_truncated && exact_`,
///   preventing deadlock certification on over-approximated graphs (`UpperBound`,
///   `Extrapolation`, `MaxLowerBound`, `Intersection`, `Symmetry`).
/// - Candidate deadlock sinks are verified for concrete continuous-time reachability
///   from `initial_vertices_` via `find_simple_prefixes` + `solve_scg_window_lp`
///   before being certified into `report.deadlock_states`; LP budget/error or
///   unexhausted cyclic prefix spaces fail closed by clearing `deadlock_analysis_certified`.
/// - Delayed FIFO channels measure combined `M(tx_place) + M(buffer_place)` occupancy,
///   and uncertified channel overflows on over-approximated or stopwatch graphs yield
///   `Schedulability::Unknown` rather than false `Unschedulable`.
/// - Lock contention (`compute_locks`) is strictly scoped per lock via `TaskTrace::lock_spans`,
///   and `worst_hold` / `total_wait` use Tarjan SCC + DAG longest-path DP over contiguous
///   held/contended subgraphs rather than single-vertex dwell maxima.
/// - Sporadic tasks (`latest == kInfTime`) contribute `0` to `util_min`.

#include "verify/metrics.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <numeric>
#include <queue>
#include <set>
#include <unordered_map>
#include <utility>

#include "common/platform.h"
#include "passes/probes.h"
#include "verify/path_witness_lp.h"

namespace ptpn::verify
{

namespace
{

TimeValue time_max(const TimeValue &left, const TimeValue &right)
{
    if (left.infinite)
    {
        return left;
    }
    if (right.infinite)
    {
        return right;
    }
    return left.value >= right.value ? left : right;
}

TimeValue time_min(const TimeValue &left, const TimeValue &right)
{
    if (left.infinite)
    {
        return right;
    }
    if (right.infinite)
    {
        return left;
    }
    return left.value <= right.value ? left : right;
}

bool is_time_equal(const TimeValue &left, const TimeValue &right)
{
    return !left.infinite && !right.infinite && left.value == right.value;
}

long long lcm_ll(long long a, long long b)
{
    if (a == 0 || b == 0)
    {
        return 0;
    }
    const long long g = std::gcd(a, b);
    return (a / g) * b;
}

} // namespace

std::string TimeValue::to_string() const
{
    return infinite ? std::string("inf") : std::to_string(value);
}

MetricsAnalyzer::MetricsAnalyzer(const engine::ZoneGraph &graph, const petri::Net &net, engine::SCVertex initial,
                                 const lower::LoweringTrace *trace, bool exact, bool wcrt_lb_valid)
    : MetricsAnalyzer(graph, net, std::vector<engine::SCVertex>{initial}, trace, exact, wcrt_lb_valid)
{
}

MetricsAnalyzer::MetricsAnalyzer(const engine::ZoneGraph &graph, const petri::Net &net,
                                 std::span<const engine::SCVertex> initial_vertices, const lower::LoweringTrace *trace,
                                 bool exact, bool wcrt_lb_valid)
    : graph_(graph), net_(net), trace_(trace), initial_vertices_(initial_vertices.begin(), initial_vertices.end()),
      exact_(exact), wcrt_lb_valid_(wcrt_lb_valid)
{
    if (trace_ != nullptr)
    {
        probes_ = passes::build_job_probes(net_, *trace_);
    }
    flatten_graph();
    build_topology();
}

void MetricsAnalyzer::set_horizon_info(HorizonInfo info)
{
    horizon_ = info;
}

void MetricsAnalyzer::set_completion_observation(bool enabled, bool saturate)
{
    observation_ = enabled;
    saturate_observation_ = saturate;
}

void MetricsAnalyzer::set_exact_wcrt(bool enabled)
{
    exact_wcrt_ = enabled;
}

void MetricsAnalyzer::set_lp_query_budget(std::size_t max_queries)
{
    lp_query_budget_ = max_queries;
}

void MetricsAnalyzer::set_graph_truncated(bool truncated)
{
    graph_truncated_ = truncated;
}

void MetricsAnalyzer::set_certified_deadlock_vertex(std::optional<engine::SCVertex> vertex)
{
    certified_deadlock_vertex_ = vertex;
}

void MetricsAnalyzer::set_periodic_certification(bool enabled)
{
    periodic_certification_ = enabled;
}

void MetricsAnalyzer::set_overflowed_places(std::span<const PlaceId> places)
{
    overflowed_places_.assign(places.begin(), places.end());
}

void MetricsAnalyzer::set_symmetry_task_groups(std::vector<std::vector<std::string>> groups)
{
    symmetry_task_groups_ = std::move(groups);
}

void MetricsAnalyzer::set_suspension_clocks_projected(bool projected)
{
    suspension_clocks_projected_ = projected;
}

void MetricsAnalyzer::set_check_max_suspension(bool enabled)
{
    check_max_suspension_ = enabled;
}

void MetricsAnalyzer::set_suspension_threshold(std::optional<double> threshold)
{
    suspension_threshold_ = threshold;
}

void MetricsAnalyzer::set_suspension_focus_task(std::string task_name)
{
    suspension_focus_task_ = std::move(task_name);
}

void MetricsAnalyzer::set_ablate_target_task(std::string task_name)
{
    ablate_target_task_ = std::move(task_name);
}

bool MetricsAnalyzer::has_valid_zones() const noexcept
{
    if (num_vertices_ == 0)
    {
        return false;
    }
    for (std::size_t sid = 0; sid < num_vertices_; ++sid)
    {
        if (graph_.zone_dim(static_cast<engine::SCVertex>(scvertex_of_[sid])) == 0)
        {
            return false;
        }
    }
    return true;
}

/// Enumerates up to `kMaxPrefixes` shortest simple SCG paths from `initial_compact_ids_`
/// to `target_v` using reverse-BFS distance heuristic A* search, caching the result in
/// `prefix_cache_`.
///
/// Soundness metadata:
/// - `search_truncated == false && has_cycle_on_reach == false` certifies that `prefixes`
///   is the complete set of ALL ZoneGraph paths from initial states to `target_v`.
const MetricsAnalyzer::CachedPrefixEntry &MetricsAnalyzer::find_simple_prefixes(std::size_t target_v) const
{
    const auto it = prefix_cache_.find(target_v);
    if (it != prefix_cache_.end())
    {
        return it->second;
    }

    CachedPrefixEntry entry;
    if (target_v >= num_vertices_)
    {
        return prefix_cache_.emplace(target_v, std::move(entry)).first->second;
    }
    if (initial_compact_set_.contains(target_v))
    {
        entry.prefixes.push_back({target_v, {}});
        return prefix_cache_.emplace(target_v, std::move(entry)).first->second;
    }
    if (initial_compact_ids_.empty())
    {
        return prefix_cache_.emplace(target_v, std::move(entry)).first->second;
    }

    if (!graph_rev_built_)
    {
        graph_rev_adj_.assign(num_vertices_, {});
        for (std::size_t u = 0; u < num_vertices_; ++u)
        {
            for (const Edge &e : out_edges_[u])
            {
                if (e.target < num_vertices_)
                {
                    graph_rev_adj_[e.target].push_back(u);
                }
            }
        }
        graph_rev_built_ = true;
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
        for (std::size_t prev : graph_rev_adj_[cur])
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
    for (std::size_t init_id : initial_compact_ids_)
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
    while (!q.empty() && entry.prefixes.size() < kMaxPrefixes && expansions < kMaxExpansions)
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
                CachedPrefix cand;
                cand.initial_id = cur.initial_id;
                cand.steps = cur.steps;
                cand.steps.push_back(step);
                entry.prefixes.push_back(std::move(cand));
                if (entry.prefixes.size() >= kMaxPrefixes)
                {
                    entry.search_truncated = true;
                    break;
                }
                continue;
            }
            if (cur.steps.size() + 1 >= kMaxPrefixDepth)
            {
                entry.search_truncated = true;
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
                entry.has_cycle_on_reach = true;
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
    if (!q.empty())
    {
        entry.search_truncated = true;
    }

    return prefix_cache_.emplace(target_v, std::move(entry)).first->second;
}

void MetricsAnalyzer::flatten_graph()
{
    num_vertices_ = graph_.num_vertices();
    out_edges_.assign(num_vertices_, {});
    discrete_of_.assign(num_vertices_, nullptr);
    scvertex_of_.assign(num_vertices_, 0);
    initial_compact_ids_.clear();
    initial_compact_set_.clear();
    graph_rev_adj_.clear();
    graph_rev_built_ = false;
    prefix_cache_.clear();

    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        const std::size_t sid = graph_.compact_vertex(v).id;
        if (sid < num_vertices_)
        {
            discrete_of_[sid] = &graph_.discrete(v);
            scvertex_of_[sid] = v;
        }
    }

    for (engine::SCVertex iv : initial_vertices_)
    {
        if (iv < graph_.num_vertices())
        {
            const std::size_t cid = graph_.compact_vertex(iv).id;
            if (cid < num_vertices_ && initial_compact_set_.insert(cid).second)
            {
                initial_compact_ids_.push_back(cid);
            }
        }
    }

    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        const std::size_t sid = graph_.compact_vertex(v).id;
        if (sid >= num_vertices_)
        {
            continue;
        }
        const auto &edges = graph_.out_edges(v);
        out_edges_[sid].reserve(edges.size());
        for (const engine::OutEdgeRecord &rec : edges)
        {
            const std::size_t tid = graph_.compact_vertex(rec.target).id;
            if (tid >= num_vertices_)
            {
                continue;
            }
            Edge e;
            e.target = tid;
            e.transition_id = rec.weight.transition_id;
            e.dwell_min = rec.weight.dwell_min;
            e.dwell_max = rec.weight.dwell_max;
            e.observed_response = rec.weight.observed_response;
            out_edges_[sid].push_back(e);
        }
    }
}

void MetricsAnalyzer::build_topology()
{
    transition_task_.assign(net_.num_transitions(), -1);
    transition_is_exec_.assign(net_.num_transitions(), false);
    tasks_.clear();

    if (trace_ == nullptr)
    {
        return;
    }

    for (const lower::TaskTrace &src : trace_->tasks)
    {
        TaskTopology topo;
        topo.name = src.name;
        topo.core = src.core;
        topo.priority = src.priority;
        topo.wcet = src.wcet;
        topo.bcet = src.bcet;
        topo.suspend_min = src.suspend_min;
        topo.period = src.period;
        topo.deadline = src.deadline;
        topo.preemption_cost = src.preemption_cost;
        topo.is_isr = src.is_isr;
        topo.irq_priority = src.irq_priority;
        topo.maskable = src.maskable;
        topo.nested = src.nested;
        topo.max_response_jitter = src.max_response_jitter;
        topo.max_suspension = src.max_suspension;
        topo.locks = src.locks;
        for (const std::string &lock_name : src.locks)
        {
            const auto lock_it = trace_->lock_places.find(lock_name);
            if (lock_it != trace_->lock_places.end() && lock_it->second.is_valid())
            {
                topo.lock_places.push_back(lock_it->second.index());
            }
        }

        const int task_index = static_cast<int>(tasks_.size());
        for (PlaceId p : src.all_places)
        {
            if (p.is_valid())
            {
                topo.all_places.push_back(p.index());
            }
        }
        for (PlaceId p : src.in_flight_places)
        {
            if (p.is_valid())
            {
                topo.in_flight_places.push_back(p.index());
            }
        }
        for (PlaceId p : src.admitted_places)
        {
            if (p.is_valid())
            {
                topo.admitted_places.push_back(p.index());
            }
        }
        for (PlaceId p : src.entry_places)
        {
            if (p.is_valid())
            {
                topo.entry_places.push_back(p.index());
            }
        }
        if (topo.in_flight_places.empty())
        {
            for (std::size_t p : topo.all_places)
            {
                if (!src.exit_place.is_valid() || p != src.exit_place.index())
                {
                    topo.in_flight_places.push_back(p);
                }
            }
        }
        for (TransitionId tid : src.all_transitions)
        {
            if (!tid.is_valid())
            {
                continue;
            }
            const std::size_t t = tid.index();
            topo.all_transitions.push_back(t);
            if (t < transition_task_.size())
            {
                transition_task_[t] = task_index;
            }
        }
        for (TransitionId tid : src.exec_transitions)
        {
            if (!tid.is_valid())
            {
                continue;
            }
            const std::size_t t = tid.index();
            topo.exec_transitions.push_back(t);
            if (t < transition_is_exec_.size())
            {
                transition_is_exec_[t] = true;
            }
            if (const std::optional<std::size_t> rec = net_.recovery_transition_of(t); rec.has_value())
            {
                topo.recovery_transitions.push_back(*rec);
                topo.all_transitions.push_back(*rec);
                if (*rec < transition_task_.size())
                {
                    transition_task_[*rec] = task_index;
                }
            }
        }
        for (TransitionId tid : src.suspend_transitions)
        {
            if (tid.is_valid())
            {
                topo.suspend_transitions.push_back(tid.index());
            }
        }
        for (TransitionId tid : src.completion_transitions)
        {
            if (tid.is_valid())
            {
                topo.completion_transitions.push_back(tid.index());
            }
        }
        for (const lower::LockSpanTrace &span : src.lock_spans)
        {
            const bool has_lp = span.lock_place.is_valid();
            for (const PlaceId rp : span.request_places)
            {
                if (!rp.is_valid())
                {
                    continue;
                }
                if (has_lp)
                {
                    topo.lock_request_bindings.emplace_back(span.lock_place.index(), rp.index());
                }
                if (!span.is_spin)
                {
                    topo.lock_request_places.push_back(rp.index());
                }
            }
            if (span.is_spin)
            {
                const std::size_t n = std::min(span.request_places.size(), span.acquire_transitions.size());
                for (std::size_t i = 0; i < n; ++i)
                {
                    if (span.request_places[i].is_valid() && span.acquire_transitions[i].is_valid())
                    {
                        topo.spin_wait_places.push_back(span.request_places[i].index());
                        topo.spin_acquire_transitions.push_back(span.acquire_transitions[i].index());
                    }
                }
            }
        }

        if (src.entry_place.is_valid())
        {
            topo.entry_place = src.entry_place.index();
            topo.has_entry = true;
        }
        else if (!topo.entry_places.empty())
        {
            topo.entry_place = topo.entry_places.front();
            topo.has_entry = true;
        }
        else if (!topo.all_places.empty())
        {
            topo.entry_place = topo.all_places.front();
            topo.has_entry = true;
        }

        if (src.exit_place.is_valid())
        {
            topo.end_place = src.exit_place.index();
            topo.has_end = true;
        }

        if (src.periodic_transition.has_value() && src.periodic_transition->is_valid())
        {
            topo.periodic_transition = src.periodic_transition->index();
        }

        tasks_.push_back(std::move(topo));
    }
}

bool MetricsAnalyzer::task_at_entry(const TaskTopology &task, std::size_t v) const
{
    const std::vector<int> &m = discrete_of_[v]->marking;
    if (!task.entry_places.empty())
    {
        for (std::size_t p : task.entry_places)
        {
            if (p >= m.size() || m[p] <= 0)
            {
                return false;
            }
        }
        return true;
    }
    return task.has_entry && task.entry_place < m.size() && m[task.entry_place] > 0;
}

bool MetricsAnalyzer::edge_releases_task(const TaskTopology &task, std::size_t v, const Edge &e) const
{
    if (task.entry_places.size() > 1)
    {
        return !task_at_entry(task, v) && task_at_entry(task, e.target);
    }
    if (!task.has_entry)
    {
        return false;
    }
    const std::vector<int> &mv = discrete_of_[v]->marking;
    const std::vector<int> &mt = discrete_of_[e.target]->marking;
    return task.entry_place < mt.size() && task.entry_place < mv.size() && mt[task.entry_place] > mv[task.entry_place];
}

bool MetricsAnalyzer::edge_completes_task(const TaskTopology &task, std::size_t v, const Edge &e) const
{
    if (!task.completion_transitions.empty())
    {
        const std::size_t tid = static_cast<std::size_t>(e.transition_id);
        return std::find(task.completion_transitions.begin(), task.completion_transitions.end(), tid) !=
               task.completion_transitions.end();
    }
    return task.has_end && task.end_place < discrete_of_[e.target]->marking.size() &&
           task.end_place < discrete_of_[v]->marking.size() &&
           discrete_of_[e.target]->marking[task.end_place] > discrete_of_[v]->marking[task.end_place];
}

/// Counts concurrent in-flight jobs of `task` at compact state `v`.
/// For conjunctive AND-join tasks (`entry_places.size() > 1`), complete ready jobs
/// at the entry barrier equal `min_{ep in entry_places} M(ep)` (a partial arrival on
/// one branch does not yet release a job), plus any tokens in `admitted_places`.
int MetricsAnalyzer::count_task_in_flight(const TaskTopology &task, std::size_t v) const
{
    const std::vector<int> &m = discrete_of_[v]->marking;
    if (task.entry_places.size() > 1)
    {
        int entry_jobs = std::numeric_limits<int>::max();
        for (std::size_t ep : task.entry_places)
        {
            entry_jobs = std::min(entry_jobs, ep < m.size() ? m[ep] : 0);
        }
        if (entry_jobs == std::numeric_limits<int>::max())
        {
            entry_jobs = 0;
        }
        int admitted_jobs = 0;
        for (std::size_t ap : task.admitted_places)
        {
            if (ap < m.size())
            {
                admitted_jobs += m[ap];
            }
        }
        return entry_jobs + admitted_jobs;
    }
    int sum = 0;
    for (std::size_t p : task.in_flight_places)
    {
        if (p < m.size())
        {
            sum += m[p];
        }
    }
    return sum;
}

bool MetricsAnalyzer::task_in_flight(const TaskTopology &task, std::size_t v) const
{
    return task_pending(task, v);
}

bool MetricsAnalyzer::task_pending(const TaskTopology &task, std::size_t v) const
{
    const std::vector<int> &m = discrete_of_[v]->marking;
    if (task.entry_places.size() > 1)
    {
        if (task_at_entry(task, v))
        {
            return true;
        }
        for (std::size_t p : task.admitted_places)
        {
            if (p < m.size() && m[p] > 0)
            {
                return true;
            }
        }
        return false;
    }
    for (std::size_t p : task.in_flight_places)
    {
        if (p < m.size() && m[p] > 0)
        {
            return true;
        }
    }
    return false;
}

bool MetricsAnalyzer::task_active(const TaskTopology &task, std::size_t v) const
{
    const engine::TransitionSet &active = discrete_of_[v]->priority_enabled;
    for (std::size_t t : task.all_transitions)
    {
        if (engine::contains(active, t))
        {
            return true;
        }
    }
    return false;
}

bool MetricsAnalyzer::task_has_active_recovery(const TaskTopology &task, std::size_t v) const
{
    const engine::TransitionSet &active = discrete_of_[v]->priority_enabled;
    for (std::size_t rt : task.recovery_transitions)
    {
        if (engine::contains(active, rt))
        {
            return true;
        }
    }
    return false;
}

bool MetricsAnalyzer::task_suspended(const TaskTopology &task, std::size_t v) const
{
    const engine::TransitionSet &susp = discrete_of_[v]->suspended;
    for (std::size_t t : task.exec_transitions)
    {
        if (engine::contains(susp, t))
        {
            return true;
        }
    }
    return false;
}

/// Returns true if `task` is delayed by higher/equal-priority same-core interference
/// at state `v`: either explicitly suspended (`task_suspended`) OR ready-but-not-active
/// (e.g., non-suspendable `T_NS` or `FixedRestart` execution transition in `struct_enabled`
/// but not `priority_enabled`) while a higher/equal-priority transition or busy-spinning
/// task occupies `task.core`.
bool MetricsAnalyzer::task_interfered(const TaskTopology &task, std::size_t v) const
{
    if (task_suspended(task, v))
    {
        return true;
    }
    if (task.core < 0 || !task_pending(task, v) || task_active(task, v))
    {
        return false;
    }
    const engine::DiscreteLayout *dl = discrete_of_[v];
    bool ready_not_active_on_core = false;
    int self_prio = task.is_isr ? task.irq_priority : task.priority;
    bool has_ready_prio = false;
    for (std::size_t t : task.exec_transitions)
    {
        if (t < net_.num_transitions() && net_.transition(TransitionId{t}).core == task.core &&
            engine::contains(dl->struct_enabled, t) && !engine::contains(dl->priority_enabled, t))
        {
            ready_not_active_on_core = true;
            const int tp = net_.transition(TransitionId{t}).priority;
            self_prio = has_ready_prio ? std::max(self_prio, tp) : tp;
            has_ready_prio = true;
        }
    }
    if (!ready_not_active_on_core)
    {
        return false;
    }

    auto beats_or_ties_self = [&](bool owner_is_isr, bool owner_maskable, int owner_prio) -> bool {
        if (!task.is_isr && owner_is_isr)
        {
            return true;
        }
        if (task.is_isr && !owner_is_isr)
        {
            return false;
        }
        if (task.is_isr && owner_is_isr && task.maskable != owner_maskable)
        {
            return !owner_maskable && task.maskable;
        }
        return owner_prio >= self_prio;
    };

    for (std::size_t t : dl->priority_enabled)
    {
        if (t >= net_.num_transitions())
        {
            continue;
        }
        const auto &tr = net_.transition(TransitionId{t});
        const bool is_exec_or_rec =
            (t < transition_is_exec_.size() && transition_is_exec_[t]) || tr.recovery_for.has_value();
        if (!is_exec_or_rec || tr.core != task.core)
        {
            continue;
        }
        const int owner = t < transition_task_.size() ? transition_task_[t] : -1;
        const bool owner_is_isr = (owner >= 0 && static_cast<std::size_t>(owner) < tasks_.size())
                                      ? tasks_[static_cast<std::size_t>(owner)].is_isr
                                      : false;
        const bool owner_maskable = (owner >= 0 && static_cast<std::size_t>(owner) < tasks_.size())
                                        ? tasks_[static_cast<std::size_t>(owner)].maskable
                                        : true;
        if (beats_or_ties_self(owner_is_isr, owner_maskable, tr.priority))
        {
            return true;
        }
    }

    // Higher/equal-priority busy-spinning tasks on the same core also interfere.
    for (const TaskTopology &other : tasks_)
    {
        if (other.core != task.core || other.name == task.name || !task_spinning(other, v))
        {
            continue;
        }
        const int other_prio = other.is_isr ? other.irq_priority : other.priority;
        if (beats_or_ties_self(other.is_isr, other.maskable, other_prio))
        {
            return true;
        }
    }
    return false;
}

/// Returns true if `task` is strictly waiting before its first CPU dispatch at `v`.
///
/// Symbolic zone boundary invariant:
/// When `first_exec` is suspended at `entry_place`, we test `D[h_first, 0] <= 0`
/// (upper bound `h_first <= 0`, i.e., `h_first == 0` identically throughout the entire
/// symbolic zone) rather than `D[0, h_first] == 0` (lower bound `h_first >= 0`, where
/// `h_first == 0` is merely possible alongside `h_first > 0` in a mixed zone).
/// This guarantees `r_disp_max` (first dispatch to completion) never under-approximates
/// post-dispatch time on mixed symbolic zones, while `worst_initial_wait` counts only
/// strictly pre-dispatch zones without conflating post-service preemption.
bool MetricsAnalyzer::task_waiting_initial(const TaskTopology &task, std::size_t v) const
{
    if (!task_pending(task, v) || task_active(task, v))
    {
        return false;
    }
    if (!task_suspended(task, v))
    {
        return task_at_entry(task, v);
    }
    if (!task_at_entry(task, v) || task.exec_transitions.empty())
    {
        return false;
    }
    const std::size_t first_exec = task.exec_transitions.front();
    const engine::DiscreteLayout *layout = discrete_of_[v];
    const int clock_idx =
        first_exec < layout->exec_clock_of_transition.size() ? layout->exec_clock_of_transition[first_exec] : -1;
    if (clock_idx <= 0)
    {
        return true;
    }
    const engine::SCVertex scv = static_cast<engine::SCVertex>(scvertex_of_[v]);
    const std::size_t dim = graph_.zone_dim(scv);
    const int *z = graph_.zone_data(scv);
    if (z == nullptr || static_cast<std::size_t>(clock_idx) >= dim)
    {
        return false;
    }
    return z[static_cast<std::size_t>(clock_idx) * dim] <= 0;
}

bool MetricsAnalyzer::task_spinning(const TaskTopology &task, std::size_t v) const
{
    if (task.spin_wait_places.empty())
    {
        return false;
    }
    const std::vector<int> &m = discrete_of_[v]->marking;
    const engine::TransitionSet &active = discrete_of_[v]->priority_enabled;
    for (std::size_t i = 0; i < task.spin_wait_places.size(); ++i)
    {
        const std::size_t wp = task.spin_wait_places[i];
        if (wp < m.size() && m[wp] > 0)
        {
            if (i >= task.spin_acquire_transitions.size() ||
                !engine::contains(active, task.spin_acquire_transitions[i]))
            {
                return true;
            }
        }
    }
    return false;
}

bool MetricsAnalyzer::core_busy(int core, std::size_t v) const
{
    if (core < 0)
    {
        return false;
    }
    for (std::size_t t : discrete_of_[v]->priority_enabled)
    {
        if (t < net_.num_transitions() &&
            ((t < transition_is_exec_.size() && transition_is_exec_[t]) ||
             net_.transition(TransitionId{t}).recovery_for.has_value()) &&
            net_.transition(TransitionId{t}).core == core)
        {
            return true;
        }
    }
    for (const TaskTopology &task : tasks_)
    {
        if (task.core == core && task_spinning(task, v))
        {
            return true;
        }
    }
    return false;
}

/// Returns true iff `task` is blocked by lower-priority activity or an unavailable lock
/// that `task` is currently requesting at state `v`:
/// - Same-core blocking inspects both execution and CRPD recovery transitions using
///   the active transition's priority `tr.priority` (honoring per-segment overrides).
/// - Lock-unavailability blocking requires `task` to actually hold a token at a
///   request/spin-wait place for that specific unavailable lock (never firing merely
///   because another core holds a shared lock while `task` is still at `entry_place`).
bool MetricsAnalyzer::task_blocked_by_lower(const TaskTopology &task, std::size_t v) const
{
    if (task.core < 0)
    {
        return false;
    }
    if (!task_pending(task, v) || task_active(task, v))
    {
        return false;
    }
    const engine::DiscreteLayout *dl = discrete_of_[v];
    int self_prio = task.is_isr ? task.irq_priority : task.priority;
    bool has_ready_prio = false;
    for (std::size_t st : task.all_transitions)
    {
        if (st < net_.num_transitions() && net_.transition(TransitionId{st}).core == task.core &&
            engine::contains(dl->struct_enabled, st))
        {
            const int tp = net_.transition(TransitionId{st}).priority;
            self_prio = has_ready_prio ? std::max(self_prio, tp) : tp;
            has_ready_prio = true;
        }
    }

    bool higher_on_core = false;
    for (std::size_t t : dl->priority_enabled)
    {
        if (t >= net_.num_transitions())
        {
            continue;
        }
        const auto &tr = net_.transition(TransitionId{t});
        const bool is_exec_or_rec =
            (t < transition_is_exec_.size() && transition_is_exec_[t]) || tr.recovery_for.has_value();
        if (!is_exec_or_rec || tr.core != task.core)
        {
            continue;
        }
        const int owner = t < transition_task_.size() ? transition_task_[t] : -1;
        const bool owner_is_isr = (owner >= 0 && static_cast<std::size_t>(owner) < tasks_.size())
                                      ? tasks_[static_cast<std::size_t>(owner)].is_isr
                                      : false;
        const bool owner_maskable = (owner >= 0 && static_cast<std::size_t>(owner) < tasks_.size())
                                        ? tasks_[static_cast<std::size_t>(owner)].maskable
                                        : true;
        const int owner_prio = tr.priority;
        if (task.is_isr && !owner_is_isr)
        {
            return true;
        }
        if (!task.is_isr && owner_is_isr)
        {
            higher_on_core = true;
            continue;
        }
        if (task.is_isr && owner_is_isr && task.maskable != owner_maskable)
        {
            if (!task.maskable && owner_maskable)
            {
                return true;
            }
            higher_on_core = true;
            continue;
        }
        if (owner_prio < self_prio)
        {
            return true;
        }
        if (owner_prio > self_prio)
        {
            higher_on_core = true;
        }
    }
    if (!higher_on_core)
    {
        const std::vector<int> &m = dl->marking;
        if (!task.lock_request_bindings.empty())
        {
            for (const auto &[lp, rp] : task.lock_request_bindings)
            {
                if (rp < m.size() && m[rp] > 0 && lp < m.size() && m[lp] == 0)
                {
                    return true;
                }
            }
        }
        else if (!task.lock_request_places.empty() || !task.spin_wait_places.empty())
        {
            bool at_req = false;
            for (std::size_t rp : task.lock_request_places)
            {
                if (rp < m.size() && m[rp] > 0)
                {
                    at_req = true;
                    break;
                }
            }
            for (std::size_t wp : task.spin_wait_places)
            {
                if (wp < m.size() && m[wp] > 0)
                {
                    at_req = true;
                    break;
                }
            }
            if (at_req)
            {
                for (std::size_t lp : task.lock_places)
                {
                    if (lp < m.size() && m[lp] == 0)
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

void MetricsAnalyzer::compute_structural(MetricsReport &report)
{
    report.max_tokens_per_place.assign(net_.num_places(), 0);
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        const std::vector<int> &m = discrete_of_[v]->marking;
        for (std::size_t p = 0; p < m.size() && p < report.max_tokens_per_place.size(); ++p)
        {
            report.max_tokens_per_place[p] = std::max(report.max_tokens_per_place[p], m[p]);
        }
    }

    report.bounded = true;
    for (PlaceId pid : overflowed_places_)
    {
        if (pid.is_valid() && pid.index() < net_.num_places())
        {
            report.bounded = false;
            report.overflow_places.push_back(net_.place(pid).name);
        }
    }

    const bool has_zones = has_valid_zones();
    std::size_t structural_lp_queries = 0;

    // Verifies whether compact vertex `v` (and optional trailing edge `trailing_step`)
    // admits a concretely LP-feasible path from `initial_compact_ids_`.
    // Sets `undecided = true` when LP budget/solver errors or truncated/cyclic prefix search
    // prevent proving unreachability.
    auto verify_concrete_reachability = [&](std::size_t v, const std::optional<ScgPathStep> &trailing_step,
                                            bool &undecided) -> bool {
        if (initial_compact_set_.contains(v))
        {
            if (!trailing_step.has_value())
            {
                return true;
            }
            if (!exact_wcrt_ || !has_zones)
            {
                if (report.t2_transitions == 0)
                {
                    return true;
                }
                undecided = true;
                return false;
            }
            if (structural_lp_queries >= lp_query_budget_)
            {
                undecided = true;
                return false;
            }
            ++structural_lp_queries;
            const std::vector<ScgPathStep> steps{*trailing_step};
            const std::vector<double> zero_w{0.0};
            const PathTimingResult lp = solve_scg_window_lp(
                net_, graph_, trace_, v, steps, 0, zero_w, /*solve_min=*/true, /*solve_max=*/false, scvertex_of_);
            if (lp.solver_error)
            {
                undecided = true;
                return false;
            }
            return lp.feasible;
        }

        const CachedPrefixEntry &pref_entry = find_simple_prefixes(v);
        if (pref_entry.prefixes.empty())
        {
            if (pref_entry.search_truncated)
            {
                undecided = true;
            }
            return false;
        }
        if (!exact_wcrt_ || !has_zones)
        {
            if (report.t2_transitions == 0)
            {
                return true;
            }
            undecided = true;
            return false;
        }

        for (const CachedPrefix &p0 : pref_entry.prefixes)
        {
            if (structural_lp_queries >= lp_query_budget_)
            {
                undecided = true;
                return false;
            }
            std::vector<ScgPathStep> full_steps = p0.steps;
            if (trailing_step.has_value())
            {
                full_steps.push_back(*trailing_step);
            }
            ++structural_lp_queries;
            const std::vector<double> zero_w(full_steps.size(), 0.0);
            const PathTimingResult lp =
                solve_scg_window_lp(net_, graph_, trace_, p0.initial_id, full_steps, 0, zero_w, /*solve_min=*/true,
                                    /*solve_max=*/false, scvertex_of_);
            if (lp.solver_error)
            {
                undecided = true;
                return false;
            }
            if (lp.feasible)
            {
                return true;
            }
        }

        if (pref_entry.search_truncated || pref_entry.has_cycle_on_reach)
        {
            undecided = true;
        }
        return false;
    };

    channel_overflow_certified_.clear();
    if (trace_ != nullptr)
    {
        for (const lower::ChannelTrace &ch : trace_->channels)
        {
            ChannelMetrics cm;
            cm.source = ch.source;
            cm.target = ch.target;
            cm.buffer_size = ch.buffer_size;
            cm.initial_tokens = ch.initial_tokens;
            cm.drop_on_full = ch.drop_on_full;
            cm.payload_bytes = ch.payload_bytes;
            bool ch_certified = false;
            if (ch.buffer_place.is_valid() && ch.buffer_place.index() < report.max_tokens_per_place.size())
            {
                const std::size_t buf_idx = ch.buffer_place.index();
                const bool has_tx = ch.tx_place.is_valid() && ch.tx_place.index() < report.max_tokens_per_place.size();
                const std::size_t tx_idx = has_tx ? ch.tx_place.index() : 0;
                int max_occ = report.max_tokens_per_place[buf_idx];
                if (has_tx)
                {
                    // Delayed FIFO channels split queued and in-transit messages across
                    // `buffer_place` and `tx_place`; report combined occupancy against `buffer_size`.
                    for (std::size_t v = 0; v < num_vertices_; ++v)
                    {
                        const std::vector<int> &m = discrete_of_[v]->marking;
                        if (buf_idx < m.size() && tx_idx < m.size())
                        {
                            max_occ = std::max(max_occ, m[buf_idx] + m[tx_idx]);
                        }
                    }
                }
                cm.max_occupancy = max_occ;
                const bool buf_ovf = std::find(overflowed_places_.begin(), overflowed_places_.end(), ch.buffer_place) !=
                                     overflowed_places_.end();
                const bool tx_ovf = has_tx && std::find(overflowed_places_.begin(), overflowed_places_.end(),
                                                        ch.tx_place) != overflowed_places_.end();
                cm.overflow = buf_ovf || tx_ovf || (!ch.drop_on_full && cm.max_occupancy > ch.buffer_size);

                if (cm.overflow)
                {
                    if (!pre_horizon_lb_valid_)
                    {
                        // Over-approximated graph (UpperBound/Extrapolation/Symmetry/inclusion):
                        // do not certify channel overflow as Unschedulable.
                        ch_certified = false;
                    }
                    else if (report.t2_transitions == 0)
                    {
                        ch_certified = true;
                    }
                    else if (exact_wcrt_ && has_zones)
                    {
                        // Verify concrete reachability of an overflowing state or overflowing firing
                        // edge on stopwatch nets before certifying Unschedulable.
                        auto place_overflows_on_fire = [&](const std::vector<int> &m, std::size_t tid, PlaceId pid) {
                            if (!pid.is_valid() || pid.index() >= m.size())
                            {
                                return false;
                            }
                            const auto &pl = net_.place(pid);
                            if (pl.saturate)
                            {
                                return false;
                            }
                            const int post_w = net_.post_weight(TransitionId{tid}, pid);
                            if (post_w <= 0)
                            {
                                return false;
                            }
                            const int pre_w = net_.pre_weight(pid, TransitionId{tid});
                            return (m[pid.index()] - pre_w + post_w) > pl.capacity;
                        };

                        constexpr std::size_t kMaxChannelCandidates = 16;
                        std::size_t checked = 0;
                        bool dummy_undecided = false;
                        for (std::size_t v = 0; v < num_vertices_ && !ch_certified && checked < kMaxChannelCandidates;
                             ++v)
                        {
                            const std::vector<int> &m = discrete_of_[v]->marking;
                            const int combined =
                                (buf_idx < m.size() ? m[buf_idx] : 0) + (has_tx && tx_idx < m.size() ? m[tx_idx] : 0);
                            if (!ch.drop_on_full && combined > ch.buffer_size)
                            {
                                ++checked;
                                if (verify_concrete_reachability(v, std::nullopt, dummy_undecided))
                                {
                                    ch_certified = true;
                                    break;
                                }
                            }
                            if (buf_ovf || tx_ovf)
                            {
                                for (const Edge &e : out_edges_[v])
                                {
                                    if (e.transition_id < 0)
                                    {
                                        continue;
                                    }
                                    const std::size_t tid = static_cast<std::size_t>(e.transition_id);
                                    if (place_overflows_on_fire(m, tid, ch.buffer_place) ||
                                        (has_tx && place_overflows_on_fire(m, tid, ch.tx_place)))
                                    {
                                        ++checked;
                                        const ScgPathStep step{v, e.target, tid};
                                        if (verify_concrete_reachability(v, step, dummy_undecided))
                                        {
                                            ch_certified = true;
                                            break;
                                        }
                                        if (checked >= kMaxChannelCandidates)
                                        {
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            cm.overflow_certified = ch_certified;
            report.channels.push_back(std::move(cm));
            channel_overflow_certified_.push_back(ch_certified);
        }
    }

    if (graph_truncated_)
    {
        // Only certify an early-stopped deadlock sink on a lower-bound-valid graph after
        // confirming concrete reachability (preventing spurious stopwatch/merged sinks).
        if (wcrt_lb_valid_ && certified_deadlock_vertex_.has_value() &&
            *certified_deadlock_vertex_ < graph_.num_vertices())
        {
            const std::size_t sid = graph_.compact_vertex(*certified_deadlock_vertex_).id;
            if (sid < num_vertices_ && out_edges_[sid].empty())
            {
                bool sink_undecided = false;
                if (verify_concrete_reachability(sid, std::nullopt, sink_undecided))
                {
                    report.deadlock_states.push_back(sid);
                }
            }
        }
        return;
    }
    if (!report.deadlock_analysis_certified)
    {
        return;
    }

    // Pure petri::Net sink semantics (`tasks_.empty()`):
    // - Places with NO outgoing transitions (`!place_has_outgoing[p]`) are legitimate
    //   final/sink places (e.g., `done`); tokens resting there do not signify deadlock.
    // - Only tokens remaining in places that have outgoing transitions (`place_has_outgoing[p]`)
    //   indicate unfinished work at a deadlocked sink marking.
    // - Note: without a `LoweringTrace`, idle shared resource places (whose tokens returned to
    //   initial resource capacity) cannot always be distinguished structurally from stuck work
    //   places with outgoing transitions.
    std::vector<char> place_has_outgoing;
    if (tasks_.empty())
    {
        place_has_outgoing.assign(net_.num_places(), 0);
        for (std::size_t t = 0; t < net_.num_transitions(); ++t)
        {
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < place_has_outgoing.size())
                {
                    place_has_outgoing[arc.place.index()] = 1;
                }
            }
        }
    }

    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        if (!out_edges_[v].empty())
        {
            continue;
        }
        bool work_remaining = false;
        if (tasks_.empty())
        {
            const std::vector<int> &m = discrete_of_[v]->marking;
            for (std::size_t p = 0; p < m.size() && p < place_has_outgoing.size(); ++p)
            {
                if (place_has_outgoing[p] != 0 && m[p] > 0)
                {
                    work_remaining = true;
                    break;
                }
            }
        }
        else
        {
            for (const TaskTopology &task : tasks_)
            {
                if (task_in_flight(task, v))
                {
                    work_remaining = true;
                    break;
                }
            }
        }
        if (!work_remaining)
        {
            continue;
        }

        bool sink_undecided = false;
        if (verify_concrete_reachability(v, std::nullopt, sink_undecided))
        {
            report.deadlock_states.push_back(v);
        }
        else if (sink_undecided)
        {
            // Concrete reachability could not be settled (LP budget/error or cyclic/truncated
            // prefix search): fail closed rather than falsely certifying deadlock freedom.
            report.deadlock_analysis_certified = false;
        }
    }
}

void MetricsAnalyzer::compute_schedulability(MetricsReport &report)
{
    bool unschedulable = !report.deadlock_states.empty();
    bool unknown = !report.deadlock_analysis_certified || report.periodic_certification;
    for (const auto &task : report.tasks)
    {
        if (task.local_deadlock || task.non_completion_certified)
        {
            unschedulable = true;
            continue;
        }
        if (task.has_deadline)
        {
            switch (task.verdict)
            {
            case DeadlineVerdict::Misses:
                unschedulable = true;
                break;
            case DeadlineVerdict::Unknown:
                unknown = true;
                break;
            case DeadlineVerdict::Meets:
                break;
            }
        }
        if (task.observed && task.has_max_response_jitter)
        {
            switch (task.jitter_verdict)
            {
            case DeadlineVerdict::Misses:
                unschedulable = true;
                break;
            case DeadlineVerdict::Unknown:
                unknown = true;
                break;
            case DeadlineVerdict::Meets:
                break;
            }
        }
        if (task.observed && (task.has_max_suspension_bound || task.suspension.has_threshold) &&
            task.suspension.evaluated)
        {
            switch (task.suspension.verdict)
            {
            case SuspensionVerdict::Violated:
                unschedulable = true;
                break;
            case SuspensionVerdict::Undecided:
                unknown = true;
                break;
            case SuspensionVerdict::Safe:
                break;
            }
        }
    }
    for (const auto &chain : report.chains)
    {
        if (!chain.observed)
        {
            continue;
        }
        if (chain.non_completion_certified)
        {
            unschedulable = true;
            continue;
        }
        if (!chain.has_deadline)
        {
            continue;
        }
        switch (chain.verdict)
        {
        case DeadlineVerdict::Misses:
            unschedulable = true;
            break;
        case DeadlineVerdict::Unknown:
            unknown = true;
            break;
        case DeadlineVerdict::Meets:
            break;
        }
    }
    for (std::size_t ci = 0; ci < report.channels.size(); ++ci)
    {
        if (!report.channels[ci].overflow)
        {
            continue;
        }
        const bool certified = report.channels[ci].overflow_certified;
        if (certified)
        {
            unschedulable = true;
        }
        else
        {
            unknown = true;
        }
    }
    report.schedulability = unschedulable ? Schedulability::Unschedulable
                                          : (unknown ? Schedulability::Unknown : Schedulability::Schedulable);
    report.schedulable = report.schedulability == Schedulability::Schedulable;
}

/// Computes per-lock hold and contention metrics over the symbolic SCG.
/// - `worst_hold` runs Tarjan SCC positive-cycle detection + SCC-contracted DAG
///   longest-path DP over the held subgraph (`avail < held_baseline`), summing edge
///   `dwell_max` across consecutive held states (split CS / preemptions while held).
/// - `total_wait` runs the same longest-path DP over the lock-specific contended
///   subgraph (`avail == 0` with at least one task at a `lock_name` request/spin-wait
///   place from `TaskTrace::lock_spans`), making wait bounds invariant to zone splitting.
/// - `total_hold` reports the graph-wide sum of per-state max dwells across held states
///   (clamped `>= worst_hold` and `infinite` if `worst_hold.infinite`).
/// - Note: for counting semaphores (`held_baseline > 1`), overlapping holders keep
///   `avail < held_baseline` across handoffs, yielding a sound upper bound on contiguous
///   non-idle occupancy duration.
void MetricsAnalyzer::compute_locks(MetricsReport &report)
{
    if (trace_ == nullptr)
    {
        return;
    }

    // Longest contiguous duration spent in `in_sub` before exiting (or `inf` on a
    // positive-weight internal cycle or deadlock sink inside `in_sub`).
    auto longest_subgraph_duration = [&](const std::vector<char> &in_sub) -> TimeValue {
        TimeValue best;
        bool any_vertex = false;
        std::vector<std::vector<std::size_t>> sub_adj(num_vertices_);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (!in_sub[v])
            {
                continue;
            }
            any_vertex = true;
            if (out_edges_[v].empty())
            {
                // Deadlock sink while inside the subgraph: duration is unbounded.
                return TimeValue{0, true};
            }
            for (const Edge &e : out_edges_[v])
            {
                if (e.target < num_vertices_ && in_sub[e.target])
                {
                    sub_adj[v].push_back(e.target);
                }
            }
        }
        if (!any_vertex)
        {
            return best;
        }

        const std::vector<long long> comp = tarjan_components(sub_adj, in_sub);
        long long num_comp = 0;
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (comp[v] >= 0)
            {
                num_comp = std::max(num_comp, comp[v] + 1);
            }
        }
        const std::size_t ncomp = static_cast<std::size_t>(num_comp);
        std::vector<std::vector<std::size_t>> comp_nodes(ncomp);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (comp[v] >= 0)
            {
                comp_nodes[static_cast<std::size_t>(comp[v])].push_back(v);
            }
        }

        // Tarjan emits components in reverse topological order (inter-SCC edges go to lower IDs).
        std::vector<TimeValue> dp(ncomp);
        for (std::size_t c = 0; c < ncomp; ++c)
        {
            TimeValue cur;
            for (const std::size_t v : comp_nodes[c])
            {
                for (const Edge &e : out_edges_[v])
                {
                    if (e.target < num_vertices_ && in_sub[e.target])
                    {
                        const std::size_t c_next = static_cast<std::size_t>(comp[e.target]);
                        if (c_next == c)
                        {
                            if (is_inf(e.dwell_max) || e.dwell_max > 0)
                            {
                                return TimeValue{0, true};
                            }
                            continue;
                        }
                        TimeValue cand;
                        if (is_inf(e.dwell_max) || dp[c_next].infinite)
                        {
                            cand.infinite = true;
                        }
                        else
                        {
                            cand.value = static_cast<long long>(e.dwell_max) + dp[c_next].value;
                        }
                        cur = time_max(cur, cand);
                    }
                    else
                    {
                        TimeValue cand;
                        if (is_inf(e.dwell_max))
                        {
                            cand.infinite = true;
                        }
                        else
                        {
                            cand.value = e.dwell_max;
                        }
                        cur = time_max(cur, cand);
                    }
                }
            }
            dp[c] = cur;
            best = time_max(best, cur);
            if (best.infinite)
            {
                return best;
            }
        }
        return best;
    };

    for (const auto &[lock_name, lock_place] : trace_->lock_places)
    {
        if (!lock_place.is_valid())
        {
            continue;
        }
        LockMetrics lm;
        lm.name = lock_name;

        // Collect request/spin-wait places strictly scoped to `lock_name` from `TaskTrace::lock_spans`.
        std::vector<std::size_t> lock_req_places;
        std::vector<const TaskTopology *> legacy_tasks_without_span;
        for (std::size_t ti = 0; ti < trace_->tasks.size() && ti < tasks_.size(); ++ti)
        {
            const lower::TaskTrace &src = trace_->tasks[ti];
            if (std::find(src.locks.begin(), src.locks.end(), lock_name) == src.locks.end())
            {
                continue;
            }
            bool found_span_for_lock = false;
            for (const lower::LockSpanTrace &span : src.lock_spans)
            {
                if (span.lock_name != lock_name)
                {
                    continue;
                }
                found_span_for_lock = true;
                for (const PlaceId rp : span.request_places)
                {
                    if (rp.is_valid())
                    {
                        lock_req_places.push_back(rp.index());
                    }
                }
            }
            if (!found_span_for_lock)
            {
                legacy_tasks_without_span.push_back(&tasks_[ti]);
            }
        }
        std::sort(lock_req_places.begin(), lock_req_places.end());
        lock_req_places.erase(std::unique(lock_req_places.begin(), lock_req_places.end()), lock_req_places.end());

        long long total_hold = 0;
        bool hold_inf = false;
        const int init_tok = lock_place.index() < net_.initial_marking().size()
                                 ? net_.initial_marking()[lock_place.index()]
                                 : net_.place(lock_place).capacity;
        const int held_baseline = std::max(1, init_tok);

        std::vector<char> held_mask(num_vertices_, 0);
        std::vector<char> cont_mask(num_vertices_, 0);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            const auto &m = discrete_of_[v]->marking;
            if (lock_place.index() >= m.size())
            {
                continue;
            }
            const int avail = m[lock_place.index()];
            if (avail >= held_baseline)
            {
                continue;
            }
            held_mask[v] = 1;

            int state_dwell = 0;
            for (const Edge &e : out_edges_[v])
            {
                if (is_inf(e.dwell_max))
                {
                    state_dwell = kInfTime;
                    break;
                }
                state_dwell = std::max(state_dwell, e.dwell_max);
            }
            if (is_inf(state_dwell) || out_edges_[v].empty())
            {
                hold_inf = true;
            }
            else
            {
                total_hold += state_dwell;
            }

            if (avail == 0)
            {
                bool contended = false;
                for (const std::size_t rp : lock_req_places)
                {
                    if (rp < m.size() && m[rp] > 0)
                    {
                        contended = true;
                        break;
                    }
                }
                if (!contended)
                {
                    for (const TaskTopology *task : legacy_tasks_without_span)
                    {
                        if (task_in_flight(*task, v) && !task_active(*task, v))
                        {
                            contended = true;
                            break;
                        }
                    }
                }
                if (contended)
                {
                    cont_mask[v] = 1;
                }
            }
        }

        lm.worst_hold = longest_subgraph_duration(held_mask);
        lm.total_wait = longest_subgraph_duration(cont_mask);
        lm.total_hold.infinite = hold_inf || lm.worst_hold.infinite;
        lm.total_hold.value =
            lm.total_hold.infinite ? 0 : std::max(total_hold, lm.worst_hold.value);
        report.locks.push_back(std::move(lm));
    }
    std::sort(report.locks.begin(), report.locks.end(),
              [](const LockMetrics &a, const LockMetrics &b) { return a.name < b.name; });
}

void MetricsAnalyzer::compute_utilisation(MetricsReport &report)
{
    long long hyper = 0;
    for (const TaskTopology &task : tasks_)
    {
        if (task.period > 0)
        {
            hyper = (hyper == 0) ? task.period : lcm_ll(hyper, task.period);
        }
    }
    report.hyperperiod = hyper;
    for (auto &tm : report.tasks)
    {
        if (tm.period > 0 && hyper > 0)
        {
            tm.jobs_per_hyperperiod = static_cast<int>(hyper / tm.period);
        }
    }

    std::set<int> cores;
    for (const TaskTopology &task : tasks_)
    {
        if (task.core >= 0)
        {
            cores.insert(task.core);
        }
    }

    const auto populate_core_meta = [&](CoreMetrics &cm, int core) {
        cm.core = core;
        cm.capacity = std::max(1, net_.parallelism_of_core(core));
        if (trace_ != nullptr)
        {
            cm.policy = tdg::to_string(trace_->policy_for_core(core));
            if (const lower::CoreTraceInfo *ci = trace_->core_info(core))
            {
                cm.core_type = ci->type;
                cm.speed = ci->speed;
                cm.capacity = ci->capacity;
                cm.policy = tdg::to_string(ci->policy);
            }
        }
    };

    const auto is_sporadic_task = [&](const TaskTopology &task) {
        return task.periodic_transition.has_value() && *task.periodic_transition < net_.num_transitions() &&
               is_inf(net_.transition(TransitionId{*task.periodic_transition}).time_interval.effective_latest());
    };

    if (!report.deadlock_analysis_certified)
    {
        report.has_steady_cycle = false;
        report.recurrent_scc_size = 0;
        for (int core : cores)
        {
            CoreMetrics cm;
            populate_core_meta(cm, core);
            double umin = 0.0;
            double umax = 0.0;
            for (const TaskTopology &task : tasks_)
            {
                if (task.core != core || task.period <= 0)
                {
                    continue;
                }
                // Sporadic tasks have unbounded maximum inter-arrival time (latest == inf),
                // so their minimum utilization is 0 rather than bcet / period.
                if (!is_sporadic_task(task))
                {
                    umin += static_cast<double>(task.bcet) / task.period;
                }
                umax += static_cast<double>(task.wcet) / task.period;
            }
            cm.util_min = umin;
            cm.util_max = umax;
            report.cores.push_back(std::move(cm));
        }
        std::sort(report.cores.begin(), report.cores.end(),
                  [](const CoreMetrics &a, const CoreMetrics &b) { return a.core < b.core; });
        return;
    }

    std::vector<std::vector<std::size_t>> adjacency(num_vertices_);
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        adjacency[v].reserve(out_edges_[v].size());
        for (const Edge &e : out_edges_[v])
        {
            adjacency[v].push_back(e.target);
        }
    }
    const std::vector<char> all_vertices(num_vertices_, 1);
    const std::vector<long long> scc_id = tarjan_components(adjacency, all_vertices);
    long long scc_count = 0;
    for (long long component : scc_id)
    {
        scc_count = std::max(scc_count, component + 1);
    }

    std::vector<std::size_t> scc_size(static_cast<std::size_t>(scc_count), 0);
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        scc_size[static_cast<std::size_t>(scc_id[v])]++;
    }
    std::vector<char> has_self(static_cast<std::size_t>(scc_count), 0);
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        for (const Edge &e : out_edges_[v])
        {
            if (scc_id[e.target] == scc_id[v])
            {
                has_self[static_cast<std::size_t>(scc_id[v])] = 1;
            }
        }
    }
    long long best_scc = -1;
    for (long long c = 0; c < scc_count; ++c)
    {
        const std::size_t cid = static_cast<std::size_t>(c);
        const bool recurrent = scc_size[cid] > 1 || has_self[cid] != 0;
        if (!recurrent)
        {
            continue;
        }
        if (best_scc < 0 || scc_size[cid] > scc_size[static_cast<std::size_t>(best_scc)])
        {
            best_scc = c;
        }
    }
    report.has_steady_cycle = best_scc >= 0;
    report.recurrent_scc_size = best_scc >= 0 ? scc_size[static_cast<std::size_t>(best_scc)] : 0;

    std::vector<std::size_t> region;
    for (std::size_t v = 0; v < num_vertices_; ++v)
    {
        if (best_scc < 0 || scc_id[v] == best_scc)
        {
            region.push_back(v);
        }
    }

    for (int core : cores)
    {
        CoreMetrics cm;
        populate_core_meta(cm, core);
        double umin = 0.0;
        double umax = 0.0;
        for (const TaskTopology &task : tasks_)
        {
            if (task.core != core || task.period <= 0)
            {
                continue;
            }
            if (!is_sporadic_task(task))
            {
                umin += static_cast<double>(task.bcet) / task.period;
            }
            umax += static_cast<double>(task.wcet) / task.period;
        }
        cm.util_min = umin;
        cm.util_max = umax;

        double busy = 0.0;
        double total = 0.0;
        for (std::size_t v : region)
        {
            const bool busy_here = core_busy(core, v);
            for (const Edge &e : out_edges_[v])
            {
                const double mid =
                    is_inf(e.dwell_max) ? static_cast<double>(e.dwell_min) : 0.5 * (e.dwell_min + e.dwell_max);
                total += mid;
                if (busy_here)
                {
                    busy += mid;
                }
            }
        }
        cm.graph_busy_fraction = total > 0.0 ? busy / total : 0.0;
        report.cores.push_back(std::move(cm));
    }
    std::sort(report.cores.begin(), report.cores.end(),
              [](const CoreMetrics &a, const CoreMetrics &b) { return a.core < b.core; });
}

void MetricsAnalyzer::apply_symmetry_groups(MetricsReport &report)
{
    if (symmetry_task_groups_.empty())
    {
        return;
    }
    std::unordered_map<std::string, std::size_t> task_index;
    for (std::size_t i = 0; i < report.tasks.size(); ++i)
    {
        task_index[report.tasks[i].name] = i;
    }

    for (const std::vector<std::string> &group : symmetry_task_groups_)
    {
        std::vector<std::size_t> members;
        for (const std::string &name : group)
        {
            const auto it = task_index.find(name);
            if (it != task_index.end())
            {
                members.push_back(it->second);
            }
        }
        if (members.size() < 2)
        {
            continue;
        }

        bool any_observed = false;
        bool any_local_deadlock = false;
        bool any_non_completion = false;
        bool any_jitter_miss = false;
        bool any_comp_lb = false;
        bool all_comp_ub = true;
        bool all_wcrt_exact = true;
        bool all_bcrt_lb_complete = true;
        bool any_bcrt_verified = false;
        long long pooled_verified_bcrt_ub = std::numeric_limits<long long>::max();
        int max_activations = 0;
        int max_in_flight = 0;
        int max_preemptions = 0;
        std::size_t max_scc = 0;
        TimeValue pooled_wcrt;
        TimeValue pooled_wcrt_lb;
        TimeValue pooled_comp_lb;
        TimeValue pooled_comp_ub;
        TimeValue pooled_bcrt;
        bool has_pooled_bcrt = false;
        TimeValue pooled_interference;
        TimeValue pooled_blocking;
        TimeValue pooled_initial_wait;
        TimeValue pooled_spin_wait;
        std::vector<WitnessStep> pooled_trace;
        std::optional<NonCompletionCertificate> pooled_cert;
        std::string pooled_evidence;
        std::string pooled_reason;
        for (std::size_t member : members)
        {
            const TaskMetrics &task = report.tasks[member];
            any_observed = any_observed || task.observed;
            any_local_deadlock = any_local_deadlock || task.local_deadlock;
            any_non_completion = any_non_completion || task.non_completion_certified;
            any_jitter_miss = any_jitter_miss || (task.has_max_response_jitter && task.jitter_violated);
            if (!pooled_cert && task.non_completion_certificate)
            {
                pooled_cert = task.non_completion_certificate;
            }
            max_activations = std::max(max_activations, task.activations);
            max_in_flight = std::max(max_in_flight, task.max_in_flight);
            max_preemptions = (max_preemptions < 0 || task.max_preemptions < 0)
                                  ? -1
                                  : std::max(max_preemptions, task.max_preemptions);
            max_scc = std::max(max_scc, task.local_deadlock_scc_size);
            if (!task.observed)
            {
                continue;
            }
            pooled_wcrt = time_max(pooled_wcrt, task.wcrt);
            pooled_wcrt_lb = time_max(pooled_wcrt_lb, task.wcrt_lb);
            if (task.has_completed_wcrt_lb)
            {
                any_comp_lb = true;
                pooled_comp_lb = time_max(pooled_comp_lb, task.completed_wcrt_lb);
            }
            if (task.has_completed_wcrt_ub)
            {
                pooled_comp_ub = time_max(pooled_comp_ub, task.completed_wcrt_ub);
            }
            else
            {
                all_comp_ub = false;
            }
            all_wcrt_exact = all_wcrt_exact && task.wcrt_exact;
            const auto it_bcrt_lb = task_bcrt_lb_complete_.find(task.name);
            if (it_bcrt_lb == task_bcrt_lb_complete_.end() || !it_bcrt_lb->second)
            {
                all_bcrt_lb_complete = false;
            }
            const auto it_bcrt_v = task_bcrt_verified_.find(task.name);
            if (it_bcrt_v != task_bcrt_verified_.end() && it_bcrt_v->second)
            {
                const auto it_bcrt_ub = task_verified_bcrt_ub_.find(task.name);
                if (it_bcrt_ub != task_verified_bcrt_ub_.end())
                {
                    any_bcrt_verified = true;
                    pooled_verified_bcrt_ub = std::min(pooled_verified_bcrt_ub, it_bcrt_ub->second);
                }
            }
            if (pooled_evidence.empty() && !task.wcrt_evidence.empty())
            {
                pooled_evidence = task.wcrt_evidence;
            }
            if (pooled_reason.empty() && !task.undecided_reason.empty())
            {
                pooled_reason = task.undecided_reason;
            }
            if (!has_pooled_bcrt)
            {
                pooled_bcrt = task.bcrt;
                has_pooled_bcrt = true;
            }
            else
            {
                pooled_bcrt = time_min(pooled_bcrt, task.bcrt);
            }
            pooled_interference = time_max(pooled_interference, task.worst_interference);
            pooled_blocking = time_max(pooled_blocking, task.worst_blocking);
            pooled_initial_wait = time_max(pooled_initial_wait, task.worst_initial_wait);
            pooled_spin_wait = time_max(pooled_spin_wait, task.worst_spin_wait);
            if (pooled_trace.empty() && !task.worst_case_trace.empty())
            {
                pooled_trace = task.worst_case_trace;
            }
        }

        // Pool suspension metrics across symmetric orbit twins (Violated > Undecided > Safe).
        bool any_susp_eval = false;
        SuspensionMetrics pooled_susp;
        bool any_susp_violated = false;
        bool any_susp_undecided = false;
        for (std::size_t member : members)
        {
            const SuspensionMetrics &sm = report.tasks[member].suspension;
            if (!sm.evaluated)
            {
                continue;
            }
            if (!any_susp_eval)
            {
                pooled_susp = sm;
                any_susp_eval = true;
            }
            else
            {
                if (sm.has_threshold)
                {
                    pooled_susp.threshold =
                        pooled_susp.has_threshold ? std::min(pooled_susp.threshold, sm.threshold) : sm.threshold;
                    pooled_susp.has_threshold = true;
                }
                pooled_susp.max_continuous_ub_infinite =
                    pooled_susp.max_continuous_ub_infinite || sm.max_continuous_ub_infinite;
                if (sm.has_max_continuous_ub)
                {
                    pooled_susp.max_continuous_ub = pooled_susp.has_max_continuous_ub
                                                        ? std::max(pooled_susp.max_continuous_ub, sm.max_continuous_ub)
                                                        : sm.max_continuous_ub;
                    pooled_susp.has_max_continuous_ub = true;
                }
                if (sm.has_max_continuous_lb)
                {
                    pooled_susp.max_continuous_lb = pooled_susp.has_max_continuous_lb
                                                        ? std::max(pooled_susp.max_continuous_lb, sm.max_continuous_lb)
                                                        : sm.max_continuous_lb;
                    pooled_susp.has_max_continuous_lb = true;
                }
                pooled_susp.ongoing_violation_found = pooled_susp.ongoing_violation_found || sm.ongoing_violation_found;
                pooled_susp.permanent_suspension_certified =
                    pooled_susp.permanent_suspension_certified || sm.permanent_suspension_certified;
                pooled_susp.prefix_verified = pooled_susp.prefix_verified && sm.prefix_verified;
                if (!pooled_susp.witness.has_value() && sm.witness.has_value())
                {
                    pooled_susp.witness = sm.witness;
                }
            }
            if (sm.verdict == SuspensionVerdict::Violated)
            {
                any_susp_violated = true;
                if (sm.witness.has_value())
                {
                    pooled_susp.witness = sm.witness;
                }
            }
            else if (sm.verdict == SuspensionVerdict::Undecided)
            {
                any_susp_undecided = true;
            }
        }
        if (any_susp_eval)
        {
            pooled_susp.verdict = any_susp_violated
                                      ? SuspensionVerdict::Violated
                                      : (any_susp_undecided ? SuspensionVerdict::Undecided : SuspensionVerdict::Safe);
        }

        for (std::size_t member : members)
        {
            TaskMetrics &task = report.tasks[member];
            task.observed = any_observed;
            task.activations = max_activations;
            task.max_in_flight = max_in_flight;
            task.max_preemptions = max_preemptions;
            task.local_deadlock = any_local_deadlock;
            task.local_deadlock_scc_size = max_scc;
            if (any_susp_eval)
            {
                task.suspension = pooled_susp;
            }

            if (!any_observed)
            {
                continue;
            }
            task.wcrt = pooled_wcrt;
            task.wcrt_lb = pooled_wcrt_lb;
            task.has_completed_wcrt_lb = any_comp_lb;
            task.completed_wcrt_lb = pooled_comp_lb;
            task.has_completed_wcrt_ub = all_comp_ub && !any_non_completion;
            task.completed_wcrt_ub = task.has_completed_wcrt_ub ? pooled_comp_ub : TimeValue{0, true};
            task.non_completion_certified = any_non_completion;
            task.non_completion_certificate = pooled_cert;
            task.bcrt = pooled_bcrt;
            task.worst_interference = pooled_interference;
            task.worst_blocking = pooled_blocking;
            task.worst_initial_wait = pooled_initial_wait;
            task.worst_spin_wait = pooled_spin_wait;
            if (task.worst_case_trace.empty() && !pooled_trace.empty())
            {
                task.worst_case_trace = pooled_trace;
            }
            task.wcrt_interval_tight = wcrt_lb_valid_ && is_time_equal(pooled_wcrt, pooled_wcrt_lb);
            task.wcrt_exact = all_wcrt_exact && task.wcrt_interval_tight;
            if (any_non_completion)
            {
                task.wcrt_evidence = "non_completion_certificate";
                task.undecided_reason.clear();
            }
            else if (task.wcrt_exact)
            {
                task.wcrt_evidence = pooled_evidence.empty() ? "exact_lp" : pooled_evidence;
                task.undecided_reason.clear();
            }
            else
            {
                task.wcrt_evidence = pooled_evidence.empty() ? "undecided" : pooled_evidence;
                if (!pooled_reason.empty())
                {
                    task.undecided_reason = pooled_reason;
                }
            }
            task.jitter.infinite = pooled_wcrt.infinite;
            if (!pooled_wcrt.infinite && !pooled_bcrt.infinite)
            {
                task.jitter.value = std::max<long long>(0, pooled_wcrt.value - pooled_bcrt.value);
            }
            if (task.has_max_response_jitter)
            {
                if (any_jitter_miss || any_non_completion || (wcrt_lb_valid_ && pooled_wcrt_lb.infinite))
                {
                    task.jitter_verdict = DeadlineVerdict::Misses;
                }
                else if (wcrt_lb_valid_ && any_bcrt_verified && !pooled_wcrt_lb.infinite &&
                         std::max<long long>(0, pooled_wcrt_lb.value - pooled_verified_bcrt_ub) >
                             task.max_response_jitter)
                {
                    task.jitter_verdict = DeadlineVerdict::Misses;
                }
                else if (graph_complete() && task.has_completed_wcrt_ub && all_bcrt_lb_complete &&
                         !pooled_wcrt.infinite && !pooled_bcrt.infinite &&
                         std::max<long long>(0, pooled_wcrt.value - pooled_bcrt.value) <= task.max_response_jitter)
                {
                    task.jitter_verdict = DeadlineVerdict::Meets;
                }
                else
                {
                    task.jitter_verdict = DeadlineVerdict::Unknown;
                }
                task.jitter_violated = (task.jitter_verdict == DeadlineVerdict::Misses);
            }
            if (task.has_deadline)
            {
                task.verdict = deadline_verdict_from_bounds(task, graph_complete(), wcrt_lb_valid_, any_non_completion,
                                                            task.has_completed_wcrt_ub);
                task.deadline_missed = task.verdict == DeadlineVerdict::Misses;
                task.slack.infinite = pooled_wcrt.infinite;
                if (!pooled_wcrt.infinite)
                {
                    task.slack.value = static_cast<long long>(task.deadline) - pooled_wcrt.value;
                }
            }
        }
    }
}

MetricsReport MetricsAnalyzer::analyze()
{
    MetricsReport report;
    channel_overflow_certified_.clear();
    task_bcrt_lb_complete_.clear();
    task_bcrt_verified_.clear();
    task_verified_bcrt_ub_.clear();

    report.periodic_certification = periodic_certification_;
    report.wcrt_lb_valid = wcrt_lb_valid_;
    report.horizon = horizon_;
    report.truncated = graph_truncated_;
    const bool horizon_truncated = horizon_.enabled && horizon_.truncated;
    // Deadlock certification requires a complete, exact SCG (never certify deadlocks on
    // UpperBound / Extrapolation / MaxLowerBound / Intersection / Symmetry over-approximations).
    report.deadlock_analysis_certified = !graph_truncated_ && !horizon_truncated && exact_;
    report.exact = report.deadlock_analysis_certified;
    if (horizon_truncated)
    {
        report.wcrt_lb_valid = false;
    }
    const bool saved_exact = exact_;
    const bool saved_wcrt_lb_valid = wcrt_lb_valid_;
    pre_horizon_lb_valid_ = saved_wcrt_lb_valid;
    exact_ = report.exact;
    wcrt_lb_valid_ = report.wcrt_lb_valid;
    report.states = num_vertices_;
    std::size_t edge_count = 0;
    for (const auto &edges : out_edges_)
    {
        edge_count += edges.size();
    }
    report.transitions = edge_count;
    std::size_t peak_dim = 0;
    for (std::size_t v = 0; v < graph_.num_vertices(); ++v)
    {
        peak_dim = std::max(peak_dim, graph_.zone_dim(static_cast<engine::SCVertex>(v)));
    }
    report.peak_clock_dim = peak_dim;
    report.net_places = net_.num_places();
    report.net_transitions = net_.num_transitions();
    std::size_t t1_count = 0;
    std::size_t t2_count = 0;
    for (std::size_t t = 0; t < net_.num_transitions(); ++t)
    {
        if (net_.transition(TransitionId{t}).suspendable)
        {
            ++t2_count;
        }
        else
        {
            ++t1_count;
        }
    }
    report.t1_transitions = t1_count;
    report.t2_transitions = t2_count;
    report.uniform_2t_clock_slots = 2 * net_.num_transitions();
    report.formal_clock_slots = t1_count + 2 * t2_count;
    report.max_active_clocks = peak_dim > 0 ? peak_dim - 1 : 0;
    report.scg_table_bytes = graph_.memory_bytes();
    report.peak_memory_kb = get_peak_memory_usage_kb();

    compute_structural(report);
    compute_task_timing(report);
    if (exact_ && !graph_truncated_ && !horizon_truncated && (wcrt_lb_valid_ || periodic_certification_))
    {
        compute_local_deadlocks(report);
    }
    report.time_unit = trace_ != nullptr ? trace_->time_unit : std::string{};
    const auto susp_start = std::chrono::steady_clock::now();
    compute_suspension_metrics(report);
    const bool any_susp_eval = std::any_of(report.tasks.begin(), report.tasks.end(),
                                           [](const TaskMetrics &tm) { return tm.suspension.evaluated; });
    if (check_max_suspension_ || any_susp_eval)
    {
        report.path_lp_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - susp_start).count();
    }
    apply_symmetry_groups(report);
    compute_chain_timing(report);
    if (periodic_certification_)
    {
        for (auto &task : report.tasks)
        {
            if (!task.has_deadline || !task.observed)
            {
                continue;
            }
            const bool finite_miss =
                report.wcrt_lb_valid && !task.wcrt_lb.infinite && task.wcrt_lb.value > task.deadline;
            if (task.periodic_certificate || task.non_completion_certified)
            {
                task.verdict = DeadlineVerdict::Misses;
            }
            else if (task.wcrt.infinite && !finite_miss)
            {
                task.verdict = DeadlineVerdict::Unknown;
            }
            task.deadline_missed = task.verdict == DeadlineVerdict::Misses;
        }
    }
    compute_schedulability(report);
    report.wcrt_exact = true;
    for (const auto &task : report.tasks)
    {
        if (task.observed && !task.wcrt_exact)
        {
            report.wcrt_exact = false;
            break;
        }
    }
    if (report.wcrt_exact)
    {
        for (const auto &chain : report.chains)
        {
            if (chain.observed && !chain.wcrt_exact)
            {
                report.wcrt_exact = false;
                break;
            }
        }
    }
    compute_locks(report);
    compute_utilisation(report);
    exact_ = saved_exact;
    wcrt_lb_valid_ = saved_wcrt_lb_valid;
    return report;
}

} // namespace ptpn::verify
