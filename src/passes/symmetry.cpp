// Task-level structural and semantic symmetry reduction pass implementation.
//
// Constructs verified net automorphisms starting from signature-grouped seed
// tasks, propagates forced pairings via `SwapBuilder`, validates full net +
// trace semantic invariance in `verify_permutation`, closes the generated group
// up to `kMaxGroupOrder`, and reconstructs complete task orbits across ALL
// elements of the closed group.

#include "passes/symmetry.h"

#include <algorithm>
#include <compare>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "common/ids.h"

namespace ptpn::passes
{

namespace
{

std::string yes_no(bool value)
{
    return value ? "1" : "0";
}

std::string bound_text(int value)
{
    return value == kInfTime ? std::string("inf") : std::to_string(value);
}

std::string interval_text(const petri::TimeInterval &interval)
{
    std::ostringstream oss;
    oss << (interval.left_open ? "(" : "[") << interval.earliest << "," << bound_text(interval.latest)
        << (interval.right_open ? ")" : "]");
    return oss.str();
}

std::string core_behavior_text(const petri::Net &net, const lower::LoweringTrace &trace, int core)
{
    if (core < 0)
    {
        return "ctl";
    }
    std::ostringstream oss;
    oss << "real:" << net.parallelism_of_core(core) << ":p" << static_cast<int>(trace.policy_for_core(core));
    const lower::CoreTraceInfo *ci = trace.core_info(core);
    oss << ":t=" << (ci ? ci->type : std::string{}) << ":sp=" << (ci ? ci->speed : 1.0)
        << ":pc=" << (ci ? ci->preemption_cost : trace.default_preemption_cost);
    return oss.str();
}

std::string place_text(const petri::Net &net, std::size_t place_index)
{
    const petri::Place &place = net.place(PlaceId{place_index});
    std::ostringstream oss;
    oss << bound_text(place.capacity) << "," << yes_no(place.saturate) << "," << net.initial_marking()[place_index];
    return oss.str();
}

std::string transition_text(const petri::Net &net, const lower::LoweringTrace &trace, std::size_t transition_index)
{
    const petri::Transition &transition = net.transition(TransitionId{transition_index});
    std::ostringstream oss;
    oss << interval_text(transition.time_interval) << ",pr=" << transition.priority
        << ",cb=" << core_behavior_text(net, trace, transition.core) << ",su=" << yes_no(transition.suspendable)
        << ",rc=" << yes_no(transition.recovery_for.has_value());
    if (const auto rec = net.recovery_transition_of(transition_index); rec.has_value())
    {
        const petri::Transition &rtr = net.transition(TransitionId{*rec});
        oss << ",rec=(" << interval_text(rtr.time_interval) << "," << rtr.priority << ")";
    }
    return oss.str();
}

struct TaskDescriptor
{
    const lower::TaskTrace *trace = nullptr;
    std::set<std::string> lock_names;
    std::string chain_signature;
    std::string signature;
};

struct NetContext
{
    const petri::Net &net;
    const lower::LoweringTrace &trace;
    std::vector<int> place_owner;
    std::vector<int> transition_owner;
    std::unordered_map<std::size_t, std::string> lock_name_of_place;
    std::vector<char> is_core_place;

    NetContext(const petri::Net &ptpn, const lower::LoweringTrace &lowering_trace)
        : net(ptpn), trace(lowering_trace), place_owner(ptpn.num_places(), -1),
          transition_owner(ptpn.num_transitions(), -1), is_core_place(ptpn.num_places(), 0)
    {
        for (const auto &[lock_name, place] : lowering_trace.lock_places)
        {
            if (place.is_valid() && place.index() < ptpn.num_places())
            {
                lock_name_of_place[place.index()] = lock_name;
            }
        }
        for (const PlaceId place : lowering_trace.cpu_places)
        {
            if (place.is_valid() && place.index() < is_core_place.size())
            {
                is_core_place[place.index()] = 1;
            }
        }
    }

    void register_task(std::size_t task_index, const TaskDescriptor &task)
    {
        for (const PlaceId p : task.trace->all_places)
        {
            if (!p.is_valid() || p.index() >= place_owner.size())
            {
                continue;
            }
            const std::size_t idx = p.index();
            if (place_owner[idx] == -1)
            {
                place_owner[idx] = static_cast<int>(task_index);
            }
            else if (place_owner[idx] != static_cast<int>(task_index))
            {
                place_owner[idx] = -2;
            }
        }
        for (const TransitionId t : task.trace->all_transitions)
        {
            if (!t.is_valid() || t.index() >= transition_owner.size())
            {
                continue;
            }
            const std::size_t idx = t.index();
            if (transition_owner[idx] == -1)
            {
                transition_owner[idx] = static_cast<int>(task_index);
            }
            else if (transition_owner[idx] != static_cast<int>(task_index))
            {
                transition_owner[idx] = -2;
            }
        }
    }
};

std::string chain_signature_of(const petri::Net &net, const lower::LoweringTrace &trace, const lower::TaskTrace &task)
{
    std::ostringstream oss;
    oss << "cb=" << core_behavior_text(net, trace, task.core) << ";pr=" << task.priority << ";pe=" << task.period
        << ";dl=" << task.deadline << ";wc=" << task.wcet << ";bc=" << task.bcet << ";sm=" << task.suspend_min
        << ";pc=" << task.preemption_cost << ";isr=" << yes_no(task.is_isr) << ";ip=" << task.irq_priority
        << ";mk=" << yes_no(task.maskable) << ";ns=" << yes_no(task.nested)
        << ";im=" << task.irq_masked_transitions.size() << ":" << task.irq_mask_hold_places.size();
    {
        std::vector<std::string> span_kinds;
        span_kinds.reserve(task.lock_spans.size());
        for (const lower::LockSpanTrace &span : task.lock_spans)
        {
            span_kinds.push_back(yes_no(span.is_spin) + ":" + yes_no(span.is_semaphore) + ":" +
                                 std::to_string(span.request_places.size()) + ":" +
                                 std::to_string(span.acquire_transitions.size()) + ":" +
                                 std::to_string(span.hold_places.size()) + ":" +
                                 std::to_string(span.release_transitions.size()));
        }
        std::sort(span_kinds.begin(), span_kinds.end());
        oss << ";ls=";
        for (const std::string &sk : span_kinds)
        {
            oss << sk << ",";
        }
    }
    for (const lower::DataEdgeTrace &de : trace.data_edges)
    {
        if (de.source == task.name)
        {
            oss << ";dfout=" << de.target << "(" << de.delay_min << "," << de.delay_max << ")";
        }
        if (de.target == task.name)
        {
            oss << ";dfin=" << de.source << "(" << de.delay_min << "," << de.delay_max << ")";
        }
    }
    if (task.max_response_jitter.has_value())
    {
        oss << ";mj=" << *task.max_response_jitter;
    }
    if (task.max_suspension.has_value())
    {
        oss << ";ms=" << *task.max_suspension;
    }
    oss << ";places=";
    for (const PlaceId p : task.all_places)
    {
        oss << "P(" << place_text(net, p.index());
        if (std::find(task.irq_mask_hold_places.begin(), task.irq_mask_hold_places.end(), p) !=
            task.irq_mask_hold_places.end())
        {
            oss << ",irqhold";
        }
        oss << ");";
    }
    oss << ";trans=";
    for (const TransitionId t : task.all_transitions)
    {
        oss << "T(" << transition_text(net, trace, t.index());
        if (task.periodic_transition.has_value() && *task.periodic_transition == t)
        {
            oss << ",periodic";
        }
        if (std::find(task.irq_masked_transitions.begin(), task.irq_masked_transitions.end(), t) !=
            task.irq_masked_transitions.end())
        {
            oss << ",irqmask";
        }
        oss << ");";
    }
    return oss.str();
}

std::string external_place_text(const NetContext &context, const std::vector<TaskDescriptor> &tasks,
                                std::size_t task_index, std::size_t place)
{
    if (const auto lock_it = context.lock_name_of_place.find(place); lock_it != context.lock_name_of_place.end())
    {
        return "lock(" + lock_it->second + ")";
    }
    if (context.is_core_place[place])
    {
        return "coreplace(" + place_text(context.net, place) + ")";
    }
    const int owner = place < context.place_owner.size() ? context.place_owner[place] : -1;
    if (owner >= 0 && static_cast<std::size_t>(owner) != task_index)
    {
        const TaskDescriptor &owner_task = tasks[static_cast<std::size_t>(owner)];
        std::string role = "chain";
        if (owner_task.trace->entry_place.is_valid() && owner_task.trace->entry_place.index() == place)
        {
            role = "entry";
        }
        else if (owner_task.trace->exit_place.is_valid() && owner_task.trace->exit_place.index() == place)
        {
            role = "exit";
        }
        return "taskplace(" + role + "," + owner_task.chain_signature + ")";
    }
    return "auxplace(" + place_text(context.net, place) + ")";
}

std::string external_transition_text(const NetContext &context, const std::vector<TaskDescriptor> &tasks,
                                     std::size_t task_index, std::size_t transition)
{
    const lower::TaskTrace &task = *tasks[task_index].trace;
    const auto in_task_places = [&](std::size_t place) {
        return std::any_of(task.all_places.begin(), task.all_places.end(),
                           [&](PlaceId p) { return p.index() == place; });
    };

    std::vector<std::string> attached;
    for (const petri::PlaceArc &arc : context.net.pre_arcs(TransitionId{transition}))
    {
        if (in_task_places(arc.place.index()))
        {
            continue;
        }
        attached.push_back("pre:" + std::to_string(arc.weight) + ":" +
                           external_place_text(context, tasks, task_index, arc.place.index()));
    }
    for (const petri::PlaceArc &arc : context.net.post_arcs(TransitionId{transition}))
    {
        if (in_task_places(arc.place.index()))
        {
            continue;
        }
        attached.push_back("post:" + std::to_string(arc.weight) + ":" +
                           external_place_text(context, tasks, task_index, arc.place.index()));
    }
    std::sort(attached.begin(), attached.end());

    std::ostringstream oss;
    oss << "T(" << transition_text(context.net, context.trace, transition) << "){";
    for (const std::string &item : attached)
    {
        oss << item << "|";
    }
    oss << "}";
    return oss.str();
}

std::string build_task_signature(const NetContext &context, const std::vector<TaskDescriptor> &tasks,
                                 std::size_t task_index)
{
    const lower::TaskTrace &task = *tasks[task_index].trace;
    const auto in_task_trans = [&](std::size_t t) {
        return std::any_of(task.all_transitions.begin(), task.all_transitions.end(),
                           [&](TransitionId id) { return id.index() == t; });
    };
    const auto in_task_places = [&](std::size_t p) {
        return std::any_of(task.all_places.begin(), task.all_places.end(), [&](PlaceId id) { return id.index() == p; });
    };

    std::vector<std::string> external;
    for (const TransitionId tid : task.all_transitions)
    {
        for (const petri::PlaceArc &arc : context.net.pre_arcs(tid))
        {
            if (!in_task_places(arc.place.index()))
            {
                external.push_back("in:" + std::to_string(arc.weight) + ":" +
                                   external_place_text(context, tasks, task_index, arc.place.index()));
            }
        }
        for (const petri::PlaceArc &arc : context.net.post_arcs(tid))
        {
            if (!in_task_places(arc.place.index()))
            {
                external.push_back("out:" + std::to_string(arc.weight) + ":" +
                                   external_place_text(context, tasks, task_index, arc.place.index()));
            }
        }
    }
    for (const PlaceId pid : task.all_places)
    {
        for (std::size_t t = 0; t < context.net.num_transitions(); ++t)
        {
            if (in_task_trans(t))
            {
                continue;
            }
            const int pre_w = context.net.pre_weight(pid, TransitionId{t});
            if (pre_w > 0)
            {
                external.push_back("outT:" + std::to_string(pre_w) + ":" +
                                   external_transition_text(context, tasks, task_index, t));
            }
            const int post_w = context.net.post_weight(TransitionId{t}, pid);
            if (post_w > 0)
            {
                external.push_back("inT:" + std::to_string(post_w) + ":" +
                                   external_transition_text(context, tasks, task_index, t));
            }
        }
    }
    std::sort(external.begin(), external.end());

    std::ostringstream oss;
    oss << tasks[task_index].chain_signature << ";locks=";
    for (const std::string &lock : tasks[task_index].lock_names)
    {
        oss << lock << ",";
    }
    oss << ";ext=";
    for (const std::string &item : external)
    {
        oss << item << "|";
    }
    return oss.str();
}

std::vector<TaskDescriptor> build_task_descriptors(const petri::Net &net, const lower::LoweringTrace &trace,
                                                   NetContext &context)
{
    std::vector<TaskDescriptor> tasks;
    std::vector<const lower::TaskTrace *> sorted;
    for (const lower::TaskTrace &t : trace.tasks)
    {
        if (t.all_places.empty())
        {
            continue;
        }
        sorted.push_back(&t);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const lower::TaskTrace *a, const lower::TaskTrace *b) { return a->name < b->name; });

    for (const lower::TaskTrace *t : sorted)
    {
        TaskDescriptor desc;
        desc.trace = t;
        for (const std::string &lock : t->locks)
        {
            desc.lock_names.insert(lock);
        }
        for (const TransitionId tid : t->all_transitions)
        {
            for (const petri::PlaceArc &arc : net.pre_arcs(tid))
            {
                if (const auto it = context.lock_name_of_place.find(arc.place.index());
                    it != context.lock_name_of_place.end())
                {
                    desc.lock_names.insert(it->second);
                }
            }
            for (const petri::PlaceArc &arc : net.post_arcs(tid))
            {
                if (const auto it = context.lock_name_of_place.find(arc.place.index());
                    it != context.lock_name_of_place.end())
                {
                    desc.lock_names.insert(it->second);
                }
            }
        }
        tasks.push_back(std::move(desc));
    }

    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        tasks[i].chain_signature = chain_signature_of(net, trace, *tasks[i].trace);
        context.register_task(i, tasks[i]);
    }
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        tasks[i].signature = build_task_signature(context, tasks, i);
    }
    return tasks;
}

bool locks_are_isolated(const std::vector<TaskDescriptor> &tasks, const std::vector<std::size_t> &members)
{
    std::set<std::string> group_locks;
    for (const std::size_t member : members)
    {
        group_locks.insert(tasks[member].lock_names.begin(), tasks[member].lock_names.end());
    }
    if (group_locks.empty())
    {
        return true;
    }
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        if (std::find(members.begin(), members.end(), i) != members.end())
        {
            continue;
        }
        for (const std::string &lock : tasks[i].lock_names)
        {
            if (group_locks.contains(lock))
            {
                return false;
            }
        }
    }
    return true;
}

bool same_place_attributes(const petri::Net &net, std::size_t left, std::size_t right)
{
    const petri::Place &a = net.place(PlaceId{left});
    const petri::Place &b = net.place(PlaceId{right});
    return a.capacity == b.capacity && a.saturate == b.saturate &&
           net.initial_marking()[left] == net.initial_marking()[right];
}

bool same_transition_attributes(const petri::Net &net, std::size_t left, std::size_t right)
{
    const petri::Transition &a = net.transition(TransitionId{left});
    const petri::Transition &b = net.transition(TransitionId{right});
    return a.time_interval == b.time_interval && a.priority == b.priority && a.suspendable == b.suspendable &&
           a.recovery_for.has_value() == b.recovery_for.has_value();
}

std::optional<std::vector<std::size_t>> sorted_place_indices(const std::vector<PlaceId> &src, std::size_t np,
                                                             const std::vector<std::size_t> *perm_places)
{
    std::vector<std::size_t> out;
    out.reserve(src.size());
    for (const PlaceId id : src)
    {
        if (!id.is_valid())
        {
            continue;
        }
        if (id.index() >= np)
        {
            return std::nullopt;
        }
        out.push_back(perm_places != nullptr ? (*perm_places)[id.index()] : id.index());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::optional<std::vector<std::size_t>> sorted_transition_indices(const std::vector<TransitionId> &src, std::size_t nt,
                                                                  const std::vector<std::size_t> *perm_transitions)
{
    std::vector<std::size_t> out;
    out.reserve(src.size());
    for (const TransitionId id : src)
    {
        if (!id.is_valid())
        {
            continue;
        }
        if (id.index() >= nt)
        {
            return std::nullopt;
        }
        out.push_back(perm_transitions != nullptr ? (*perm_transitions)[id.index()] : id.index());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool check_optional_place_match(PlaceId left, PlaceId right, std::size_t np,
                                const std::vector<std::size_t> &perm_places)
{
    if (left.is_valid() != right.is_valid())
    {
        return false;
    }
    if (!left.is_valid())
    {
        return true;
    }
    if (left.index() >= np || right.index() >= np)
    {
        return false;
    }
    return perm_places[left.index()] == right.index();
}

/// Canonicalized lock-span descriptor used to enforce exact lock-semantics
/// invariance (`is_spin`, `is_semaphore`, lock/request/hold places, acquire/release
/// transitions) under a place/transition permutation.
struct CanonicalLockSpan
{
    bool is_spin = false;
    bool is_semaphore = false;
    std::size_t lock_place = kInvalidIndex;
    std::vector<std::size_t> request_places;
    std::vector<std::size_t> acquire_transitions;
    std::vector<std::size_t> hold_places;
    std::vector<std::size_t> release_transitions;

    auto operator<=>(const CanonicalLockSpan &) const = default;
};

std::optional<std::vector<CanonicalLockSpan>> canonical_lock_spans(const lower::TaskTrace &task, std::size_t np,
                                                                   std::size_t nt, const NetPermutation *perm)
{
    std::vector<CanonicalLockSpan> spans;
    spans.reserve(task.lock_spans.size());
    for (const lower::LockSpanTrace &src : task.lock_spans)
    {
        CanonicalLockSpan dst;
        dst.is_spin = src.is_spin;
        dst.is_semaphore = src.is_semaphore;
        if (src.lock_place.is_valid())
        {
            if (src.lock_place.index() >= np)
            {
                return std::nullopt;
            }
            dst.lock_place = perm != nullptr ? perm->places[src.lock_place.index()] : src.lock_place.index();
        }
        const auto req = sorted_place_indices(src.request_places, np, perm != nullptr ? &perm->places : nullptr);
        const auto acq =
            sorted_transition_indices(src.acquire_transitions, nt, perm != nullptr ? &perm->transitions : nullptr);
        const auto hold = sorted_place_indices(src.hold_places, np, perm != nullptr ? &perm->places : nullptr);
        const auto rel =
            sorted_transition_indices(src.release_transitions, nt, perm != nullptr ? &perm->transitions : nullptr);
        if (!req || !acq || !hold || !rel)
        {
            return std::nullopt;
        }
        dst.request_places = std::move(*req);
        dst.acquire_transitions = std::move(*acq);
        dst.hold_places = std::move(*hold);
        dst.release_transitions = std::move(*rel);
        spans.push_back(std::move(dst));
    }
    std::sort(spans.begin(), spans.end());
    return spans;
}

/// Computes the bijection on `trace.tasks` induced by a net permutation `perm`.
/// Returns `std::nullopt` if `perm` splits or merges task place/transition sets
/// rather than mapping each task's owned footprint onto a unique image task.
std::optional<std::vector<std::size_t>> compute_task_permutation(const lower::LoweringTrace &trace, std::size_t np,
                                                                 std::size_t nt, const NetPermutation &perm)
{
    const std::size_t task_count = trace.tasks.size();
    std::vector<std::size_t> task_perm(task_count, kInvalidIndex);
    std::vector<char> used(task_count, 0);
    std::map<std::pair<std::vector<std::size_t>, std::vector<std::size_t>>, std::size_t> footprint_to_task;

    for (std::size_t i = 0; i < task_count; ++i)
    {
        const auto places = sorted_place_indices(trace.tasks[i].all_places, np, nullptr);
        const auto trans = sorted_transition_indices(trace.tasks[i].all_transitions, nt, nullptr);
        if (!places || !trans)
        {
            return std::nullopt;
        }
        if (places->empty() && trans->empty())
        {
            task_perm[i] = i;
            used[i] = 1;
            continue;
        }
        if (!footprint_to_task.emplace(std::make_pair(*places, *trans), i).second)
        {
            return std::nullopt;
        }
    }

    for (std::size_t i = 0; i < task_count; ++i)
    {
        if (task_perm[i] != kInvalidIndex)
        {
            continue;
        }
        const auto mapped_places = sorted_place_indices(trace.tasks[i].all_places, np, &perm.places);
        const auto mapped_trans = sorted_transition_indices(trace.tasks[i].all_transitions, nt, &perm.transitions);
        if (!mapped_places || !mapped_trans)
        {
            return std::nullopt;
        }
        const auto it = footprint_to_task.find(std::make_pair(*mapped_places, *mapped_trans));
        if (it == footprint_to_task.end())
        {
            return std::nullopt;
        }
        const std::size_t image = it->second;
        if (used[image])
        {
            return std::nullopt;
        }
        used[image] = 1;
        task_perm[i] = image;
    }
    return task_perm;
}

class SwapBuilder
{
  public:
    SwapBuilder(const petri::Net &net, const lower::LoweringTrace &trace,
                const std::unordered_set<std::string> &forbidden_tasks, std::size_t left, std::size_t right)
        : net_(net), trace_(trace), forbidden_tasks_(forbidden_tasks), left_(left), right_(right),
          num_places_(net.num_places()), num_transitions_(net.num_transitions()), place_map_(num_places_),
          transition_map_(num_transitions_), place_fixed_(num_places_, 0), transition_fixed_(num_transitions_, 0)
    {
        std::iota(place_map_.begin(), place_map_.end(), 0);
        std::iota(transition_map_.begin(), transition_map_.end(), 0);
    }

    std::optional<NetPermutation> build(const std::vector<TaskDescriptor> &tasks)
    {
        const lower::TaskTrace &lt = *tasks[left_].trace;
        const lower::TaskTrace &rt = *tasks[right_].trace;
        if (lt.all_places.size() != rt.all_places.size() || lt.all_transitions.size() != rt.all_transitions.size())
        {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < lt.all_places.size(); ++i)
        {
            if (!lt.all_places[i].is_valid() || !rt.all_places[i].is_valid() ||
                !assign_place(lt.all_places[i].index(), rt.all_places[i].index()))
            {
                return std::nullopt;
            }
        }
        for (std::size_t i = 0; i < lt.all_transitions.size(); ++i)
        {
            if (!lt.all_transitions[i].is_valid() || !rt.all_transitions[i].is_valid() ||
                !assign_transition(lt.all_transitions[i].index(), rt.all_transitions[i].index()))
            {
                return std::nullopt;
            }
        }

        for (std::size_t round = 0; round < num_places_ + num_transitions_ + 1; ++round)
        {
            const bool pt = match_transitions();
            const bool pp = match_places();
            if (!pt && !pp)
            {
                break;
            }
        }

        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (!place_fixed_[p])
            {
                place_map_[p] = p;
                place_fixed_[p] = 1;
            }
        }
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!transition_fixed_[t])
            {
                transition_map_[t] = t;
                transition_fixed_[t] = 1;
            }
        }

        NetPermutation permutation{place_map_, transition_map_};
        if (!verify_permutation(net_, trace_, forbidden_tasks_, permutation))
        {
            return std::nullopt;
        }
        return permutation;
    }

  private:
    bool assign_place(std::size_t left, std::size_t right)
    {
        if (left == right)
        {
            if (place_fixed_[left])
            {
                return place_map_[left] == left;
            }
            place_fixed_[left] = 1;
            return true;
        }
        if (place_fixed_[left])
        {
            return place_map_[left] == right;
        }
        if (place_fixed_[right])
        {
            return place_map_[right] == left;
        }
        place_map_[left] = right;
        place_map_[right] = left;
        place_fixed_[left] = 1;
        place_fixed_[right] = 1;
        return true;
    }

    bool assign_transition(std::size_t left, std::size_t right)
    {
        if (left == right)
        {
            if (transition_fixed_[left])
            {
                return transition_map_[left] == left;
            }
            transition_fixed_[left] = 1;
            return true;
        }
        if (transition_fixed_[left])
        {
            return transition_map_[left] == right;
        }
        if (transition_fixed_[right])
        {
            return transition_map_[right] == left;
        }
        transition_map_[left] = right;
        transition_map_[right] = left;
        transition_fixed_[left] = 1;
        transition_fixed_[right] = 1;

        const auto left_rec = net_.recovery_transition_of(left);
        const auto right_rec = net_.recovery_transition_of(right);
        if (left_rec.has_value() != right_rec.has_value())
        {
            return false;
        }
        if (left_rec.has_value() && !assign_transition(*left_rec, *right_rec))
        {
            return false;
        }
        const auto &lt = net_.transition(TransitionId{left});
        const auto &rt = net_.transition(TransitionId{right});
        if (lt.recovery_for.has_value() != rt.recovery_for.has_value())
        {
            return false;
        }
        if (lt.recovery_for.has_value() && !assign_transition(*lt.recovery_for, *rt.recovery_for))
        {
            return false;
        }
        return true;
    }

    [[nodiscard]] bool adjacent_places_are_mapped(std::size_t transition) const
    {
        for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{transition}))
        {
            if (!place_fixed_[arc.place.index()])
            {
                return false;
            }
        }
        for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{transition}))
        {
            if (!place_fixed_[arc.place.index()])
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool transition_has_fixed_neighbor(std::size_t transition) const
    {
        for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{transition}))
        {
            if (place_fixed_[arc.place.index()])
            {
                return true;
            }
        }
        for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{transition}))
        {
            if (place_fixed_[arc.place.index()])
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool place_has_fixed_neighbor(std::size_t place) const
    {
        const PlaceId pid{place};
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (transition_fixed_[t] &&
                (net_.pre_weight(pid, TransitionId{t}) > 0 || net_.post_weight(TransitionId{t}, pid) > 0))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool adjacent_transitions_are_mapped(std::size_t place) const
    {
        const PlaceId pid{place};
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if ((net_.pre_weight(pid, TransitionId{t}) > 0 || net_.post_weight(TransitionId{t}, pid) > 0) &&
                !transition_fixed_[t])
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::vector<std::string> unmapped_place_descriptors(std::size_t transition) const
    {
        std::vector<std::string> desc;
        for (const petri::PlaceArc &arc : net_.pre_arcs(TransitionId{transition}))
        {
            if (!place_fixed_[arc.place.index()])
            {
                desc.push_back("pre:" + std::to_string(arc.weight) + ":" + place_text(net_, arc.place.index()));
            }
        }
        for (const petri::PlaceArc &arc : net_.post_arcs(TransitionId{transition}))
        {
            if (!place_fixed_[arc.place.index()])
            {
                desc.push_back("post:" + std::to_string(arc.weight) + ":" + place_text(net_, arc.place.index()));
            }
        }
        std::sort(desc.begin(), desc.end());
        return desc;
    }

    [[nodiscard]] std::vector<std::string> unmapped_transition_descriptors(std::size_t place) const
    {
        std::vector<std::string> desc;
        const PlaceId pid{place};
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (transition_fixed_[t])
            {
                continue;
            }
            const int pre_w = net_.pre_weight(pid, TransitionId{t});
            if (pre_w > 0)
            {
                desc.push_back("out:" + std::to_string(pre_w) + ":" + transition_text(net_, trace_, t));
            }
            const int post_w = net_.post_weight(TransitionId{t}, pid);
            if (post_w > 0)
            {
                desc.push_back("in:" + std::to_string(post_w) + ":" + transition_text(net_, trace_, t));
            }
        }
        std::sort(desc.begin(), desc.end());
        return desc;
    }

    [[nodiscard]] bool transition_pair_ok(std::size_t left, std::size_t right) const
    {
        if (!same_transition_attributes(net_, left, right))
        {
            return false;
        }
        const TransitionId lt{left};
        const TransitionId rt{right};
        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (!place_fixed_[p])
            {
                continue;
            }
            const PlaceId lp{p};
            const PlaceId rp{place_map_[p]};
            if (net_.pre_weight(lp, lt) != net_.pre_weight(rp, rt) ||
                net_.post_weight(lt, lp) != net_.post_weight(rt, rp))
            {
                return false;
            }
        }
        return unmapped_place_descriptors(left) == unmapped_place_descriptors(right);
    }

    [[nodiscard]] bool place_pair_ok(std::size_t left, std::size_t right) const
    {
        if (!same_place_attributes(net_, left, right))
        {
            return false;
        }
        const PlaceId lp{left};
        const PlaceId rp{right};
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!transition_fixed_[t])
            {
                continue;
            }
            const TransitionId lt{t};
            const TransitionId rt{transition_map_[t]};
            if (net_.pre_weight(lp, lt) != net_.pre_weight(rp, rt) ||
                net_.post_weight(lt, lp) != net_.post_weight(rt, rp))
            {
                return false;
            }
        }
        return unmapped_transition_descriptors(left) == unmapped_transition_descriptors(right);
    }

    bool match_transitions()
    {
        std::vector<std::vector<std::size_t>> candidates(num_transitions_);
        std::vector<char> self_candidate(num_transitions_, 0);
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (transition_fixed_[t])
            {
                continue;
            }
            for (std::size_t other = 0; other < num_transitions_; ++other)
            {
                if (other != t && !transition_fixed_[other] && transition_pair_ok(t, other))
                {
                    candidates[t].push_back(other);
                }
            }
            if (adjacent_places_are_mapped(t) && transition_pair_ok(t, t))
            {
                self_candidate[t] = 1;
            }
        }
        bool progress = false;
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (transition_fixed_[t] || candidates[t].size() != 1)
            {
                continue;
            }
            const std::size_t other = candidates[t].front();
            if (transition_fixed_[other] || candidates[other].size() != 1 || candidates[other].front() != t)
            {
                continue;
            }
            if (!transition_has_fixed_neighbor(t) && !transition_has_fixed_neighbor(other))
            {
                continue;
            }
            progress = assign_transition(t, other) || progress;
        }
        for (std::size_t t = 0; t < num_transitions_; ++t)
        {
            if (!transition_fixed_[t] && candidates[t].empty() && self_candidate[t] && adjacent_places_are_mapped(t) &&
                transition_pair_ok(t, t))
            {
                progress = assign_transition(t, t) || progress;
            }
        }
        return progress;
    }

    bool match_places()
    {
        std::vector<std::vector<std::size_t>> candidates(num_places_);
        std::vector<char> self_candidate(num_places_, 0);
        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (place_fixed_[p])
            {
                continue;
            }
            for (std::size_t other = 0; other < num_places_; ++other)
            {
                if (other != p && !place_fixed_[other] && place_pair_ok(p, other))
                {
                    candidates[p].push_back(other);
                }
            }
            if (adjacent_transitions_are_mapped(p) && place_pair_ok(p, p))
            {
                self_candidate[p] = 1;
            }
        }
        bool progress = false;
        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (place_fixed_[p] || candidates[p].size() != 1)
            {
                continue;
            }
            const std::size_t other = candidates[p].front();
            if (place_fixed_[other] || candidates[other].size() != 1 || candidates[other].front() != p)
            {
                continue;
            }
            if (!place_has_fixed_neighbor(p) && !place_has_fixed_neighbor(other))
            {
                continue;
            }
            progress = assign_place(p, other) || progress;
        }
        for (std::size_t p = 0; p < num_places_; ++p)
        {
            if (!place_fixed_[p] && candidates[p].empty() && self_candidate[p] && adjacent_transitions_are_mapped(p) &&
                place_pair_ok(p, p))
            {
                progress = assign_place(p, p) || progress;
            }
        }
        return progress;
    }

    /// Verifies that `perm` is a full structural and semantic automorphism of
    /// `(net, trace)` that fixes all pinned/forbidden tasks (chains, channels,
    /// data edges, caller-excluded tasks) and preserves every scalar task
    /// attribute, role-set, `LockSpanTrace`, IRQ attribute, and core behavior.
    [[nodiscard]] static bool verify_permutation(const petri::Net &net, const lower::LoweringTrace &trace,
                                                 const std::unordered_set<std::string> &forbidden_tasks,
                                                 const NetPermutation &perm)
    {
        const std::size_t np = net.num_places();
        const std::size_t nt = net.num_transitions();
        if (perm.places.size() != np || perm.transitions.size() != nt)
        {
            return false;
        }
        for (std::size_t p = 0; p < np; ++p)
        {
            if (perm.places[p] >= np || perm.places[perm.places[p]] != p)
            {
                return false;
            }
            if (!same_place_attributes(net, p, perm.places[p]))
            {
                return false;
            }
        }
        for (std::size_t t = 0; t < nt; ++t)
        {
            if (perm.transitions[t] >= nt || perm.transitions[perm.transitions[t]] != t)
            {
                return false;
            }
            if (!same_transition_attributes(net, t, perm.transitions[t]))
            {
                return false;
            }
            const petri::Transition &tr = net.transition(TransitionId{t});
            const petri::Transition &itr = net.transition(TransitionId{perm.transitions[t]});
            if (tr.recovery_for.has_value())
            {
                if (!itr.recovery_for.has_value() || perm.transitions[*tr.recovery_for] != *itr.recovery_for)
                {
                    return false;
                }
            }
        }
        for (std::size_t p = 0; p < np; ++p)
        {
            const PlaceId pid{p};
            const PlaceId ipid{perm.places[p]};
            for (std::size_t t = 0; t < nt; ++t)
            {
                const TransitionId tid{t};
                const TransitionId itid{perm.transitions[t]};
                if (net.pre_weight(pid, tid) != net.pre_weight(ipid, itid) ||
                    net.post_weight(tid, pid) != net.post_weight(itid, ipid))
                {
                    return false;
                }
            }
        }

        std::map<int, int> sigma;
        for (std::size_t t = 0; t < nt; ++t)
        {
            const int core = net.transition(TransitionId{t}).core;
            const int image_core = net.transition(TransitionId{perm.transitions[t]}).core;
            const auto it = sigma.find(core);
            if (it != sigma.end() && it->second != image_core)
            {
                return false;
            }
            sigma[core] = image_core;
        }
        for (const lower::TaskTrace &task : trace.tasks)
        {
            if (task.periodic_transition.has_value())
            {
                const std::size_t idx = task.periodic_transition->index();
                if (idx >= nt || perm.transitions[idx] != idx)
                {
                    return false;
                }
            }
            for (const TransitionId rt : task.release_transitions)
            {
                if (!rt.is_valid())
                {
                    continue;
                }
                const std::size_t idx = rt.index();
                if (idx >= nt || perm.transitions[idx] != idx)
                {
                    return false;
                }
            }
        }

        // Channel and data-edge places/transitions are inspected directly by
        // structural/chain metrics without orbit pooling and must stay fixed.
        for (const lower::ChannelTrace &ch : trace.channels)
        {
            if (ch.buffer_place.is_valid() &&
                (ch.buffer_place.index() >= np || perm.places[ch.buffer_place.index()] != ch.buffer_place.index()))
            {
                return false;
            }
            if (ch.tx_place.is_valid() &&
                (ch.tx_place.index() >= np || perm.places[ch.tx_place.index()] != ch.tx_place.index()))
            {
                return false;
            }
        }
        for (const lower::DataEdgeTrace &de : trace.data_edges)
        {
            if (de.tx_place.is_valid() &&
                (de.tx_place.index() >= np || perm.places[de.tx_place.index()] != de.tx_place.index()))
            {
                return false;
            }
            if (de.commit_transition.has_value() && de.commit_transition->is_valid() &&
                (de.commit_transition->index() >= nt ||
                 perm.transitions[de.commit_transition->index()] != de.commit_transition->index()))
            {
                return false;
            }
        }

        // Verify that `perm` induces a semantic task bijection over `trace.tasks`
        // so neighbor-propagated swaps can NEVER pair asymmetric, lock-mismatched,
        // chain/channel/data-edge, or observer-excluded tasks.
        const auto task_perm = compute_task_permutation(trace, np, nt, perm);
        if (!task_perm.has_value())
        {
            return false;
        }
        const auto place_sets_match = [&](const std::vector<PlaceId> &src, const std::vector<PlaceId> &dst) {
            const auto mapped = sorted_place_indices(src, np, &perm.places);
            const auto target = sorted_place_indices(dst, np, nullptr);
            return mapped.has_value() && target.has_value() && *mapped == *target;
        };
        const auto trans_sets_match = [&](const std::vector<TransitionId> &src, const std::vector<TransitionId> &dst) {
            const auto mapped = sorted_transition_indices(src, nt, &perm.transitions);
            const auto target = sorted_transition_indices(dst, nt, nullptr);
            return mapped.has_value() && target.has_value() && *mapped == *target;
        };

        for (std::size_t i = 0; i < trace.tasks.size(); ++i)
        {
            const std::size_t j = (*task_perm)[i];
            const lower::TaskTrace &ti = trace.tasks[i];
            const lower::TaskTrace &tj = trace.tasks[j];

            if (j != i)
            {
                if (forbidden_tasks.contains(ti.name) || forbidden_tasks.contains(tj.name))
                {
                    return false;
                }
                if (ti.priority != tj.priority || ti.deadline != tj.deadline ||
                    ti.max_response_jitter != tj.max_response_jitter || ti.max_suspension != tj.max_suspension ||
                    ti.preemption_cost != tj.preemption_cost || ti.period != tj.period || ti.wcet != tj.wcet ||
                    ti.bcet != tj.bcet || ti.suspend_min != tj.suspend_min || ti.is_isr != tj.is_isr ||
                    ti.irq_priority != tj.irq_priority || ti.maskable != tj.maskable || ti.nested != tj.nested)
                {
                    return false;
                }
            }
            if (forbidden_tasks.contains(ti.name))
            {
                auto all_fixed = [&](const std::vector<TransitionId> &transitions) {
                    for (const TransitionId tid : transitions)
                    {
                        if (!tid.is_valid())
                        {
                            continue;
                        }
                        if (tid.index() >= nt || perm.transitions[tid.index()] != tid.index())
                        {
                            return false;
                        }
                    }
                    return true;
                };
                if (!all_fixed(ti.exec_transitions) || !all_fixed(ti.suspend_transitions) ||
                    !all_fixed(ti.completion_transitions))
                {
                    return false;
                }
            }

            if ((ti.core < 0) != (tj.core < 0))
            {
                return false;
            }
            if (ti.core >= 0)
            {
                const auto core_it = sigma.find(ti.core);
                if (core_it != sigma.end() && core_it->second != tj.core)
                {
                    return false;
                }
                sigma[ti.core] = tj.core;
            }

            if (!ti.entry_places.empty() || !tj.entry_places.empty())
            {
                if (!place_sets_match(ti.entry_places, tj.entry_places))
                {
                    return false;
                }
                if (ti.entry_places.size() == 1 && tj.entry_places.size() == 1 &&
                    !check_optional_place_match(ti.entry_place, tj.entry_place, np, perm.places))
                {
                    return false;
                }
            }
            else if (!check_optional_place_match(ti.entry_place, tj.entry_place, np, perm.places))
            {
                return false;
            }
            if (!check_optional_place_match(ti.exit_place, tj.exit_place, np, perm.places) ||
                !place_sets_match(ti.admitted_places, tj.admitted_places) ||
                !place_sets_match(ti.in_flight_places, tj.in_flight_places) ||
                !place_sets_match(ti.irq_mask_hold_places, tj.irq_mask_hold_places) ||
                !place_sets_match(ti.release_places, tj.release_places) ||
                !trans_sets_match(ti.exec_transitions, tj.exec_transitions) ||
                !trans_sets_match(ti.suspend_transitions, tj.suspend_transitions) ||
                !trans_sets_match(ti.completion_transitions, tj.completion_transitions) ||
                !trans_sets_match(ti.irq_masked_transitions, tj.irq_masked_transitions) ||
                !trans_sets_match(ti.release_transitions, tj.release_transitions))
            {
                return false;
            }
            if (ti.period_place.has_value() != tj.period_place.has_value())
            {
                return false;
            }
            if (ti.period_place.has_value() &&
                !check_optional_place_match(*ti.period_place, *tj.period_place, np, perm.places))
            {
                return false;
            }

            if (ti.lock_spans.size() != tj.lock_spans.size())
            {
                return false;
            }
            const auto mapped_spans = canonical_lock_spans(ti, np, nt, &perm);
            const auto target_spans = canonical_lock_spans(tj, np, nt, nullptr);
            if (!mapped_spans || !target_spans || *mapped_spans != *target_spans)
            {
                return false;
            }
        }

        struct TransIrqAttrs
        {
            bool is_isr = false;
            int irq_priority = 0;
            bool maskable = true;
            bool nested = false;
            bool irq_masked = false;
            bool operator==(const TransIrqAttrs &other) const noexcept = default;
        };
        std::vector<TransIrqAttrs> trans_irq(nt);
        std::vector<char> place_irq_hold(np, 0);
        for (const lower::TaskTrace &task : trace.tasks)
        {
            if (task.is_isr)
            {
                for (const TransitionId tid : task.all_transitions)
                {
                    if (tid.is_valid() && tid.index() < nt && net.transition(tid).core >= 0)
                    {
                        trans_irq[tid.index()].is_isr = true;
                        trans_irq[tid.index()].irq_priority = task.irq_priority;
                        trans_irq[tid.index()].maskable = task.maskable;
                        trans_irq[tid.index()].nested = task.nested;
                    }
                }
            }
            for (const TransitionId tid : task.irq_masked_transitions)
            {
                if (tid.is_valid() && tid.index() < nt)
                {
                    trans_irq[tid.index()].irq_masked = true;
                }
            }
            for (const PlaceId pid : task.irq_mask_hold_places)
            {
                if (pid.is_valid() && pid.index() < np)
                {
                    place_irq_hold[pid.index()] = 1;
                }
            }
        }
        for (std::size_t p = 0; p < np; ++p)
        {
            if (place_irq_hold[p] != place_irq_hold[perm.places[p]])
            {
                return false;
            }
        }
        for (std::size_t t = 0; t < nt; ++t)
        {
            if (trans_irq[t] != trans_irq[perm.transitions[t]])
            {
                return false;
            }
        }

        std::set<int> images;
        for (const auto &[core, image_core] : sigma)
        {
            if ((core < 0) != (image_core < 0))
            {
                return false;
            }
            if (core >= 0)
            {
                if (net.parallelism_of_core(core) != net.parallelism_of_core(image_core) ||
                    trace.policy_for_core(core) != trace.policy_for_core(image_core))
                {
                    return false;
                }
                const lower::CoreTraceInfo *ci = trace.core_info(core);
                const lower::CoreTraceInfo *ici = trace.core_info(image_core);
                const std::string t1 = ci ? ci->type : "";
                const std::string t2 = ici ? ici->type : "";
                const double s1 = ci ? ci->speed : 1.0;
                const double s2 = ici ? ici->speed : 1.0;
                const int pc1 = ci ? ci->preemption_cost : trace.default_preemption_cost;
                const int pc2 = ici ? ici->preemption_cost : trace.default_preemption_cost;
                if (t1 != t2 || s1 != s2 || pc1 != pc2)
                {
                    return false;
                }
            }
            if (!images.insert(image_core).second)
            {
                return false;
            }
        }
        return true;
    }

    const petri::Net &net_;
    const lower::LoweringTrace &trace_;
    const std::unordered_set<std::string> &forbidden_tasks_;
    std::size_t left_;
    std::size_t right_;
    std::size_t num_places_;
    std::size_t num_transitions_;
    std::vector<std::size_t> place_map_;
    std::vector<std::size_t> transition_map_;
    std::vector<char> place_fixed_;
    std::vector<char> transition_fixed_;
};

NetPermutation compose(const NetPermutation &first, const NetPermutation &second)
{
    NetPermutation result;
    result.places.resize(first.places.size());
    result.transitions.resize(first.transitions.size());
    for (std::size_t i = 0; i < first.places.size(); ++i)
    {
        result.places[i] = second.places[first.places[i]];
    }
    for (std::size_t i = 0; i < first.transitions.size(); ++i)
    {
        result.transitions[i] = second.transitions[first.transitions[i]];
    }
    return result;
}

std::vector<std::size_t> permutation_key(const NetPermutation &permutation)
{
    std::vector<std::size_t> key;
    key.reserve(permutation.places.size() + permutation.transitions.size());
    key.insert(key.end(), permutation.places.begin(), permutation.places.end());
    key.insert(key.end(), permutation.transitions.begin(), permutation.transitions.end());
    return key;
}

SymmetryGroupElement make_group_element(NetPermutation permutation)
{
    SymmetryGroupElement element;
    element.place_inverse.resize(permutation.places.size());
    element.transition_inverse.resize(permutation.transitions.size());
    for (std::size_t i = 0; i < permutation.places.size(); ++i)
    {
        element.place_inverse[permutation.places[i]] = i;
    }
    for (std::size_t i = 0; i < permutation.transitions.size(); ++i)
    {
        element.transition_inverse[permutation.transitions[i]] = i;
    }
    element.forward = std::move(permutation);
    return element;
}

std::vector<SymmetryGroupElement> close_group(const NetPermutation &identity,
                                              const std::vector<NetPermutation> &generators)
{
    std::vector<SymmetryGroupElement> elements{make_group_element(identity)};
    std::set<std::vector<std::size_t>> seen;
    seen.insert(permutation_key(identity));

    for (std::size_t index = 0; index < elements.size(); ++index)
    {
        for (const NetPermutation &generator : generators)
        {
            NetPermutation candidate = compose(elements[index].forward, generator);
            if (seen.insert(permutation_key(candidate)).second)
            {
                elements.push_back(make_group_element(std::move(candidate)));
                if (elements.size() > TaskSymmetry::kMaxGroupOrder)
                {
                    return {};
                }
            }
        }
    }
    return elements;
}

std::vector<long long> orbit_key(const engine::StateClass &state)
{
    std::vector<long long> key;
    key.push_back(static_cast<long long>(state.marking.size()));
    for (const int token : state.marking)
    {
        key.push_back(token);
    }
    key.push_back(static_cast<long long>(state.clock_vars.size()));
    for (const engine::ClockVar &var : state.clock_vars)
    {
        key.push_back(static_cast<long long>(var.kind));
        key.push_back(var.transition == engine::NO_TRANSITION ? -1 : static_cast<long long>(var.transition));
        key.push_back(var.task == engine::NO_TASK ? -1 : static_cast<long long>(var.task));
    }
    key.push_back(static_cast<long long>(state.priority_enabled.size()));
    for (const std::size_t transition : state.priority_enabled)
    {
        key.push_back(static_cast<long long>(transition));
    }
    key.push_back(static_cast<long long>(state.suspended.size()));
    for (const std::size_t transition : state.suspended)
    {
        key.push_back(static_cast<long long>(transition));
    }
    key.push_back(static_cast<long long>(state.recovery_pending.size()));
    for (const std::size_t transition : state.recovery_pending)
    {
        key.push_back(static_cast<long long>(transition));
    }
    key.push_back(static_cast<long long>(state.interrupted_running.size()));
    for (const std::size_t transition : state.interrupted_running)
    {
        key.push_back(static_cast<long long>(transition));
    }
    key.push_back(static_cast<long long>(state.observer_phase));
    key.push_back(static_cast<long long>(state.zone.frozen_clocks().size()));
    for (const std::size_t frozen : state.zone.frozen_clocks())
    {
        key.push_back(static_cast<long long>(frozen));
    }
    key.push_back(static_cast<long long>(state.zone.size()));
    for (const int bound : state.zone.raw_matrix())
    {
        key.push_back(bound);
    }
    return key;
}

struct DisjointSet
{
    std::vector<std::size_t> parent;

    explicit DisjointSet(std::size_t size) : parent(size)
    {
        std::iota(parent.begin(), parent.end(), 0);
    }

    std::size_t find(std::size_t value)
    {
        while (parent[value] != value)
        {
            parent[value] = parent[parent[value]];
            value = parent[value];
        }
        return value;
    }

    void unite(std::size_t left, std::size_t right)
    {
        const std::size_t lr = find(left);
        const std::size_t rr = find(right);
        if (lr != rr)
        {
            parent[rr] = lr;
        }
    }
};

} // namespace

TaskSymmetry::TaskSymmetry(const petri::Net &net, const lower::LoweringTrace &trace,
                           std::unordered_set<std::string> excluded_tasks)
    : net_(net)
{
    NetPermutation identity;
    identity.places.resize(net.num_places());
    identity.transitions.resize(net.num_transitions());
    std::iota(identity.places.begin(), identity.places.end(), 0);
    std::iota(identity.transitions.begin(), identity.transitions.end(), 0);
    elements_.push_back(make_group_element(identity));

    NetContext context(net, trace);
    std::vector<TaskDescriptor> tasks = build_task_descriptors(net, trace, context);
    if (tasks.size() < 2)
    {
        return;
    }

    // Tasks participating in chains, channels, data edges, or caller exclusions
    // (such as `--suspension-observer` / `--max-suspension-task`) are pinned in
    // both seed filtering AND `verify_permutation`.
    std::unordered_set<std::string> forbidden_tasks = std::move(excluded_tasks);
    for (const lower::ChainTrace &chain : trace.chains)
    {
        for (const std::string &task_name : chain.tasks)
        {
            forbidden_tasks.insert(task_name);
        }
    }
    for (const lower::ChannelTrace &ch : trace.channels)
    {
        forbidden_tasks.insert(ch.source);
        forbidden_tasks.insert(ch.target);
    }
    for (const lower::DataEdgeTrace &de : trace.data_edges)
    {
        forbidden_tasks.insert(de.source);
        forbidden_tasks.insert(de.target);
    }

    std::map<std::string, std::vector<std::size_t>> by_signature;
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        if (forbidden_tasks.contains(tasks[i].trace->name))
        {
            continue;
        }
        by_signature[tasks[i].signature].push_back(i);
    }

    std::vector<std::vector<std::size_t>> candidate_groups;
    for (const auto &[signature, members] : by_signature)
    {
        (void)signature;
        if (members.size() < 2)
        {
            continue;
        }
        std::map<int, std::size_t> one_per_core;
        for (const std::size_t member : members)
        {
            const int core = tasks[member].trace->core;
            if (core >= 0)
            {
                one_per_core.emplace(core, member);
            }
        }
        if (one_per_core.size() < 2)
        {
            continue;
        }
        std::vector<std::size_t> selected;
        selected.reserve(one_per_core.size());
        for (const auto &[core, member] : one_per_core)
        {
            (void)core;
            selected.push_back(member);
        }
        if (!locks_are_isolated(tasks, selected))
        {
            continue;
        }
        candidate_groups.push_back(std::move(selected));
    }
    if (candidate_groups.empty())
    {
        return;
    }

    std::vector<NetPermutation> candidate_generators;
    for (const std::vector<std::size_t> &group : candidate_groups)
    {
        const std::size_t size = group.size();
        std::vector<std::vector<std::optional<NetPermutation>>> admissible(
            size, std::vector<std::optional<NetPermutation>>(size));
        for (std::size_t i = 0; i < size; ++i)
        {
            for (std::size_t j = i + 1; j < size; ++j)
            {
                SwapBuilder builder(net_, trace, forbidden_tasks, group[i], group[j]);
                if (auto perm = builder.build(tasks))
                {
                    admissible[i][j] = perm;
                    admissible[j][i] = perm;
                }
            }
        }

        std::vector<char> visited(size, 0);
        for (std::size_t root = 0; root < size; ++root)
        {
            if (visited[root])
            {
                continue;
            }
            std::vector<std::size_t> component;
            std::vector<std::pair<std::size_t, std::size_t>> tree_edges;
            std::vector<std::size_t> stack{root};
            visited[root] = 1;
            while (!stack.empty())
            {
                const std::size_t node = stack.back();
                stack.pop_back();
                component.push_back(node);
                for (std::size_t other = 0; other < size; ++other)
                {
                    if (other != node && admissible[node][other].has_value() && !visited[other])
                    {
                        visited[other] = 1;
                        stack.push_back(other);
                        tree_edges.emplace_back(node, other);
                    }
                }
            }
            if (component.size() < 2)
            {
                continue;
            }
            for (const auto &[left, right] : tree_edges)
            {
                candidate_generators.push_back(*admissible[left][right]);
            }
        }
    }

    if (candidate_generators.empty())
    {
        return;
    }

    std::vector<NetPermutation> accepted_generators;
    for (const NetPermutation &generator : candidate_generators)
    {
        accepted_generators.push_back(generator);
        std::vector<SymmetryGroupElement> closed = close_group(identity, accepted_generators);
        if (closed.empty())
        {
            accepted_generators.pop_back();
            continue;
        }
        elements_ = std::move(closed);
    }

    // Reconstruct complete task orbits across ALL elements of the closed group
    // (not only seed generator edges) so 2-hop+ neighbor-propagated tasks are
    // properly grouped for orbit pooling in `MetricsAnalyzer`.
    DisjointSet classes(trace.tasks.size());
    for (const SymmetryGroupElement &elem : elements_)
    {
        const auto task_perm = compute_task_permutation(trace, net.num_places(), net.num_transitions(), elem.forward);
        if (!task_perm.has_value())
        {
            continue;
        }
        for (std::size_t i = 0; i < trace.tasks.size(); ++i)
        {
            if ((*task_perm)[i] != i)
            {
                classes.unite(i, (*task_perm)[i]);
            }
        }
    }
    std::map<std::size_t, std::vector<std::string>> group_names;
    for (std::size_t i = 0; i < trace.tasks.size(); ++i)
    {
        group_names[classes.find(i)].push_back(trace.tasks[i].name);
    }
    for (auto &[root, names] : group_names)
    {
        (void)root;
        if (names.size() < 2)
        {
            continue;
        }
        std::sort(names.begin(), names.end());
        task_groups_.push_back(std::move(names));
    }
    std::sort(task_groups_.begin(), task_groups_.end());
}

engine::StateClass TaskSymmetry::apply(const engine::StateClass &state, const SymmetryGroupElement &element) const
{
    // Bail out safely whenever job-clock lookup tables (even when no job is
    // currently in flight so `clock_vars` contains no Release/Laxity entry) or
    // suspension-observer phases are active, preventing empty tables from being
    // dropped or unpermuted task ordinals from corrupting job clocks.
    const bool has_release_clocks =
        !state.release_clock_of_task.empty() ||
        std::any_of(state.clock_vars.begin(), state.clock_vars.end(),
                    [](const engine::ClockVar &var) { return var.kind == engine::ClockKind::Release; });
    const bool has_laxity_clocks =
        !state.laxity_clock_of_task.empty() ||
        std::any_of(state.clock_vars.begin(), state.clock_vars.end(),
                    [](const engine::ClockVar &var) { return var.kind == engine::ClockKind::Laxity; });
    if (has_release_clocks || has_laxity_clocks || state.observer_phase != 0)
    {
        return state;
    }

    engine::StateClass out;
    out.marking.assign(net_.num_places(), 0);
    for (std::size_t p = 0; p < net_.num_places(); ++p)
    {
        out.marking[element.forward.places[p]] = state.marking[p];
    }

    auto map_set = [&](const engine::TransitionSet &source, engine::TransitionSet &target) {
        target.clear();
        target.reserve(source.size());
        for (const std::size_t t : source)
        {
            target.push_back(element.forward.transitions[t]);
        }
        std::sort(target.begin(), target.end());
    };
    map_set(state.struct_enabled, out.struct_enabled);
    map_set(state.priority_enabled, out.priority_enabled);
    map_set(state.suspended, out.suspended);
    map_set(state.recovery_pending, out.recovery_pending);
    map_set(state.interrupted_running, out.interrupted_running);
    out.observer_phase = state.observer_phase;

    // Build permuted clock layout directly in canonical struct_enabled order so
    // per-transition execution/suspension clocks stay exact.
    out.clock_vars.clear();
    out.clock_vars.push_back({engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK});
    out.exec_clock_of_transition.assign(net_.num_transitions(), -1);
    out.susp_clock_of_transition.assign(net_.num_transitions(), -1);
    std::vector<std::size_t> source_index;
    source_index.reserve(state.clock_vars.size());
    source_index.push_back(0);

    for (const std::size_t t : out.struct_enabled)
    {
        const std::size_t src_t = element.transition_inverse[t];
        const int src_exec = state.exec_index(src_t);
        if (src_exec <= 0)
        {
            return state;
        }
        out.exec_clock_of_transition[t] = static_cast<int>(out.clock_vars.size());
        out.clock_vars.push_back({engine::ClockKind::Execution, t, engine::NO_TASK});
        source_index.push_back(static_cast<std::size_t>(src_exec));

        const int src_susp = state.susp_index(src_t);
        if (src_susp > 0)
        {
            out.susp_clock_of_transition[t] = static_cast<int>(out.clock_vars.size());
            out.clock_vars.push_back({engine::ClockKind::Suspension, t, engine::NO_TASK});
            source_index.push_back(static_cast<std::size_t>(src_susp));
        }
    }
    if (out.clock_vars.size() != state.clock_vars.size())
    {
        return state;
    }

    const std::size_t clock_count = out.clock_vars.size();
    std::vector<int> raw(clock_count * clock_count, 0);
    std::vector<std::size_t> permuted_frozen;
    const auto &src_raw = state.zone.raw_matrix();
    for (std::size_t i = 0; i < clock_count; ++i)
    {
        const std::size_t si = source_index[i];
        if (i > 0 && state.zone.is_frozen(si))
        {
            permuted_frozen.push_back(i);
        }
        for (std::size_t j = 0; j < clock_count; ++j)
        {
            raw[i * clock_count + j] = src_raw[si * clock_count + source_index[j]];
        }
    }
    out.zone = engine::DBM::from_raw(clock_count, raw.data(), permuted_frozen, state.zone.is_canonical());
    out.elapsed_time = state.elapsed_time;
    return out;
}

engine::StateClass TaskSymmetry::canonicalize(engine::StateClass state) const
{
    if (elements_.size() <= 1)
    {
        return state;
    }

    std::vector<int> candidate_marking(state.marking.size(), 0);
    std::vector<int> best_marking;
    std::vector<std::size_t> candidates;
    candidates.reserve(elements_.size());
    for (std::size_t index = 0; index < elements_.size(); ++index)
    {
        const std::vector<std::size_t> &places = elements_[index].forward.places;
        for (std::size_t place = 0; place < state.marking.size(); ++place)
        {
            candidate_marking[places[place]] = state.marking[place];
        }
        if (candidates.empty() || candidate_marking < best_marking)
        {
            best_marking = candidate_marking;
            candidates.clear();
            candidates.push_back(index);
        }
        else if (candidate_marking == best_marking)
        {
            candidates.push_back(index);
        }
    }

    engine::StateClass best = apply(state, elements_[candidates.front()]);
    std::vector<long long> best_key = orbit_key(best);
    for (std::size_t i = 1; i < candidates.size(); ++i)
    {
        engine::StateClass candidate = apply(state, elements_[candidates[i]]);
        std::vector<long long> candidate_key = orbit_key(candidate);
        if (candidate_key < best_key)
        {
            best = std::move(candidate);
            best_key = std::move(candidate_key);
        }
    }
    best.id = 0;
    return best;
}

engine::StateCanonicalizerFn TaskSymmetry::as_canonicalizer() const
{
    if (!has_nontrivial_group())
    {
        return {};
    }
    return [this](engine::StateClass state) { return canonicalize(std::move(state)); };
}

} // namespace ptpn::passes
