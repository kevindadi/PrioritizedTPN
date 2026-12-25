#include "verify/metrics.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <set>
#include <unordered_map>
#include <utility>

#include "common/platform.h"
#include "passes/probes.h"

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

void MetricsAnalyzer::flatten_graph()
{
    num_vertices_ = graph_.num_vertices();
    out_edges_.assign(num_vertices_, {});
    discrete_of_.assign(num_vertices_, nullptr);
    scvertex_of_.assign(num_vertices_, 0);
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
            if (!span.is_spin)
            {
                for (const PlaceId rp : span.request_places)
                {
                    if (rp.is_valid())
                    {
                        topo.lock_request_places.push_back(rp.index());
                    }
                }
                continue;
            }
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

int MetricsAnalyzer::count_task_in_flight(const TaskTopology &task, std::size_t v) const
{
    const std::vector<int> &m = discrete_of_[v]->marking;
    if (task.entry_places.size() > 1)
    {
        int entry_jobs = 0;
        for (std::size_t ep : task.entry_places)
        {
            if (ep < m.size())
            {
                entry_jobs = std::max(entry_jobs, m[ep]);
            }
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
        if (t < transition_is_exec_.size() && transition_is_exec_[t] && net_.transition(TransitionId{t}).core == core)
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
    bool higher_on_core = false;
    for (std::size_t t : discrete_of_[v]->priority_enabled)
    {
        if (t >= transition_is_exec_.size() || !transition_is_exec_[t])
        {
            continue;
        }
        const auto &tr = net_.transition(TransitionId{t});
        if (tr.core != task.core)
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
        const int owner_prio = (owner >= 0 && static_cast<std::size_t>(owner) < tasks_.size())
                                   ? (owner_is_isr ? tasks_[static_cast<std::size_t>(owner)].irq_priority
                                                   : tasks_[static_cast<std::size_t>(owner)].priority)
                                   : tr.priority;
        const int self_prio = task.is_isr ? task.irq_priority : task.priority;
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
        const std::vector<int> &m = discrete_of_[v]->marking;
        for (std::size_t lp : task.lock_places)
        {
            if (lp < m.size() && m[lp] == 0)
            {
                return true;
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
            if (ch.buffer_place.is_valid() && ch.buffer_place.index() < report.max_tokens_per_place.size())
            {
                const std::size_t buf_idx = ch.buffer_place.index();
                const bool has_tx = ch.tx_place.is_valid() && ch.tx_place.index() < report.max_tokens_per_place.size();
                int max_occ = report.max_tokens_per_place[buf_idx];
                if (has_tx)
                {
                    const std::size_t tx_idx = ch.tx_place.index();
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
            }
            report.channels.push_back(std::move(cm));
        }
    }

    if (graph_truncated_)
    {
        if (certified_deadlock_vertex_.has_value() && *certified_deadlock_vertex_ < graph_.num_vertices())
        {
            const std::size_t sid = graph_.compact_vertex(*certified_deadlock_vertex_).id;
            if (sid < num_vertices_ && out_edges_[sid].empty())
            {
                report.deadlock_states.push_back(sid);
            }
        }
        return;
    }
    if (!report.deadlock_analysis_certified)
    {
        return;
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
            // Pure petri::Net fallback: any sink vertex is an unmarked/non-terminating sink
            // unless no places hold tokens. For pure nets without tasks, any deadlocked
            // marking (no enabled transition) is recorded iff tokens remain.
            for (int tokens : discrete_of_[v]->marking)
            {
                if (tokens > 0)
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
        if (work_remaining)
        {
            report.deadlock_states.push_back(v);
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
        if (task.observed && task.has_max_suspension_bound && task.suspension.evaluated)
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
    for (const auto &ch : report.channels)
    {
        if (ch.overflow)
        {
            unschedulable = true;
        }
    }
    report.schedulability = unschedulable ? Schedulability::Unschedulable
                                          : (unknown ? Schedulability::Unknown : Schedulability::Schedulable);
    report.schedulable = report.schedulability == Schedulability::Schedulable;
}

void MetricsAnalyzer::compute_locks(MetricsReport &report)
{
    if (trace_ == nullptr)
    {
        return;
    }
    for (const auto &[lock_name, lock_place] : trace_->lock_places)
    {
        if (!lock_place.is_valid())
        {
            continue;
        }
        LockMetrics lm;
        lm.name = lock_name;
        long long total_hold = 0;
        long long total_wait = 0;
        bool hold_inf = false;
        bool wait_inf = false;

        const int init_tok = lock_place.index() < net_.initial_marking().size()
                                 ? net_.initial_marking()[lock_place.index()]
                                 : net_.place(lock_place).capacity;
        const int held_baseline = std::max(1, init_tok);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (lock_place.index() >= discrete_of_[v]->marking.size())
            {
                continue;
            }
            const int avail = discrete_of_[v]->marking[lock_place.index()];
            const bool held = avail < held_baseline;
            if (!held)
            {
                continue;
            }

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
            if (is_inf(state_dwell))
            {
                lm.worst_hold.infinite = true;
                hold_inf = true;
            }
            else
            {
                lm.worst_hold.value = std::max(lm.worst_hold.value, static_cast<long long>(state_dwell));
                total_hold += state_dwell;
            }

            bool contended = false;
            if (avail == 0)
            {
                const auto &m = discrete_of_[v]->marking;
                for (const TaskTopology &task : tasks_)
                {
                    if (std::find(task.locks.begin(), task.locks.end(), lock_name) == task.locks.end())
                    {
                        continue;
                    }
                    bool at_req = false;
                    for (const std::size_t rp : task.lock_request_places)
                    {
                        if (rp < m.size() && m[rp] > 0)
                        {
                            at_req = true;
                            break;
                        }
                    }
                    for (const std::size_t wp : task.spin_wait_places)
                    {
                        if (wp < m.size() && m[wp] > 0)
                        {
                            at_req = true;
                            break;
                        }
                    }
                    if (at_req || (task.lock_request_places.empty() && task.spin_wait_places.empty() &&
                                   task_in_flight(task, v) && !task_active(task, v)))
                    {
                        contended = true;
                        break;
                    }
                }
            }
            if (contended && !is_inf(state_dwell))
            {
                total_wait += state_dwell;
            }
            else if (contended)
            {
                wait_inf = true;
            }
        }

        lm.total_hold.infinite = hold_inf;
        lm.total_hold.value = total_hold;
        lm.total_wait.infinite = wait_inf;
        lm.total_wait.value = total_wait;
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
                umin += static_cast<double>(task.bcet) / task.period;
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
            umin += static_cast<double>(task.bcet) / task.period;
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
                else if (wcrt_lb_valid_ && !pooled_wcrt_lb.infinite && !pooled_bcrt.infinite &&
                         task.wcrt_exact &&
                         std::max<long long>(0, pooled_wcrt_lb.value - pooled_bcrt.value) > task.max_response_jitter)
                {
                    task.jitter_verdict = DeadlineVerdict::Misses;
                }
                else if (graph_complete() && task.has_completed_wcrt_ub && !pooled_wcrt.infinite &&
                         !pooled_bcrt.infinite &&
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
    report.periodic_certification = periodic_certification_;
    report.exact = exact_;
    report.wcrt_lb_valid = wcrt_lb_valid_;
    report.horizon = horizon_;
    report.truncated = graph_truncated_;
    const bool horizon_truncated = horizon_.enabled && horizon_.truncated;
    report.deadlock_analysis_certified = !graph_truncated_ && !horizon_truncated;
    report.exact = exact_ && report.deadlock_analysis_certified;
    if (horizon_truncated)
    {
        report.wcrt_lb_valid = false;
    }
    const bool saved_wcrt_lb_valid = wcrt_lb_valid_;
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
    if (report.deadlock_analysis_certified && !graph_truncated_ && (wcrt_lb_valid_ || periodic_certification_))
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
    wcrt_lb_valid_ = saved_wcrt_lb_valid;
    return report;
}

} // namespace ptpn::verify
