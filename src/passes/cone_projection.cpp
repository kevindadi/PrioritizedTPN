// Cone-of-influence projection pass (`project_task_cone`) implementation.
//
// Soundness closure invariants:
//   1. Real-core coupling: any task or non-task transition bound to real core c >= 0
//      pulls in every task and non-recovery transition on core c.
//   2. Global `kControlCore (-1)` priority competition: in `engine::priority_branches`,
//      all enabled transitions on `kControlCore` share infinite capacity and compete
//      strictly by `max_priority`. When all `kControlCore` transitions share a single
//      uniform priority, they never mask one another and remain decoupled; whenever
//      any two `kControlCore` transitions have differing priorities (e.g., a non-collapsed
//      Fork/Join with `priority != 0`), touching ANY `kControlCore` transition pulls in
//      ALL `kControlCore` transitions and their upstream/downstream dependencies.
//   3. Shared lock & control coupling: pulls in lock co-users, forward/backward
//      control paths, and competing consumers of initially-marked producer-less
//      control places (preventing token-stealing competitors from being pruned).
//   4. Complete `LoweringTrace` remapping: preserves recovery transitions, core-index
//      alignment in `cpu_places`, kept `chains`, `data_edges`, `channels`, and aligns
//      `out.trace.policy` when all kept cores share a single effective policy.

#include "passes/cone_projection.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ptpn::passes
{

namespace
{

struct DependencyInfo
{
    std::vector<std::size_t> predecessors;
    std::vector<std::size_t> successors;
    std::vector<std::size_t> control_places;
    std::vector<std::size_t> control_transitions;
};

void sort_unique(std::vector<std::size_t> &values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

class ConeBuilder
{
  public:
    ConeBuilder(const lower::LoweredSystem &system, std::string_view focus)
        : net_(system.net), trace_(system.trace), num_places_(net_.num_places()),
          num_transitions_(net_.num_transitions()), place_owner_(num_places_, -1), is_entry_place_(num_places_, 0),
          is_exit_place_(num_places_, 0), is_task_transition_(num_transitions_, 0),
          transition_owner_(num_transitions_, -1), release_owner_(num_transitions_, -1), is_lock_place_(num_places_, 0),
          consumers_(num_places_), producers_(num_places_)
    {
        const auto it = trace_.task_by_name.find(std::string(focus));
        if (it == trace_.task_by_name.end() || !it->second.is_valid() || it->second.index() >= trace_.tasks.size())
        {
            throw std::invalid_argument("project_task_cone: task '" + std::string(focus) +
                                        "' has no lowering metadata; using the full graph");
        }
        focus_ = it->second.index();
        build_adjacency();
        build_owners();
        analyze_control_core();
    }

    /// Computes the transitive closure of tasks, control places/transitions,
    /// shared locks, cores, and recovery transitions affecting `focus_`, then
    /// materializes a dense remapped `lower::LoweredSystem`.
    lower::LoweredSystem build()
    {
        const std::size_t task_count = trace_.tasks.size();
        in_cone_.assign(task_count, 0);
        keep_place_.assign(num_places_, 0);
        keep_transition_.assign(num_transitions_, 0);
        expanded_control_.assign(num_transitions_, 0);
        added_cores_.clear();
        added_control_core_ = false;
        dependency_cache_.assign(task_count, std::nullopt);

        std::deque<std::size_t> work;
        add_task(focus_, work);
        while (!work.empty())
        {
            const std::size_t task_index = work.front();
            work.pop_front();
            expand_task(task_index, work);
        }

        // Preserve any recovery transitions attached to kept transitions.
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!keep_transition_[t])
            {
                continue;
            }
            if (const auto rec = net_.recovery_transition_of(t); rec.has_value() && *rec < num_transitions_)
            {
                keep_transition_[*rec] = 1;
            }
        }

        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!keep_transition_[t])
            {
                continue;
            }
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_)
                {
                    keep_place_[arc.place.index()] = 1;
                }
            }
            for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_)
                {
                    keep_place_[arc.place.index()] = 1;
                }
            }
        }

        return materialize();
    }

  private:
    void build_adjacency()
    {
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_)
                {
                    consumers_[arc.place.index()].push_back(t);
                }
            }
            for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_)
                {
                    producers_[arc.place.index()].push_back(t);
                }
            }
        }
    }

    /// Detects whether `kControlCore` transitions have non-uniform priorities.
    /// Because `kControlCore` transitions compete globally by `max_priority` in
    /// `engine::priority_branches`, non-uniform priorities couple all `kControlCore`
    /// transitions across otherwise independent tasks.
    void analyze_control_core()
    {
        std::optional<int> control_priority;
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            const petri::Transition &tr = net_.transition(TransitionId{t});
            if (tr.core != kControlCore || tr.recovery_for.has_value())
            {
                continue;
            }
            if (!control_priority.has_value())
            {
                control_priority = tr.priority;
            }
            else if (*control_priority != tr.priority)
            {
                control_core_competes_ = true;
                return;
            }
        }
    }

    void build_owners()
    {
        for (const auto &[name, lp] : trace_.lock_places)
        {
            (void)name;
            if (lp.is_valid() && lp.index() < num_places_)
            {
                is_lock_place_[lp.index()] = 1;
            }
        }
        for (const PlaceId cp : trace_.cpu_places)
        {
            if (cp.is_valid() && cp.index() < num_places_)
            {
                is_lock_place_[cp.index()] = 1;
            }
        }
        for (std::size_t ti = 0; ti < trace_.tasks.size(); ++ti)
        {
            const lower::TaskTrace &task = trace_.tasks[ti];
            if (task.entry_place.is_valid() && task.entry_place.index() < num_places_)
            {
                if (place_owner_[task.entry_place.index()] < 0)
                {
                    place_owner_[task.entry_place.index()] = static_cast<int>(ti);
                }
                is_entry_place_[task.entry_place.index()] = 1;
            }
            for (const PlaceId ep : task.entry_places)
            {
                if (ep.is_valid() && ep.index() < num_places_)
                {
                    if (place_owner_[ep.index()] < 0)
                    {
                        place_owner_[ep.index()] = static_cast<int>(ti);
                    }
                    is_entry_place_[ep.index()] = 1;
                }
            }
            if (task.exit_place.is_valid() && task.exit_place.index() < num_places_)
            {
                if (place_owner_[task.exit_place.index()] < 0)
                {
                    place_owner_[task.exit_place.index()] = static_cast<int>(ti);
                }
                is_exit_place_[task.exit_place.index()] = 1;
            }
            for (const PlaceId p : task.all_places)
            {
                if (p.is_valid() && p.index() < num_places_ && place_owner_[p.index()] < 0)
                {
                    place_owner_[p.index()] = static_cast<int>(ti);
                }
            }
            for (const TransitionId t : task.all_transitions)
            {
                if (t.is_valid() && t.index() < num_transitions_)
                {
                    is_task_transition_[t.index()] = 1;
                    transition_owner_[t.index()] = static_cast<int>(ti);
                }
            }
            if (task.periodic_transition.has_value() && task.periodic_transition->is_valid() &&
                task.periodic_transition->index() < num_transitions_)
            {
                release_owner_[task.periodic_transition->index()] = static_cast<int>(ti);
            }
            for (const TransitionId rt : task.release_transitions)
            {
                if (rt.is_valid() && rt.index() < num_transitions_)
                {
                    release_owner_[rt.index()] = static_cast<int>(ti);
                }
            }
        }
    }

    const DependencyInfo &discover(std::size_t task_index)
    {
        if (dependency_cache_[task_index].has_value())
        {
            return *dependency_cache_[task_index];
        }

        DependencyInfo info;
        const lower::TaskTrace &task = trace_.tasks[task_index];

        // Forward discovery from completion_transitions (for L_min direct arcs) and exit_place (legacy).
        {
            std::vector<char> seen_place(num_places_, 0);
            std::vector<char> seen_transition(num_transitions_, 0);
            std::deque<std::size_t> queue;

            auto handle_out_place = [&](std::size_t next_place) {
                if (next_place >= num_places_ || is_lock_place_[next_place] || seen_place[next_place])
                {
                    return;
                }
                seen_place[next_place] = 1;
                const int owner = place_owner_[next_place];
                if (owner >= 0 && static_cast<std::size_t>(owner) != task_index)
                {
                    info.successors.push_back(static_cast<std::size_t>(owner));
                    return;
                }
                if (owner < 0)
                {
                    info.control_places.push_back(next_place);
                    queue.push_back(next_place);
                }
            };

            for (const TransitionId ct : task.completion_transitions)
            {
                if (!ct.is_valid() || ct.index() >= num_transitions_)
                {
                    continue;
                }
                for (const petri::PlaceArc &arc : net_.post_arcs(ct))
                {
                    if (arc.place.is_valid())
                    {
                        handle_out_place(arc.place.index());
                    }
                }
            }
            if (task.exit_place.is_valid() && task.exit_place.index() < num_places_)
            {
                const std::size_t start = task.exit_place.index();
                seen_place[start] = 1;
                queue.push_back(start);
            }

            while (!queue.empty())
            {
                const std::size_t place = queue.front();
                queue.pop_front();
                for (const std::size_t tr : consumers_[place])
                {
                    if (is_task_transition_[tr])
                    {
                        const int owner = transition_owner_[tr];
                        if (owner >= 0 && static_cast<std::size_t>(owner) != task_index)
                        {
                            info.successors.push_back(static_cast<std::size_t>(owner));
                        }
                        continue;
                    }
                    if (release_owner_[tr] >= 0 || seen_transition[tr])
                    {
                        continue;
                    }
                    seen_transition[tr] = 1;
                    info.control_transitions.push_back(tr);
                    for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{tr}))
                    {
                        if (arc.place.is_valid())
                        {
                            handle_out_place(arc.place.index());
                        }
                    }
                }
            }
        }

        // Backward discovery from all entry places and non-lock pre-places.
        {
            std::vector<char> seen_place(num_places_, 0);
            std::vector<char> seen_transition(num_transitions_, 0);
            std::deque<std::size_t> queue;

            auto seed_entry = [&](PlaceId ep) {
                if (ep.is_valid() && ep.index() < num_places_ && !seen_place[ep.index()])
                {
                    seen_place[ep.index()] = 1;
                    queue.push_back(ep.index());
                }
            };
            seed_entry(task.entry_place);
            for (const PlaceId ep : task.entry_places)
            {
                seed_entry(ep);
            }
            for (const TransitionId tr : task.all_transitions)
            {
                if (!tr.is_valid() || tr.index() >= num_transitions_)
                {
                    continue;
                }
                for (const petri::PlaceArc &arc : net_.pre_arcs(tr))
                {
                    if (!arc.place.is_valid())
                    {
                        continue;
                    }
                    const std::size_t p = arc.place.index();
                    if (p >= num_places_ || is_lock_place_[p] || seen_place[p])
                    {
                        continue;
                    }
                    const int owner = place_owner_[p];
                    if (owner == static_cast<int>(task_index))
                    {
                        continue;
                    }
                    seen_place[p] = 1;
                    if (owner >= 0)
                    {
                        info.predecessors.push_back(static_cast<std::size_t>(owner));
                    }
                    else
                    {
                        info.control_places.push_back(p);
                        queue.push_back(p);
                    }
                }
            }

            while (!queue.empty())
            {
                const std::size_t place = queue.front();
                queue.pop_front();
                for (const std::size_t tr : producers_[place])
                {
                    if (release_owner_[tr] == static_cast<int>(task_index))
                    {
                        continue;
                    }
                    if (is_task_transition_[tr])
                    {
                        const int owner = transition_owner_[tr];
                        if (owner >= 0 && static_cast<std::size_t>(owner) != task_index)
                        {
                            info.predecessors.push_back(static_cast<std::size_t>(owner));
                        }
                        continue;
                    }
                    if (seen_transition[tr])
                    {
                        continue;
                    }
                    seen_transition[tr] = 1;
                    info.control_transitions.push_back(tr);

                    for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{tr}))
                    {
                        if (!arc.place.is_valid())
                        {
                            continue;
                        }
                        const std::size_t prev_place = arc.place.index();
                        if (prev_place >= num_places_ || is_lock_place_[prev_place] || seen_place[prev_place])
                        {
                            continue;
                        }
                        seen_place[prev_place] = 1;
                        const int owner = place_owner_[prev_place];
                        if (owner >= 0)
                        {
                            if (static_cast<std::size_t>(owner) != task_index)
                            {
                                info.predecessors.push_back(static_cast<std::size_t>(owner));
                            }
                            continue;
                        }
                        info.control_places.push_back(prev_place);
                        queue.push_back(prev_place);
                    }
                }

                // Soundness invariant: if a non-lock place has no producers but carries
                // initial tokens (e.g. a shared initial Empty/control place), no producer
                // forward-walk will ever visit it; explicitly pull in all competing
                // consumers so token-stealing competitors cannot be dropped.
                if (!is_lock_place_[place] && producers_[place].empty() && place < net_.initial_marking().size() &&
                    net_.initial_marking()[place] > 0)
                {
                    for (const std::size_t cons : consumers_[place])
                    {
                        if (is_task_transition_[cons])
                        {
                            const int owner = transition_owner_[cons];
                            if (owner >= 0 && static_cast<std::size_t>(owner) != task_index)
                            {
                                info.predecessors.push_back(static_cast<std::size_t>(owner));
                            }
                            continue;
                        }
                        if (release_owner_[cons] >= 0)
                        {
                            if (release_owner_[cons] != static_cast<int>(task_index))
                            {
                                info.predecessors.push_back(static_cast<std::size_t>(release_owner_[cons]));
                            }
                            continue;
                        }
                        if (!seen_transition[cons])
                        {
                            seen_transition[cons] = 1;
                            info.control_transitions.push_back(cons);
                        }
                    }
                }
            }
        }

        sort_unique(info.predecessors);
        sort_unique(info.successors);
        sort_unique(info.control_places);
        sort_unique(info.control_transitions);
        dependency_cache_[task_index] = std::move(info);
        return *dependency_cache_[task_index];
    }

    void add_task(std::size_t task_index, std::deque<std::size_t> &work)
    {
        if (in_cone_[task_index])
        {
            return;
        }
        in_cone_[task_index] = 1;
        work.push_back(task_index);
    }

    void add_core(int core, std::deque<std::size_t> &work)
    {
        if (core < 0 || !added_cores_.insert(core).second)
        {
            return;
        }
        for (std::size_t other = 0; other < trace_.tasks.size(); ++other)
        {
            if (trace_.tasks[other].core == core)
            {
                add_task(other, work);
            }
        }
        // Any non-task transition bound to this core (e.g. non-collapsed Fork/Join)
        // competes for core capacity and must be included with its dependencies.
        for (std::size_t tr = 0; tr < num_transitions_; ++tr)
        {
            if (is_task_transition_[tr] || release_owner_[tr] >= 0)
            {
                continue;
            }
            const petri::Transition &trans = net_.transition(TransitionId{tr});
            if (trans.recovery_for.has_value())
            {
                continue;
            }
            if (trans.core == core)
            {
                add_control_transition(tr, work);
            }
        }
    }

    void add_control_core(std::deque<std::size_t> &work)
    {
        if (!control_core_competes_ || added_control_core_)
        {
            return;
        }
        added_control_core_ = true;
        for (std::size_t tr = 0; tr < num_transitions_; ++tr)
        {
            const petri::Transition &trans = net_.transition(TransitionId{tr});
            if (trans.core != kControlCore || trans.recovery_for.has_value())
            {
                continue;
            }
            if (is_task_transition_[tr])
            {
                if (transition_owner_[tr] >= 0)
                {
                    add_task(static_cast<std::size_t>(transition_owner_[tr]), work);
                }
                else
                {
                    add_control_transition(tr, work);
                }
            }
            else if (release_owner_[tr] >= 0)
            {
                add_task(static_cast<std::size_t>(release_owner_[tr]), work);
            }
            else
            {
                add_control_transition(tr, work);
            }
        }
    }

    void keep_transition_and_check_control(std::size_t tr, std::deque<std::size_t> &work)
    {
        if (tr >= num_transitions_)
        {
            return;
        }
        keep_transition_[tr] = 1;
        if (control_core_competes_ && net_.transition(TransitionId{tr}).core == kControlCore)
        {
            add_control_core(work);
        }
    }

    void add_control_transition(std::size_t tr, std::deque<std::size_t> &work)
    {
        if (tr >= num_transitions_ || expanded_control_[tr])
        {
            return;
        }
        expanded_control_[tr] = 1;
        keep_transition_and_check_control(tr, work);

        const int tr_core = net_.transition(TransitionId{tr}).core;
        if (tr_core >= 0)
        {
            add_core(tr_core, work);
        }

        // Backward walk through non-task control places/transitions to pull in upstream tasks
        // and any competing consumers of initially-marked producer-less control places.
        {
            std::vector<char> seen_place(num_places_, 0);
            std::deque<std::size_t> queue;
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{tr}))
            {
                if (!arc.place.is_valid())
                {
                    continue;
                }
                const std::size_t p = arc.place.index();
                if (p >= num_places_ || is_lock_place_[p] || seen_place[p])
                {
                    continue;
                }
                seen_place[p] = 1;
                const int owner = place_owner_[p];
                if (owner >= 0)
                {
                    add_task(static_cast<std::size_t>(owner), work);
                }
                else
                {
                    keep_place_[p] = 1;
                    queue.push_back(p);
                }
            }
            while (!queue.empty())
            {
                const std::size_t p = queue.front();
                queue.pop_front();
                for (const std::size_t prod : producers_[p])
                {
                    if (is_task_transition_[prod])
                    {
                        const int owner = transition_owner_[prod];
                        if (owner >= 0)
                        {
                            add_task(static_cast<std::size_t>(owner), work);
                        }
                        continue;
                    }
                    if (release_owner_[prod] >= 0)
                    {
                        add_task(static_cast<std::size_t>(release_owner_[prod]), work);
                        continue;
                    }
                    if (!expanded_control_[prod])
                    {
                        add_control_transition(prod, work);
                    }
                }
                if (producers_[p].empty() && p < net_.initial_marking().size() && net_.initial_marking()[p] > 0)
                {
                    for (const std::size_t cons : consumers_[p])
                    {
                        if (is_task_transition_[cons])
                        {
                            const int owner = transition_owner_[cons];
                            if (owner >= 0)
                            {
                                add_task(static_cast<std::size_t>(owner), work);
                            }
                            continue;
                        }
                        if (release_owner_[cons] >= 0)
                        {
                            add_task(static_cast<std::size_t>(release_owner_[cons]), work);
                            continue;
                        }
                        if (!expanded_control_[cons])
                        {
                            add_control_transition(cons, work);
                        }
                    }
                }
            }
        }

        // Forward walk through non-task control places/transitions to pull in downstream tasks.
        {
            std::vector<char> seen_place(num_places_, 0);
            std::deque<std::size_t> queue;
            for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{tr}))
            {
                if (!arc.place.is_valid())
                {
                    continue;
                }
                const std::size_t p = arc.place.index();
                if (p >= num_places_ || is_lock_place_[p] || seen_place[p])
                {
                    continue;
                }
                seen_place[p] = 1;
                const int owner = place_owner_[p];
                if (owner >= 0)
                {
                    add_task(static_cast<std::size_t>(owner), work);
                }
                else
                {
                    keep_place_[p] = 1;
                    queue.push_back(p);
                }
            }
            while (!queue.empty())
            {
                const std::size_t p = queue.front();
                queue.pop_front();
                for (const std::size_t cons : consumers_[p])
                {
                    if (is_task_transition_[cons])
                    {
                        const int owner = transition_owner_[cons];
                        if (owner >= 0)
                        {
                            add_task(static_cast<std::size_t>(owner), work);
                        }
                        continue;
                    }
                    if (release_owner_[cons] >= 0)
                    {
                        continue;
                    }
                    if (!expanded_control_[cons])
                    {
                        add_control_transition(cons, work);
                    }
                }
            }
        }
    }

    void expand_task(std::size_t task_index, std::deque<std::size_t> &work)
    {
        const lower::TaskTrace &task = trace_.tasks[task_index];

        for (const PlaceId p : task.all_places)
        {
            if (p.is_valid() && p.index() < num_places_)
            {
                keep_place_[p.index()] = 1;
            }
        }
        for (const TransitionId t : task.all_transitions)
        {
            if (t.is_valid() && t.index() < num_transitions_)
            {
                keep_transition_and_check_control(t.index(), work);
            }
        }

        if (task.core >= 0)
        {
            add_core(task.core, work);
        }

        for (const std::string &lock : task.locks)
        {
            const auto lock_it = trace_.lock_places.find(lock);
            if (lock_it != trace_.lock_places.end() && lock_it->second.is_valid() &&
                lock_it->second.index() < num_places_)
            {
                keep_place_[lock_it->second.index()] = 1;
            }
            for (std::size_t other = 0; other < trace_.tasks.size(); ++other)
            {
                const auto &locks = trace_.tasks[other].locks;
                if (std::find(locks.begin(), locks.end(), lock) != locks.end())
                {
                    add_task(other, work);
                }
            }
        }

        const DependencyInfo &deps = discover(task_index);
        for (const std::size_t pred : deps.predecessors)
        {
            add_task(pred, work);
        }
        for (const std::size_t succ : deps.successors)
        {
            add_task(succ, work);
        }
        for (const std::size_t p : deps.control_places)
        {
            if (p < num_places_)
            {
                keep_place_[p] = 1;
            }
        }
        for (const std::size_t t : deps.control_transitions)
        {
            add_control_transition(t, work);
        }

        if (task.periodic_transition.has_value() && task.periodic_transition->is_valid() &&
            task.periodic_transition->index() < num_transitions_)
        {
            keep_transition_and_check_control(task.periodic_transition->index(), work);
        }
        if (task.period_place.has_value() && task.period_place->is_valid() &&
            task.period_place->index() < num_places_)
        {
            keep_place_[task.period_place->index()] = 1;
        }
        for (const PlaceId rp : task.release_places)
        {
            if (rp.is_valid() && rp.index() < num_places_)
            {
                keep_place_[rp.index()] = 1;
            }
        }
        for (const TransitionId rt : task.release_transitions)
        {
            if (rt.is_valid() && rt.index() < num_transitions_)
            {
                keep_transition_and_check_control(rt.index(), work);
            }
        }
    }

    /// Rebuilds dense place/transition indices and remaps every `LoweringTrace`
    /// structure (tasks, lock spans, chains, core-aligned `cpu_places`,
    /// heterogeneous core metadata, channels, and data edges).
    lower::LoweredSystem materialize()
    {
        lower::LoweredSystem out;
        out.net.set_tie_mode(net_.tie_mode());
        out.trace.policy = trace_.policy;
        out.trace.time_unit = trace_.time_unit;
        out.trace.default_preemption_cost = trace_.default_preemption_cost;

        std::vector<PlaceId> place_map(num_places_, kInvalidPlace);
        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (!keep_place_[p])
            {
                continue;
            }
            const petri::Place &pl = net_.place(PlaceId{p});
            place_map[p] = out.net.add_place(pl.name, pl.capacity, pl.saturate);
            if (p < net_.initial_marking().size())
            {
                out.net.set_initial_marking(place_map[p], net_.initial_marking()[p]);
            }
        }

        std::vector<TransitionId> trans_map(num_transitions_, kInvalidTransition);
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!keep_transition_[t])
            {
                continue;
            }
            const petri::Transition &tr = net_.transition(TransitionId{t});
            if (tr.recovery_for.has_value())
            {
                continue;
            }
            trans_map[t] = out.net.add_transition(tr.name, tr.time_interval, tr.priority, tr.core, tr.suspendable);
        }
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!keep_transition_[t])
            {
                continue;
            }
            const petri::Transition &tr = net_.transition(TransitionId{t});
            if (!tr.recovery_for.has_value())
            {
                continue;
            }
            const std::size_t target_idx = *tr.recovery_for;
            if (target_idx < num_transitions_ && trans_map[target_idx].is_valid())
            {
                trans_map[t] = out.net.add_recovery_transition(
                    tr.name, trans_map[target_idx].index(), tr.time_interval.effective_earliest(), tr.priority,
                    tr.core);
            }
        }

        std::vector<petri::ArcSpec> pre_arcs;
        std::vector<petri::ArcSpec> post_arcs;
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!keep_transition_[t])
            {
                continue;
            }
            const TransitionId new_t = trans_map[t];
            if (!new_t.is_valid())
            {
                continue;
            }
            for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_ && place_map[arc.place.index()].is_valid())
                {
                    pre_arcs.push_back(petri::ArcSpec{place_map[arc.place.index()], new_t, arc.weight});
                }
            }
            for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{t}))
            {
                if (arc.place.is_valid() && arc.place.index() < num_places_ && place_map[arc.place.index()].is_valid())
                {
                    post_arcs.push_back(petri::ArcSpec{place_map[arc.place.index()], new_t, arc.weight});
                }
            }
        }
        out.net.set_arcs(pre_arcs, post_arcs);

        const auto remap_place = [&](PlaceId id) -> PlaceId {
            return (id.is_valid() && id.index() < num_places_) ? place_map[id.index()] : kInvalidPlace;
        };
        const auto remap_places = [&](const std::vector<PlaceId> &src) {
            std::vector<PlaceId> dst;
            dst.reserve(src.size());
            for (const PlaceId id : src)
            {
                if (id.is_valid() && id.index() < num_places_ && place_map[id.index()].is_valid())
                {
                    dst.push_back(place_map[id.index()]);
                }
            }
            return dst;
        };
        const auto remap_transitions = [&](const std::vector<TransitionId> &src) {
            std::vector<TransitionId> dst;
            dst.reserve(src.size());
            for (const TransitionId id : src)
            {
                if (id.is_valid() && id.index() < num_transitions_ && trans_map[id.index()].is_valid())
                {
                    dst.push_back(trans_map[id.index()]);
                }
            }
            return dst;
        };

        for (std::size_t ti = 0; ti < trace_.tasks.size(); ++ti)
        {
            if (!in_cone_[ti])
            {
                continue;
            }
            const lower::TaskTrace &src = trace_.tasks[ti];
            lower::TaskTrace dst = src;
            dst.entry_place = remap_place(src.entry_place);
            dst.entry_places = remap_places(src.entry_places);
            dst.exit_place = remap_place(src.exit_place);
            if (src.periodic_transition.has_value() && src.periodic_transition->is_valid() &&
                src.periodic_transition->index() < num_transitions_ &&
                trans_map[src.periodic_transition->index()].is_valid())
            {
                dst.periodic_transition = trans_map[src.periodic_transition->index()];
            }
            else
            {
                dst.periodic_transition.reset();
            }
            if (src.period_place.has_value() && src.period_place->is_valid() &&
                src.period_place->index() < num_places_ && place_map[src.period_place->index()].is_valid())
            {
                dst.period_place = place_map[src.period_place->index()];
            }
            else
            {
                dst.period_place.reset();
            }
            dst.release_places = remap_places(src.release_places);
            dst.release_transitions = remap_transitions(src.release_transitions);
            dst.all_places = remap_places(src.all_places);
            dst.in_flight_places = remap_places(src.in_flight_places);
            dst.admitted_places = remap_places(src.admitted_places);
            dst.all_transitions = remap_transitions(src.all_transitions);
            dst.exec_transitions = remap_transitions(src.exec_transitions);
            dst.suspend_transitions = remap_transitions(src.suspend_transitions);
            dst.completion_transitions = remap_transitions(src.completion_transitions);
            dst.irq_masked_transitions = remap_transitions(src.irq_masked_transitions);
            dst.irq_mask_hold_places = remap_places(src.irq_mask_hold_places);
            for (lower::LockSpanTrace &span : dst.lock_spans)
            {
                span.lock_place = remap_place(span.lock_place);
                span.request_places = remap_places(span.request_places);
                span.acquire_transitions = remap_transitions(span.acquire_transitions);
                span.hold_places = remap_places(span.hold_places);
                span.release_transitions = remap_transitions(span.release_transitions);
            }
            out.trace.tasks.push_back(std::move(dst));
        }
        out.trace.rebuild_index();

        for (const lower::ChainTrace &chain : trace_.chains)
        {
            if (chain.tasks.empty())
            {
                continue;
            }
            const bool all_kept = std::all_of(chain.tasks.begin(), chain.tasks.end(), [&](const std::string &name) {
                return out.trace.find_task(name) != nullptr;
            });
            if (all_kept)
            {
                out.trace.chains.push_back(chain);
            }
        }

        for (const auto &[name, span] : trace_.node_spans)
        {
            const bool ok1 = span.first.is_place()
                                 ? (span.first.index < num_places_ && place_map[span.first.index].is_valid())
                                 : (span.first.index < num_transitions_ && trans_map[span.first.index].is_valid());
            const bool ok2 = span.second.is_place()
                                 ? (span.second.index < num_places_ && place_map[span.second.index].is_valid())
                                 : (span.second.index < num_transitions_ && trans_map[span.second.index].is_valid());
            if (!ok1 || !ok2)
            {
                continue;
            }
            const NetNodeRef r1 = span.first.is_place() ? NetNodeRef::of(place_map[span.first.index])
                                                        : NetNodeRef::of(trans_map[span.first.index]);
            const NetNodeRef r2 = span.second.is_place() ? NetNodeRef::of(place_map[span.second.index])
                                                         : NetNodeRef::of(trans_map[span.second.index]);
            out.trace.node_spans.emplace(name, std::make_pair(r1, r2));
        }

        for (const auto &[lock, p] : trace_.lock_places)
        {
            if (p.is_valid() && p.index() < num_places_ && place_map[p.index()].is_valid())
            {
                out.trace.lock_places.emplace(lock, place_map[p.index()]);
            }
        }
        // Preserve core-index alignment in `cpu_places`: pruned lower core indices keep
        // `kInvalidPlace` placeholders rather than compacting indices downward.
        if (!trace_.cpu_places.empty())
        {
            std::vector<PlaceId> mapped_cpus;
            mapped_cpus.reserve(trace_.cpu_places.size());
            for (const PlaceId p : trace_.cpu_places)
            {
                mapped_cpus.push_back(remap_place(p));
            }
            while (!mapped_cpus.empty() && !mapped_cpus.back().is_valid())
            {
                mapped_cpus.pop_back();
            }
            out.trace.cpu_places = std::move(mapped_cpus);
        }

        std::set<int> cores;
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (keep_transition_[t] && net_.transition(TransitionId{t}).core >= 0)
            {
                cores.insert(net_.transition(TransitionId{t}).core);
            }
        }
        for (const lower::TaskTrace &task : out.trace.tasks)
        {
            if (task.core >= 0)
            {
                cores.insert(task.core);
            }
        }
        for (const int core : cores)
        {
            out.net.set_core_parallelism(core, net_.parallelism_of_core(core));
            if (const auto cp_it = trace_.core_policies.find(core); cp_it != trace_.core_policies.end())
            {
                out.trace.core_policies.emplace(core, cp_it->second);
            }
            if (const lower::CoreTraceInfo *ci = trace_.core_info(core))
            {
                out.trace.cores.push_back(*ci);
            }
        }
        // Align `out.trace.policy` for heterogeneous cones: if every kept real core
        // shares one effective policy, promote it to `out.trace.policy` so an unrelated
        // global policy (e.g. `FixedRestart` on a pruned core) does not leak into the cone.
        if (!cores.empty())
        {
            std::optional<tdg::SchedulePolicy> uniform_policy;
            bool all_same = true;
            for (const int core : cores)
            {
                const tdg::SchedulePolicy cp = trace_.policy_for_core(core);
                if (!uniform_policy.has_value())
                {
                    uniform_policy = cp;
                }
                else if (*uniform_policy != cp)
                {
                    all_same = false;
                    break;
                }
            }
            if (all_same && uniform_policy.has_value())
            {
                out.trace.policy = *uniform_policy;
            }
        }
        for (const lower::DataEdgeTrace &de : trace_.data_edges)
        {
            if (out.trace.find_task(de.source) != nullptr && out.trace.find_task(de.target) != nullptr)
            {
                lower::DataEdgeTrace mapped = de;
                mapped.tx_place = remap_place(de.tx_place);
                if (de.commit_transition.has_value() && de.commit_transition->is_valid() &&
                    de.commit_transition->index() < num_transitions_ &&
                    trans_map[de.commit_transition->index()].is_valid())
                {
                    mapped.commit_transition = trans_map[de.commit_transition->index()];
                }
                else
                {
                    mapped.commit_transition.reset();
                }
                out.trace.data_edges.push_back(std::move(mapped));
            }
        }
        for (const lower::ChannelTrace &ch : trace_.channels)
        {
            if (ch.buffer_place.is_valid() && ch.buffer_place.index() < num_places_ &&
                place_map[ch.buffer_place.index()].is_valid())
            {
                lower::ChannelTrace mapped = ch;
                mapped.buffer_place = place_map[ch.buffer_place.index()];
                mapped.tx_place = remap_place(ch.tx_place);
                out.trace.channels.push_back(std::move(mapped));
            }
        }

        return out;
    }

    const petri::Net &net_;
    const lower::LoweringTrace &trace_;
    std::size_t num_places_ = 0;
    std::size_t num_transitions_ = 0;
    std::size_t focus_ = 0;
    bool control_core_competes_ = false;

    std::vector<int> place_owner_;
    std::vector<char> is_entry_place_;
    std::vector<char> is_exit_place_;
    std::vector<char> is_task_transition_;
    std::vector<int> transition_owner_;
    std::vector<int> release_owner_;
    std::vector<char> is_lock_place_;
    std::vector<std::vector<std::size_t>> consumers_;
    std::vector<std::vector<std::size_t>> producers_;

    std::vector<std::optional<DependencyInfo>> dependency_cache_;
    std::vector<char> in_cone_;
    std::vector<char> keep_place_;
    std::vector<char> keep_transition_;
    std::vector<char> expanded_control_;
    std::set<int> added_cores_;
    bool added_control_core_ = false;
};

} // namespace

lower::LoweredSystem project_task_cone(const lower::LoweredSystem &system, std::string_view task)
{
    return ConeBuilder(system, task).build();
}

} // namespace ptpn::passes
