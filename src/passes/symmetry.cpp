#include "passes/symmetry.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>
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
    if (const lower::CoreTraceInfo *ci = trace.core_info(core))
    {
        oss << ":t=" << ci->type << ":sp=" << ci->speed << ":pc=" << ci->preemption_cost;
    }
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
        << ";dl=" << task.deadline << ";pc=" << task.preemption_cost << ";isr=" << yes_no(task.is_isr)
        << ";ip=" << task.irq_priority << ";mk=" << yes_no(task.maskable) << ";ns=" << yes_no(task.nested)
        << ";im=" << task.irq_masked_transitions.size() << ":" << task.irq_mask_hold_places.size();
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

class SwapBuilder
{
  public:
    SwapBuilder(const petri::Net &net, const lower::LoweringTrace &trace, std::size_t left, std::size_t right)
        : net_(net), trace_(trace), left_(left), right_(right), num_places_(net.num_places()),
          num_transitions_(net.num_transitions()), place_map_(num_places_), transition_map_(num_transitions_),
          place_fixed_(num_places_, 0), transition_fixed_(num_transitions_, 0)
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
            if (!assign_place(lt.all_places[i].index(), rt.all_places[i].index()))
            {
                return std::nullopt;
            }
        }
        for (std::size_t i = 0; i < lt.all_transitions.size(); ++i)
        {
            if (!assign_transition(lt.all_transitions[i].index(), rt.all_transitions[i].index()))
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
        if (!verify_permutation(net_, trace_, permutation))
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

    [[nodiscard]] static bool verify_permutation(const petri::Net &net, const lower::LoweringTrace &trace,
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
                const int pc1 = ci ? ci->preemption_cost : -1;
                const int pc2 = ici ? ici->preemption_cost : -1;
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

TaskSymmetry::TaskSymmetry(const petri::Net &net, const lower::LoweringTrace &trace) : net_(net)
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

    std::set<std::string> chain_tasks;
    for (const lower::ChainTrace &chain : trace.chains)
    {
        for (const std::string &task_name : chain.tasks)
        {
            chain_tasks.insert(task_name);
        }
    }
    for (const lower::ChannelTrace &ch : trace.channels)
    {
        chain_tasks.insert(ch.source);
        chain_tasks.insert(ch.target);
    }
    for (const lower::DataEdgeTrace &de : trace.data_edges)
    {
        if (de.commit_transition.has_value())
        {
            chain_tasks.insert(de.source);
            chain_tasks.insert(de.target);
        }
    }

    std::map<std::string, std::vector<std::size_t>> by_signature;
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        if (chain_tasks.contains(tasks[i].trace->name))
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

    std::vector<std::pair<NetPermutation, std::pair<std::size_t, std::size_t>>> candidate_generators;
    for (const std::vector<std::size_t> &group : candidate_groups)
    {
        const std::size_t size = group.size();
        std::vector<std::vector<std::optional<NetPermutation>>> admissible(
            size, std::vector<std::optional<NetPermutation>>(size));
        for (std::size_t i = 0; i < size; ++i)
        {
            for (std::size_t j = i + 1; j < size; ++j)
            {
                SwapBuilder builder(net_, trace, group[i], group[j]);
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
                candidate_generators.emplace_back(*admissible[left][right],
                                                  std::make_pair(group[left], group[right]));
            }
        }
    }

    if (candidate_generators.empty())
    {
        return;
    }

    std::vector<NetPermutation> accepted_generators;
    std::vector<std::pair<std::size_t, std::size_t>> accepted_edges;
    for (const auto &[generator, edge] : candidate_generators)
    {
        accepted_generators.push_back(generator);
        std::vector<SymmetryGroupElement> closed = close_group(identity, accepted_generators);
        if (closed.empty())
        {
            accepted_generators.pop_back();
            continue;
        }
        elements_ = std::move(closed);
        accepted_edges.push_back(edge);
    }

    DisjointSet classes(tasks.size());
    for (const auto &[left, right] : accepted_edges)
    {
        classes.unite(left, right);
    }
    std::map<std::size_t, std::vector<std::string>> group_names;
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        group_names[classes.find(i)].push_back(tasks[i].trace->name);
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

    const bool include_release_clocks =
        std::any_of(state.clock_vars.begin(), state.clock_vars.end(),
                    [](const engine::ClockVar &var) { return var.kind == engine::ClockKind::Release; });
    const bool include_laxity_clocks =
        std::any_of(state.clock_vars.begin(), state.clock_vars.end(),
                    [](const engine::ClockVar &var) { return var.kind == engine::ClockKind::Laxity; });
    if (include_release_clocks || include_laxity_clocks || state.observer_phase != 0)
    {
        return state;
    }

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
