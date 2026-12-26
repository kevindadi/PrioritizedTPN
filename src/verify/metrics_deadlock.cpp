/// @file metrics_deadlock.cpp
/// @brief Tarjan SCC decomposition and certified local-deadlock (starvation) analysis.
///
/// Key formal invariants:
/// - Unverified DBM-graph SCCs are NEVER blindly flagged as `local_deadlock = true`
///   (`Schedulability::Unschedulable`), even when `periodic_certification_ == false`.
/// - When `periodic_certification_ == true`, candidate starvation cycles are certified
///   by exact integer point-state replay (`replay_cycle`) checking full discrete state
///   equality (`marking`, `priority_enabled`, `interrupted_running`, `recovery_pending`).
/// - When `periodic_certification_ == false`, a cyclic SCC is marked `local_deadlock = true`
///   ONLY if either (a) `metrics.non_completion_certified` was already proven by
///   `evaluate_window_lp`'s fixed-point LP + 3-unroll replay, or (b) `solve_scg_periodic_cycle_lp`
///   (which internally validates fixed-point clock equality + 3-unroll concrete replay)
///   certifies a candidate periodic cycle inside the SCC. Spurious stopwatch DBM cycles
///   (e.g., jitter-cancellation artifacts) remain `local_deadlock = false` while preserving
///   `candidate_scc_count > 0` so undecided cases fail closed to `Unknown` rather than false `Unschedulable`.

#include "verify/metrics.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "engine/explorer.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "verify/path_witness_lp.h"

namespace ptpn::verify
{

namespace
{

constexpr std::size_t kCandidateLimit = 64;
constexpr std::size_t kWordLimit = 256;
using LabelledEdges = std::vector<std::vector<std::pair<std::size_t, int>>>;
using Word = std::vector<std::pair<std::size_t, int>>;

struct Path
{
    std::size_t start = 0;
    Word steps;
};

std::optional<Path> shortest_word(const LabelledEdges &edges, const std::vector<std::size_t> &roots, std::size_t goal,
                                  const std::vector<long long> *component = nullptr)
{
    const std::size_t none = edges.size();
    std::vector<std::size_t> parent(none, none);
    std::vector<int> incoming(none);
    std::vector<std::size_t> distance(none);
    std::deque<std::size_t> queue;
    for (std::size_t root : roots)
    {
        if (root >= none || parent[root] != none)
        {
            continue;
        }
        parent[root] = root;
        queue.push_back(root);
    }
    while (!queue.empty() && parent[goal] == none)
    {
        const std::size_t source = queue.front();
        queue.pop_front();
        if (distance[source] >= kWordLimit)
        {
            continue;
        }
        for (const auto &[target, firing] : edges[source])
        {
            if (parent[target] != none || (component != nullptr && (*component)[target] != (*component)[goal]))
            {
                continue;
            }
            parent[target] = source;
            incoming[target] = firing;
            distance[target] = distance[source] + 1;
            queue.push_back(target);
        }
    }
    if (parent[goal] == none)
    {
        return std::nullopt;
    }
    Path path{goal, {}};
    while (parent[path.start] != path.start)
    {
        path.steps.emplace_back(path.start, incoming[path.start]);
        path.start = parent[path.start];
    }
    std::reverse(path.steps.begin(), path.steps.end());
    return path;
}

/// Compares a concrete replayed point state against a symbolic ZoneGraph DiscreteLayout,
/// including NMI-interrupted non-preemptive context (`interrupted_running`) and CRPD `recovery_pending`.
bool same_discrete_state(const engine::StateClass &point, const engine::DiscreteLayout &symbolic)
{
    return point.marking == symbolic.marking && point.priority_enabled == symbolic.priority_enabled &&
           point.interrupted_running == symbolic.interrupted_running &&
           point.recovery_pending == symbolic.recovery_pending;
}

/// Compares two concrete replayed point states for full discrete cycle-anchor equality.
bool same_discrete_pair(const engine::StateClass &left, const engine::StateClass &right)
{
    return left.marking == right.marking && left.priority_enabled == right.priority_enabled &&
           left.interrupted_running == right.interrupted_running && left.recovery_pending == right.recovery_pending;
}

bool replay_step(const petri::Net &net, const engine::StateClassExplorer &replay, engine::StateClass &point,
                 std::size_t transition, const engine::DiscreteLayout &expected,
                 std::vector<TaskMetrics::PeriodicStep> &trace)
{
    if (transition >= net.num_transitions() || !engine::contains(point.priority_enabled, transition) ||
        !point.has_exec_clock(transition))
    {
        return false;
    }
    const std::size_t firing_clock = static_cast<std::size_t>(point.exec_index(transition));
    const auto &interval = net.transition(TransitionId{transition}).time_interval;
    const int firing_age = point.zone.get_constraint(firing_clock, 0);
    if (firing_age < 0 || firing_age == engine::INF_TIME)
    {
        return false;
    }
    const int delay = std::max(0, interval.earliest - firing_age);
    std::vector<int> age(point.clock_vars.size(), 0);
    for (std::size_t i = 1; i < age.size(); ++i)
    {
        const engine::ClockVar &clock = point.clock_vars[i];
        const int current = point.zone.get_constraint(i, 0);
        if (clock.kind != engine::ClockKind::Execution || current < 0 || current == engine::INF_TIME ||
            point.zone.get_constraint(0, i) != -current)
        {
            return false;
        }
        const bool active = engine::contains(point.priority_enabled, clock.transition);
        const long long shifted = static_cast<long long>(current) + (active ? delay : 0);
        const int latest = net.transition(TransitionId{clock.transition}).time_interval.latest;
        if (shifted >= engine::INF_TIME || (active && shifted > latest))
        {
            return false;
        }
        age[i] = static_cast<int>(shifted);
    }
    for (std::size_t i = 0; i < age.size(); ++i)
    {
        for (std::size_t j = 0; j < age.size(); ++j)
        {
            point.zone.set_constraint(i, j, age[i] - age[j]);
        }
    }
    for (auto &successor : replay.fire_all(point, transition))
    {
        if (same_discrete_state(successor, expected))
        {
            point = std::move(successor);
            trace.push_back({transition, net.transition(TransitionId{transition}).name, delay, point.priority_enabled});
            return true;
        }
    }
    return false;
}

std::optional<TaskMetrics::PeriodicCertificate> replay_cycle(const petri::Net &net, engine::StateClassExplorer &replay,
                                                             const Path &prefix, const Word &cycle,
                                                             const std::vector<const engine::DiscreteLayout *> &states)
{
    for (engine::StateClass point : replay.compute_initial_classes())
    {
        if (!same_discrete_state(point, *states[prefix.start]))
        {
            continue;
        }
        TaskMetrics::PeriodicCertificate result;
        result.initial_active = point.priority_enabled;
        const auto execute = [&](const Word &word, auto &trace) {
            for (const auto &[target, firing] : word)
            {
                if (!replay_step(net, replay, point, static_cast<std::size_t>(firing), *states[target], trace))
                {
                    return false;
                }
            }
            return true;
        };
        if (!execute(prefix.steps, result.prefix))
        {
            continue;
        }
        const engine::StateClass anchor = point;
        if (!execute(cycle, result.cycle) || !same_discrete_pair(point, anchor) ||
            point.clock_vars != anchor.clock_vars || !(point.zone == anchor.zone))
        {
            continue;
        }
        for (const auto &step : result.cycle)
        {
            result.cycle_duration += step.delay;
        }
        if (result.cycle_duration > 0)
        {
            return result;
        }
    }
    return std::nullopt;
}

} // namespace

std::vector<long long> tarjan_components(const std::vector<std::vector<std::size_t>> &adjacency,
                                         const std::vector<char> &in_subgraph)
{
    const std::size_t n = adjacency.size();
    std::vector<long long> index(n, -1);
    std::vector<long long> lowlink(n, 0);
    std::vector<long long> component(n, -1);
    std::vector<char> on_stack(n, 0);
    std::vector<std::size_t> tarjan_stack;
    long long next_index = 0;
    long long component_count = 0;

    struct Frame
    {
        std::size_t vertex;
        std::size_t next_edge;
    };

    std::vector<Frame> call_stack;

    for (std::size_t root = 0; root < n; ++root)
    {
        if (!in_subgraph[root] || index[root] >= 0)
        {
            continue;
        }

        call_stack.push_back({root, 0});
        index[root] = lowlink[root] = next_index++;
        tarjan_stack.push_back(root);
        on_stack[root] = 1;

        while (!call_stack.empty())
        {
            Frame &frame = call_stack.back();
            const std::size_t v = frame.vertex;

            if (frame.next_edge < adjacency[v].size())
            {
                const std::size_t w = adjacency[v][frame.next_edge++];
                if (w >= n || !in_subgraph[w])
                {
                    continue;
                }
                if (index[w] < 0)
                {
                    index[w] = lowlink[w] = next_index++;
                    tarjan_stack.push_back(w);
                    on_stack[w] = 1;
                    call_stack.push_back({w, 0});
                }
                else if (on_stack[w])
                {
                    lowlink[v] = std::min(lowlink[v], index[w]);
                }
                continue;
            }

            call_stack.pop_back();
            if (!call_stack.empty())
            {
                const std::size_t parent = call_stack.back().vertex;
                lowlink[parent] = std::min(lowlink[parent], lowlink[v]);
            }
            if (lowlink[v] == index[v])
            {
                while (true)
                {
                    const std::size_t w = tarjan_stack.back();
                    tarjan_stack.pop_back();
                    on_stack[w] = 0;
                    component[w] = component_count;
                    if (w == v)
                    {
                        break;
                    }
                }
                ++component_count;
            }
        }
    }

    return component;
}

void MetricsAnalyzer::compute_local_deadlocks(MetricsReport &report)
{
    const auto scc_start = std::chrono::steady_clock::now();
    struct SccTimerGuard
    {
        std::chrono::steady_clock::time_point start;
        double &out_ms;
        ~SccTimerGuard()
        {
            out_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
    } scc_timer{scc_start, report.scc_starv_ms};

    if (trace_ == nullptr || tasks_.empty())
    {
        return;
    }

    std::unordered_set<std::size_t> all_periodic;
    for (const TaskTopology &t : tasks_)
    {
        if (t.periodic_transition.has_value())
        {
            all_periodic.insert(*t.periodic_transition);
        }
    }

    LabelledEdges prefix_edges;
    std::vector<std::size_t> initials;
    std::optional<engine::StateClassExplorer> replay;
    if (periodic_certification_)
    {
        const auto is_fixed_resume = [](tdg::SchedulePolicy p) {
            return p == tdg::SchedulePolicy::Fixed || p == tdg::SchedulePolicy::FixedResume;
        };
        const tdg::SchedulePolicy policy = trace_->policy;
        const bool all_core_policies_ok =
            is_fixed_resume(policy) &&
            std::all_of(trace_->core_policies.begin(), trace_->core_policies.end(),
                        [&](const auto &kv) { return is_fixed_resume(kv.second); });
        if (!all_core_policies_ok || all_periodic.empty() ||
            std::any_of(net_.transitions().begin(), net_.transitions().end(),
                        [](const auto &t) { return t.time_interval.left_open || t.time_interval.right_open; }))
        {
            return;
        }
        prefix_edges.resize(num_vertices_);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            for (const auto &edge : out_edges_[v])
            {
                prefix_edges[v].emplace_back(edge.target, edge.transition_id);
            }
        }
        for (auto initial : initial_vertices_)
        {
            initials.push_back(graph_.compact_vertex(initial).id);
        }
        engine::ExplorationConfig replay_cfg;
        replay.emplace(net_, replay_cfg, passes::ext::make_scheduler_rule(policy, net_, trace_),
                       passes::build_job_probes(net_, *trace_));
    }

    for (std::size_t task_index = 0; task_index < report.tasks.size(); ++task_index)
    {
        TaskMetrics &metrics = report.tasks[task_index];
        if (task_index >= tasks_.size())
        {
            continue;
        }
        const TaskTopology &task = tasks_[task_index];

        std::vector<char> preserves_job;
        if (periodic_certification_)
        {
            preserves_job.assign(net_.num_transitions(), 1);
            const auto touches_chain = [&](std::span<const petri::PlaceArc> arcs) {
                return std::any_of(arcs.begin(), arcs.end(), [&](const petri::PlaceArc &arc) {
                    return std::find(task.all_places.begin(), task.all_places.end(), arc.place.index()) !=
                           task.all_places.end();
                });
            };
            for (std::size_t t = 0; t < net_.num_transitions(); ++t)
            {
                const auto post = net_.post_arcs(TransitionId{t});
                const bool completes_task =
                    std::find(task.completion_transitions.begin(), task.completion_transitions.end(), t) !=
                    task.completion_transitions.end();
                const bool enters_task = std::any_of(post.begin(), post.end(), [&](const petri::PlaceArc &arc) {
                    const std::size_t p = arc.place.index();
                    return (task.has_entry && p == task.entry_place) ||
                           std::find(task.entry_places.begin(), task.entry_places.end(), p) !=
                               task.entry_places.end() ||
                           (task.has_end && p == task.end_place);
                });
                const bool replaces_job = completes_task || enters_task;
                const bool inside = std::find(task.all_transitions.begin(), task.all_transitions.end(), t) !=
                                    task.all_transitions.end();
                preserves_job[t] = !replaces_job &&
                                   (inside || (!touches_chain(net_.pre_arcs(TransitionId{t})) && !touches_chain(post)));
            }
        }

        std::unordered_set<std::size_t> periodic_of_task;
        if (task.periodic_transition.has_value())
        {
            periodic_of_task.insert(*task.periodic_transition);
        }

        std::vector<char> pending(num_vertices_, 0);
        bool any_pending = false;
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            pending[v] = task_pending(task, v) ? 1 : 0;
            if (pending[v] && periodic_certification_)
            {
                long long jobs = 0;
                if (task.entry_places.size() > 1)
                {
                    jobs += task_at_entry(task, v) ? 1 : 0;
                    for (std::size_t place : task.admitted_places)
                    {
                        if (place < discrete_of_[v]->marking.size())
                        {
                            jobs += discrete_of_[v]->marking[place];
                        }
                    }
                }
                else
                {
                    for (std::size_t place : task.in_flight_places)
                    {
                        if (place < discrete_of_[v]->marking.size())
                        {
                            jobs += discrete_of_[v]->marking[place];
                        }
                    }
                }
                const int end_tokens = (task.has_end && task.end_place < discrete_of_[v]->marking.size())
                                           ? discrete_of_[v]->marking[task.end_place]
                                           : 0;
                pending[v] = (jobs == 1 && end_tokens == 0) ? 1 : 0;
            }
            any_pending = any_pending || (pending[v] != 0);
        }
        if (!any_pending)
        {
            continue;
        }

        std::vector<std::vector<std::size_t>> adjacency(num_vertices_);
        std::vector<std::vector<std::pair<std::size_t, int>>> edges_with_labels(num_vertices_);
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (!pending[v])
            {
                continue;
            }
            for (const Edge &e : out_edges_[v])
            {
                if (!pending[e.target])
                {
                    continue;
                }
                if (edge_completes_task(task, v, e))
                {
                    continue;
                }
                const std::size_t tid = static_cast<std::size_t>(e.transition_id);
                if (periodic_of_task.count(tid) > 0)
                {
                    continue;
                }
                if (periodic_certification_ && (tid >= preserves_job.size() || !preserves_job[tid]))
                {
                    continue;
                }
                adjacency[v].push_back(e.target);
                edges_with_labels[v].emplace_back(e.target, e.transition_id);
            }
        }

        const std::vector<long long> component = tarjan_components(adjacency, pending);

        std::vector<std::size_t> component_size;
        std::vector<char> component_cyclic;
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (component[v] < 0)
            {
                continue;
            }
            const std::size_t c = static_cast<std::size_t>(component[v]);
            if (component_size.size() <= c)
            {
                component_size.resize(c + 1, 0);
                component_cyclic.resize(c + 1, 0);
            }
            component_size[c]++;
        }
        for (std::size_t v = 0; v < num_vertices_; ++v)
        {
            if (component[v] < 0)
            {
                continue;
            }
            const std::size_t c = static_cast<std::size_t>(component[v]);
            for (const auto &[target, transition] : edges_with_labels[v])
            {
                (void)transition;
                if (component[target] == component[v])
                {
                    component_cyclic[c] = 1;
                    break;
                }
            }
        }

        std::vector<char> progress_component(component_size.size(), 0);
        const bool zones_ready = has_valid_zones();
        std::size_t lp_queries = 0;
        std::size_t attempts = 0;

        if (!periodic_certification_ && metrics.non_completion_certified)
        {
            // Non-completion was already proven by `evaluate_window_lp`'s fixed-point LP +
            // 3-unroll concrete replay. Map the certified cycle anchor to its cyclic SCC.
            bool mapped_scc = false;
            if (metrics.non_completion_certificate.has_value())
            {
                const auto &cert = *metrics.non_completion_certificate;
                std::size_t cur_v = cert.initial_state;
                bool walked = cur_v < num_vertices_;
                for (const NonCompletionStep &step : cert.prefix)
                {
                    if (!walked)
                    {
                        break;
                    }
                    bool found = false;
                    for (const Edge &e : out_edges_[cur_v])
                    {
                        if (e.transition_id >= 0 &&
                            static_cast<std::size_t>(e.transition_id) == step.transition_id)
                        {
                            cur_v = e.target;
                            found = true;
                            break;
                        }
                    }
                    walked = found && cur_v < num_vertices_;
                }
                if (walked && component[cur_v] >= 0)
                {
                    const std::size_t anchor_c = static_cast<std::size_t>(component[cur_v]);
                    if (anchor_c < component_size.size() &&
                        (component_size[anchor_c] > 1 || component_cyclic[anchor_c] != 0))
                    {
                        progress_component[anchor_c] = 1;
                        mapped_scc = true;
                    }
                }
            }
            if (!mapped_scc)
            {
                // Fallback when the certified cycle lies in a cyclic pending SCC whose prefix
                // had non-unique transition labels: mark any cyclic SCC carrying periodic progress,
                // or otherwise every cyclic pending SCC.
                bool any_periodic_scc = false;
                for (std::size_t v = 0; v < num_vertices_; ++v)
                {
                    if (component[v] < 0)
                    {
                        continue;
                    }
                    const std::size_t c = static_cast<std::size_t>(component[v]);
                    for (const auto &[target, transition_id] : edges_with_labels[v])
                    {
                        if (component[target] != component[v])
                        {
                            continue;
                        }
                        const std::size_t t = static_cast<std::size_t>(transition_id);
                        if (t < net_.num_transitions() && all_periodic.count(t) > 0 &&
                            periodic_of_task.count(t) == 0 &&
                            net_.transition(TransitionId{t}).time_interval.effective_earliest() > 0)
                        {
                            progress_component[c] = 1;
                            any_periodic_scc = true;
                            break;
                        }
                    }
                }
                if (!any_periodic_scc)
                {
                    for (std::size_t c = 0; c < component_size.size(); ++c)
                    {
                        if (component_size[c] > 1 || component_cyclic[c] != 0)
                        {
                            progress_component[c] = 1;
                        }
                    }
                }
            }
        }
        else
        {
            constexpr std::size_t kMaxPrefixesPerCandidate = 4;
            for (std::size_t v = 0; v < num_vertices_; ++v)
            {
                if (component[v] < 0)
                {
                    continue;
                }
                const std::size_t c = static_cast<std::size_t>(component[v]);
                if (progress_component[c] != 0)
                {
                    continue;
                }
                for (const auto &[target, transition_id] : edges_with_labels[v])
                {
                    if (component[target] != component[v])
                    {
                        continue;
                    }
                    const std::size_t t = static_cast<std::size_t>(transition_id);
                    if (t >= net_.num_transitions() || all_periodic.count(t) == 0 || periodic_of_task.count(t) > 0)
                    {
                        continue;
                    }
                    if (net_.transition(TransitionId{t}).time_interval.effective_earliest() <= 0)
                    {
                        continue;
                    }
                    if (attempts++ >= kCandidateLimit)
                    {
                        break;
                    }

                    if (periodic_certification_)
                    {
                        const auto prefix = shortest_word(prefix_edges, initials, v);
                        const auto tail = shortest_word(edges_with_labels, {target}, v, &component);
                        if (prefix && tail)
                        {
                            Word cycle{{target, transition_id}};
                            cycle.insert(cycle.end(), tail->steps.begin(), tail->steps.end());
                            metrics.periodic_certificate = replay_cycle(net_, *replay, *prefix, cycle, discrete_of_);
                            if (metrics.periodic_certificate)
                            {
                                progress_component[c] = 1;
                                break;
                            }
                        }
                    }
                    else if (zones_ready)
                    {
                        // Certify candidate DBM-SCC cycle via continuous periodic fixed-point LP
                        // + 3-unroll concrete replay before flagging `local_deadlock = true`.
                        const auto tail = shortest_word(edges_with_labels, {target}, v, &component);
                        if (!tail)
                        {
                            continue;
                        }
                        std::vector<ScgPathStep> cycle_steps;
                        cycle_steps.reserve(1 + tail->steps.size());
                        cycle_steps.push_back(ScgPathStep{v, target, t});
                        std::size_t cur_v = target;
                        for (const auto &[next_v, tid_raw] : tail->steps)
                        {
                            cycle_steps.push_back(ScgPathStep{cur_v, next_v, static_cast<std::size_t>(tid_raw)});
                            cur_v = next_v;
                        }

                        const CachedPrefixEntry &pref_entry = find_simple_prefixes(v);
                        std::size_t tried_prefixes = 0;
                        bool certified_here = false;
                        for (const CachedPrefix &pref : pref_entry.prefixes)
                        {
                            if (tried_prefixes >= kMaxPrefixesPerCandidate || lp_queries >= lp_query_budget_)
                            {
                                break;
                            }
                            ++tried_prefixes;
                            ++lp_queries;
                            const PeriodicCycleLpResult lp_cert = solve_scg_periodic_cycle_lp(
                                net_, graph_, trace_, pref.initial_id, pref.steps, cycle_steps, {}, scvertex_of_);
                            if (lp_cert.certified)
                            {
                                progress_component[c] = 1;
                                certified_here = true;
                                break;
                            }
                            if (lp_cert.solver_error)
                            {
                                break;
                            }
                        }
                        if (certified_here)
                        {
                            break;
                        }
                    }
                }
                if (metrics.periodic_certificate || attempts >= kCandidateLimit ||
                    (!periodic_certification_ && lp_queries >= lp_query_budget_))
                {
                    break;
                }
            }
        }

        std::size_t cyclic_sccs = 0;
        for (std::size_t c = 0; c < component_size.size(); ++c)
        {
            const bool cyclic = component_size[c] > 1 || component_cyclic[c] != 0;
            if (cyclic)
            {
                ++cyclic_sccs;
            }
            if (cyclic && progress_component[c] != 0)
            {
                metrics.local_deadlock = true;
                metrics.local_deadlock_scc_size = std::max(metrics.local_deadlock_scc_size, component_size[c]);
            }
        }
        metrics.candidate_scc_count = cyclic_sccs;
    }
}

} // namespace ptpn::verify
