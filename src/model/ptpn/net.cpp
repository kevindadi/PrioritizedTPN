// =============================================================================
// file: src/model/ptpn/net.cpp
// Implementation of `ptpn::petri::Net` and `ptpn::petri::NetBuilder`:
//   - Sorted sparse CSR incidence management (`pre_arcs`, `post_arcs`)
//   - Real-core parallelism validation (`core_id >= 0 => parallelism >= 1`)
//   - Pure Petri net enabling, intermediate-marking persistence, and
//     capacity-clamped firing with non-saturating overflow recording.
// =============================================================================
#include "model/ptpn/net.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace ptpn::petri
{

TieMode parse_tie_mode(std::string_view value)
{
    if (value == "arbitrary")
    {
        return TieMode::Arbitrary;
    }
    return TieMode::Fifo;
}

std::string to_string(TieMode mode)
{
    switch (mode)
    {
    case TieMode::Arbitrary:
        return "arbitrary";
    case TieMode::Fifo:
    default:
        return "fifo";
    }
}

namespace
{

void upsert_arc(std::vector<PlaceArc> &list, PlaceId place, int weight)
{
    auto it =
        std::lower_bound(list.begin(), list.end(), place, [](const PlaceArc &arc, PlaceId p) { return arc.place < p; });
    if (it != list.end() && it->place == place)
    {
        if (weight <= 0)
        {
            list.erase(it);
        }
        else
        {
            it->weight = weight;
        }
        return;
    }
    if (weight > 0)
    {
        list.insert(it, PlaceArc{place, weight});
    }
}

int lookup_arc_weight(std::span<const PlaceArc> arcs, PlaceId place)
{
    auto it =
        std::lower_bound(arcs.begin(), arcs.end(), place, [](const PlaceArc &arc, PlaceId p) { return arc.place < p; });
    return (it != arcs.end() && it->place == place) ? it->weight : 0;
}

} // namespace

PlaceId Net::add_place(std::string name, int capacity, bool saturate)
{
    places_.push_back(Place{std::move(name), capacity, saturate});
    initial_marking_.push_back(0);
    return PlaceId{places_.size() - 1};
}

TransitionId Net::add_transition(std::string name, const TimeInterval &interval, int priority, int core,
                                 bool suspendable)
{
    transitions_.push_back(Transition{std::move(name), interval, priority, core, suspendable, std::nullopt});
    raw_pre_.emplace_back();
    raw_post_.emplace_back();
    pre_offsets_.push_back(pre_entries_.size());
    post_offsets_.push_back(post_entries_.size());
    return TransitionId{transitions_.size() - 1};
}

TransitionId Net::add_recovery_transition(std::string name, std::size_t target_transition, int delta, int priority,
                                          int core)
{
    if (target_transition >= transitions_.size())
    {
        throw std::out_of_range("Invalid target transition index for recovery transition");
    }
    if (transitions_[target_transition].recovery_for.has_value())
    {
        throw std::invalid_argument("Cannot attach a recovery transition to another recovery transition");
    }
    if (recovery_by_target_.contains(target_transition))
    {
        throw std::invalid_argument("Target transition already has a recovery transition");
    }
    if (delta <= 0 || delta == kInfTime)
    {
        throw std::invalid_argument("Recovery cost delta must be finite and positive");
    }
    const std::size_t rec_idx = transitions_.size();
    transitions_.push_back(
        Transition{std::move(name), TimeInterval(delta, delta), priority, core, true, target_transition});
    raw_pre_.emplace_back();
    raw_post_.emplace_back();
    pre_offsets_.push_back(pre_entries_.size());
    post_offsets_.push_back(post_entries_.size());
    recovery_by_target_[target_transition] = rec_idx;
    return TransitionId{rec_idx};
}

std::optional<std::size_t> Net::recovery_transition_of(std::size_t target_transition) const noexcept
{
    const auto it = recovery_by_target_.find(target_transition);
    if (it == recovery_by_target_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

void Net::set_pre_arc(PlaceId place, TransitionId transition, int weight)
{
    if (place.index() >= places_.size() || transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid place or transition index");
    }
    if (weight < 0)
    {
        throw std::invalid_argument("Arc weight cannot be negative");
    }
    upsert_arc(raw_pre_[transition.index()], place, weight);
    rebuild_csr();
}

void Net::set_post_arc(TransitionId transition, PlaceId place, int weight)
{
    if (transition.index() >= transitions_.size() || place.index() >= places_.size())
    {
        throw std::out_of_range("Invalid transition or place index");
    }
    if (weight < 0)
    {
        throw std::invalid_argument("Arc weight cannot be negative");
    }
    upsert_arc(raw_post_[transition.index()], place, weight);
    rebuild_csr();
}

void Net::set_arcs(std::span<const ArcSpec> pre_arcs, std::span<const ArcSpec> post_arcs)
{
    for (const ArcSpec &arc : pre_arcs)
    {
        if (arc.place.index() >= places_.size() || arc.transition.index() >= transitions_.size())
        {
            throw std::out_of_range("Invalid place or transition index");
        }
        if (arc.weight <= 0)
        {
            throw std::invalid_argument("Arc weight must be positive");
        }
        upsert_arc(raw_pre_[arc.transition.index()], arc.place, arc.weight);
    }
    for (const ArcSpec &arc : post_arcs)
    {
        if (arc.transition.index() >= transitions_.size() || arc.place.index() >= places_.size())
        {
            throw std::out_of_range("Invalid transition or place index");
        }
        if (arc.weight <= 0)
        {
            throw std::invalid_argument("Arc weight must be positive");
        }
        upsert_arc(raw_post_[arc.transition.index()], arc.place, arc.weight);
    }
    rebuild_csr();
}

void Net::set_initial_marking(Marking marking)
{
    if (marking.size() != places_.size())
    {
        throw std::invalid_argument("Marking size must match number of places");
    }
    for (const int tokens : marking)
    {
        if (tokens < 0)
        {
            throw std::invalid_argument("Token count cannot be negative");
        }
    }
    initial_marking_ = std::move(marking);
}

void Net::set_initial_marking(PlaceId place, int tokens)
{
    if (place.index() >= places_.size())
    {
        throw std::out_of_range("Invalid place index");
    }
    if (tokens < 0)
    {
        throw std::invalid_argument("Token count cannot be negative");
    }
    initial_marking_[place.index()] = tokens;
}

void Net::set_suspendable(TransitionId transition, bool suspendable)
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    transitions_[transition.index()].suspendable = suspendable;
}

void Net::set_core_parallelism(int core_id, int parallelism)
{
    // Real cores (core_id >= 0) must have strictly positive slot capacity;
    // capacity <= 0 is reserved exclusively for kControlCore (core_id < 0) so
    // priority_branches() never treats a misconfigured real core as unlimited.
    if (core_id >= 0 && parallelism <= 0)
    {
        throw std::invalid_argument("Core parallelism for real cores (core_id >= 0) must be positive");
    }
    core_parallelism_[core_id] = parallelism;
}

const Place &Net::place(PlaceId id) const
{
    if (id.index() >= places_.size())
    {
        throw std::out_of_range("Invalid place index");
    }
    return places_[id.index()];
}

const Transition &Net::transition(TransitionId id) const
{
    if (id.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    return transitions_[id.index()];
}

std::span<const PlaceArc> Net::pre_arcs(TransitionId transition) const
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    const std::size_t begin = pre_offsets_[transition.index()];
    const std::size_t end = pre_offsets_[transition.index() + 1];
    return std::span<const PlaceArc>(pre_entries_.data() + begin, end - begin);
}

std::span<const PlaceArc> Net::post_arcs(TransitionId transition) const
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    const std::size_t begin = post_offsets_[transition.index()];
    const std::size_t end = post_offsets_[transition.index() + 1];
    return std::span<const PlaceArc>(post_entries_.data() + begin, end - begin);
}

int Net::pre_weight(PlaceId place, TransitionId transition) const
{
    return lookup_arc_weight(pre_arcs(transition), place);
}

int Net::post_weight(TransitionId transition, PlaceId place) const
{
    return lookup_arc_weight(post_arcs(transition), place);
}

int Net::parallelism_of_core(int core_id) const noexcept
{
    if (core_id < 0)
    {
        return 0;
    }
    const auto it = core_parallelism_.find(core_id);
    return it == core_parallelism_.end() ? 1 : it->second;
}

bool Net::has_open_intervals() const noexcept
{
    return std::any_of(transitions_.begin(), transitions_.end(),
                       [](const Transition &t) { return t.time_interval.has_open_endpoint(); });
}

bool Net::is_enabled(std::span<const int> marking, TransitionId transition) const
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    if (marking.size() != places_.size())
    {
        throw std::invalid_argument("Marking size must match number of places");
    }
    if (transitions_[transition.index()].recovery_for.has_value())
    {
        return false;
    }
    for (const PlaceArc &arc : pre_arcs(transition))
    {
        if (marking[arc.place.index()] < arc.weight)
        {
            return false;
        }
    }
    return true;
}

bool Net::is_persistently_enabled(std::span<const int> marking, TransitionId fired, TransitionId candidate) const
{
    if (fired.index() >= transitions_.size() || candidate.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    if (marking.size() != places_.size())
    {
        throw std::invalid_argument("Marking size must match number of places");
    }
    if (candidate == fired)
    {
        return false;
    }
    TransitionId check_t = candidate;
    if (const std::optional<std::size_t> rec_target = transitions_[candidate.index()].recovery_for;
        rec_target.has_value())
    {
        if (*rec_target == fired.index())
        {
            return false;
        }
        check_t = TransitionId{*rec_target};
    }
    const auto fired_pre = pre_arcs(fired);
    for (const PlaceArc &arc : pre_arcs(check_t))
    {
        const int consumed = lookup_arc_weight(fired_pre, arc.place);
        if (marking[arc.place.index()] - consumed < arc.weight)
        {
            return false;
        }
    }
    return true;
}

Marking Net::fire(std::span<const int> marking, TransitionId transition, std::vector<PlaceId> *non_sat_overflows) const
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    if (!transitions_[transition.index()].recovery_for.has_value() && !is_enabled(marking, transition))
    {
        throw std::runtime_error("Transition is not enabled");
    }
    if (marking.size() != places_.size())
    {
        throw std::invalid_argument("Marking size must match number of places");
    }

    Marking next(marking.begin(), marking.end());
    for (const PlaceArc &arc : pre_arcs(transition))
    {
        next[arc.place.index()] -= arc.weight;
    }
    for (const PlaceArc &arc : post_arcs(transition))
    {
        const std::size_t p_idx = arc.place.index();
        next[p_idx] += arc.weight;
        const Place &p = places_[p_idx];
        if (p.capacity != kInfTime && next[p_idx] > p.capacity)
        {
            // Capacity-clamping semantics: always clamp `next[p_idx]` to `p.capacity`
            // so bounded state-class exploration stays finite; when `p.saturate == false`,
            // record the overflowing place in `non_sat_overflows` so callers can report a
            // non-saturating overflow hazard instead of silently treating clamping as exact.
            if (!p.saturate && non_sat_overflows != nullptr)
            {
                non_sat_overflows->push_back(arc.place);
            }
            next[p_idx] = p.capacity;
        }
    }
    return next;
}

bool Net::verify_structure() const
{
    if (initial_marking_.size() != places_.size())
    {
        return false;
    }
    for (const Transition &t : transitions_)
    {
        if (!t.time_interval.is_valid())
        {
            return false;
        }
    }
    for (const auto &[core_id, parallelism] : core_parallelism_)
    {
        if (core_id >= 0 && parallelism <= 0)
        {
            return false;
        }
    }
    return true;
}

std::string Net::to_string() const
{
    std::ostringstream oss;
    oss << "=== PTPN Net ===\n";
    oss << "Places (" << places_.size() << "):\n";
    for (std::size_t i = 0; i < places_.size(); ++i)
    {
        oss << "  P" << i << ": " << places_[i].name
            << " [capacity=" << (places_[i].capacity == kInfTime ? "∞" : std::to_string(places_[i].capacity))
            << ", tokens=" << initial_marking_[i] << "]\n";
    }

    oss << "\nTransitions (" << transitions_.size() << "):\n";
    for (std::size_t i = 0; i < transitions_.size(); ++i)
    {
        oss << "  T" << i << ": " << transitions_[i].name << " [time=" << transitions_[i].time_interval.to_string()
            << ", priority=" << transitions_[i].priority << ", core=" << transitions_[i].core
            << ", suspendable=" << (transitions_[i].suspendable ? "yes" : "no") << "]\n";
    }

    oss << "\nArcs:\n";
    for (std::size_t t = 0; t < transitions_.size(); ++t)
    {
        for (const PlaceArc &arc : pre_arcs(TransitionId{t}))
        {
            oss << "  P" << arc.place.index() << " -> T" << t << " (w=" << arc.weight << ")\n";
        }
        for (const PlaceArc &arc : post_arcs(TransitionId{t}))
        {
            oss << "  T" << t << " -> P" << arc.place.index() << " (w=" << arc.weight << ")\n";
        }
    }
    return oss.str();
}

void Net::rebuild_csr()
{
    const std::size_t nt = transitions_.size();
    pre_offsets_.assign(nt + 1, 0);
    post_offsets_.assign(nt + 1, 0);

    std::size_t pre_total = 0;
    std::size_t post_total = 0;
    for (std::size_t t = 0; t < nt; ++t)
    {
        pre_total += raw_pre_[t].size();
        post_total += raw_post_[t].size();
        pre_offsets_[t + 1] = pre_total;
        post_offsets_[t + 1] = post_total;
    }

    pre_entries_.clear();
    pre_entries_.reserve(pre_total);
    post_entries_.clear();
    post_entries_.reserve(post_total);

    for (std::size_t t = 0; t < nt; ++t)
    {
        pre_entries_.insert(pre_entries_.end(), raw_pre_[t].begin(), raw_pre_[t].end());
        post_entries_.insert(post_entries_.end(), raw_post_[t].begin(), raw_post_[t].end());
    }
}

PlaceId NetBuilder::add_place(std::string name, int capacity, bool saturate, int initial_tokens)
{
    if (initial_tokens < 0)
    {
        throw std::invalid_argument("Initial token count cannot be negative");
    }
    places_.push_back(Place{std::move(name), capacity, saturate});
    initial_marking_.push_back(initial_tokens);
    return PlaceId{places_.size() - 1};
}

TransitionId NetBuilder::add_transition(std::string name, const TimeInterval &interval, int priority, int core,
                                        bool suspendable)
{
    transitions_.push_back(Transition{std::move(name), interval, priority, core, suspendable, std::nullopt});
    return TransitionId{transitions_.size() - 1};
}

TransitionId NetBuilder::add_recovery_transition(std::string name, std::size_t target_transition, int delta,
                                                 int priority, int core)
{
    if (target_transition >= transitions_.size())
    {
        throw std::out_of_range("Invalid target transition index for recovery transition");
    }
    if (transitions_[target_transition].recovery_for.has_value())
    {
        throw std::invalid_argument("Cannot attach a recovery transition to another recovery transition");
    }
    if (recovery_by_target_.contains(target_transition))
    {
        throw std::invalid_argument("Target transition already has a recovery transition");
    }
    if (delta <= 0 || delta == kInfTime)
    {
        throw std::invalid_argument("Recovery cost delta must be finite and positive");
    }
    const std::size_t rec_idx = transitions_.size();
    transitions_.push_back(
        Transition{std::move(name), TimeInterval(delta, delta), priority, core, true, target_transition});
    recovery_by_target_[target_transition] = rec_idx;
    return TransitionId{rec_idx};
}

std::optional<std::size_t> NetBuilder::recovery_transition_of(std::size_t target_transition) const noexcept
{
    const auto it = recovery_by_target_.find(target_transition);
    if (it == recovery_by_target_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

void NetBuilder::add_pre_arc(PlaceId place, TransitionId transition, int weight)
{
    pre_arcs_.push_back(ArcSpec{place, transition, weight});
}

void NetBuilder::add_post_arc(TransitionId transition, PlaceId place, int weight)
{
    post_arcs_.push_back(ArcSpec{place, transition, weight});
}

void NetBuilder::set_initial_marking(PlaceId place, int tokens)
{
    if (place.index() >= initial_marking_.size())
    {
        throw std::out_of_range("Invalid place index");
    }
    if (tokens < 0)
    {
        throw std::invalid_argument("Token count cannot be negative");
    }
    initial_marking_[place.index()] = tokens;
}

void NetBuilder::set_suspendable(TransitionId transition, bool suspendable)
{
    if (transition.index() >= transitions_.size())
    {
        throw std::out_of_range("Invalid transition index");
    }
    transitions_[transition.index()].suspendable = suspendable;
}

void NetBuilder::set_core_parallelism(int core_id, int parallelism)
{
    if (core_id >= 0 && parallelism <= 0)
    {
        throw std::invalid_argument("Core parallelism for real cores (core_id >= 0) must be positive");
    }
    core_parallelism_[core_id] = parallelism;
}

void NetBuilder::set_tie_mode(TieMode mode) noexcept
{
    tie_mode_ = mode;
}

Net NetBuilder::build()
{
    Net net;
    net.places_ = std::move(places_);
    net.transitions_ = std::move(transitions_);
    net.initial_marking_ = std::move(initial_marking_);
    net.raw_pre_.resize(net.transitions_.size());
    net.raw_post_.resize(net.transitions_.size());
    net.core_parallelism_ = std::move(core_parallelism_);
    net.recovery_by_target_ = std::move(recovery_by_target_);
    net.tie_mode_ = tie_mode_;
    net.set_arcs(pre_arcs_, post_arcs_);
    return net;
}

} // namespace ptpn::petri
