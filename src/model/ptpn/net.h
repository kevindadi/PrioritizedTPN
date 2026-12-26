#ifndef PTPN_MODEL_PTPN_NET_H
#define PTPN_MODEL_PTPN_NET_H

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/ids.h"
#include "model/ptpn/interval.h"

namespace ptpn::petri
{

/// Tie-breaking rule applied when multiple enabled transitions share the same
/// effective priority on a core.
enum class TieMode
{
    Fifo,      // Running transition wins equal-priority ties; admitted jobs precede queued jobs
    Arbitrary, // Enumerate every equal-priority choice
};

TieMode parse_tie_mode(std::string_view value);
std::string to_string(TieMode mode);

/// Petri net place with capacity bound and saturation behavior on token overflow.
struct Place
{
    std::string name;
    int capacity = 1;
    bool saturate = false;
};

/// Petri net transition with static firing interval, priority, core binding,
/// and bipolar suspendability flag (`true` = T_S, `false` = T_NS).
struct Transition
{
    std::string name;
    TimeInterval time_interval;
    int priority = kInfTime;
    int core = kControlCore;
    bool suspendable = false;
    std::optional<std::size_t> recovery_for;
};

/// Weighted incidence entry pairing a place with a transition arc.
struct PlaceArc
{
    PlaceId place;
    int weight = 1;
};

/// Batch arc specification used by `Net::set_arcs` and `NetBuilder`.
struct ArcSpec
{
    PlaceId place;
    TransitionId transition;
    int weight = 1;
};

using Marking = std::vector<int>;

// Pure mathematical Priority Time Petri Net (zero TDG or lowering metadata).
// Sparse Pre/Post adjacency is stored in contiguous CSR spans for fast firing
// and minimal memory footprint.
class Net
{
  public:
    Net() = default;

    // --- Construction & Mutation -------------------------------------------

    PlaceId add_place(std::string name, int capacity = 1, bool saturate = false);

    TransitionId add_transition(std::string name, const TimeInterval &interval = TimeInterval(),
                                int priority = kInfTime, int core = kControlCore, bool suspendable = false);

    TransitionId add_recovery_transition(std::string name, std::size_t target_transition, int delta, int priority,
                                         int core);

    [[nodiscard]] std::optional<std::size_t> recovery_transition_of(std::size_t target_transition) const noexcept;

    void set_pre_arc(PlaceId place, TransitionId transition, int weight = 1);
    void set_post_arc(TransitionId transition, PlaceId place, int weight = 1);
    void set_arcs(std::span<const ArcSpec> pre_arcs, std::span<const ArcSpec> post_arcs);

    void set_initial_marking(Marking marking);
    void set_initial_marking(PlaceId place, int tokens);

    void set_suspendable(TransitionId transition, bool suspendable);
    void set_core_parallelism(int core_id, int parallelism);
    void set_tie_mode(TieMode mode) noexcept
    {
        tie_mode_ = mode;
    }

    // --- Read-only Accessors -----------------------------------------------

    [[nodiscard]] std::size_t num_places() const noexcept
    {
        return places_.size();
    }

    [[nodiscard]] std::size_t num_transitions() const noexcept
    {
        return transitions_.size();
    }

    [[nodiscard]] const std::vector<Place> &places() const noexcept
    {
        return places_;
    }

    [[nodiscard]] const std::vector<Transition> &transitions() const noexcept
    {
        return transitions_;
    }

    [[nodiscard]] const Place &place(PlaceId id) const;
    [[nodiscard]] const Transition &transition(TransitionId id) const;

    [[nodiscard]] const Marking &initial_marking() const noexcept
    {
        return initial_marking_;
    }

    [[nodiscard]] std::span<const PlaceArc> pre_arcs(TransitionId transition) const;
    [[nodiscard]] std::span<const PlaceArc> post_arcs(TransitionId transition) const;

    [[nodiscard]] int pre_weight(PlaceId place, TransitionId transition) const;
    [[nodiscard]] int post_weight(TransitionId transition, PlaceId place) const;

    [[nodiscard]] int parallelism_of_core(int core_id) const noexcept;
    [[nodiscard]] const std::unordered_map<int, int> &core_parallelism() const noexcept
    {
        return core_parallelism_;
    }

    [[nodiscard]] TieMode tie_mode() const noexcept
    {
        return tie_mode_;
    }

    // --- Pure Operational Semantics ----------------------------------------

    /// Returns true if all pre-arcs of `transition` are satisfied by `marking`.
    [[nodiscard]] bool is_enabled(std::span<const int> marking, TransitionId transition) const;

    /// Returns true if `candidate` remains persistently enabled across firing `fired`
    /// from `marking` under intermediate-marking semantics (`M_int = M - Pre(., fired)`).
    /// A self-looping fired transition (`candidate == fired`) is always newly enabled.
    [[nodiscard]] bool is_persistently_enabled(std::span<const int> marking, TransitionId fired,
                                               TransitionId candidate) const;

    /// Fires `transition` on `marking`, clamping places at `capacity`.
    /// Places that overflow with `saturate == false` are recorded in `non_sat_overflows`.
    [[nodiscard]] Marking fire(std::span<const int> marking, TransitionId transition,
                               std::vector<PlaceId> *non_sat_overflows = nullptr) const;

    /// Checks consistency of initial marking length and transition time intervals.
    [[nodiscard]] bool verify_structure() const;
    [[nodiscard]] std::string to_string() const;

  private:
    friend class NetBuilder;

    void rebuild_csr();

    std::vector<Place> places_;
    std::vector<Transition> transitions_;
    Marking initial_marking_;

    // Mutable authoring lists kept sorted by PlaceId per transition; mirrored into
    // flat CSR spans whenever arcs are updated.
    std::vector<std::vector<PlaceArc>> raw_pre_;
    std::vector<std::vector<PlaceArc>> raw_post_;

    std::vector<std::size_t> pre_offsets_{0};
    std::vector<PlaceArc> pre_entries_;
    std::vector<std::size_t> post_offsets_{0};
    std::vector<PlaceArc> post_entries_;

    std::unordered_map<int, int> core_parallelism_;
    std::unordered_map<std::size_t, std::size_t> recovery_by_target_;
    TieMode tie_mode_ = TieMode::Fifo;
};

// Batch assembler for constructing a Net without intermediate CSR rebuilds.
class NetBuilder
{
  public:
    PlaceId add_place(std::string name, int capacity = 1, bool saturate = false, int initial_tokens = 0);
    TransitionId add_transition(std::string name, const TimeInterval &interval = TimeInterval(),
                                int priority = kInfTime, int core = kControlCore, bool suspendable = false);

    TransitionId add_recovery_transition(std::string name, std::size_t target_transition, int delta, int priority,
                                         int core);

    [[nodiscard]] std::optional<std::size_t> recovery_transition_of(std::size_t target_transition) const noexcept;

    void add_pre_arc(PlaceId place, TransitionId transition, int weight = 1);
    void add_post_arc(TransitionId transition, PlaceId place, int weight = 1);
    void set_initial_marking(PlaceId place, int tokens);
    void set_suspendable(TransitionId transition, bool suspendable);
    void set_core_parallelism(int core_id, int parallelism);
    void set_tie_mode(TieMode mode) noexcept;

    [[nodiscard]] PlaceId find_or_check_place(PlaceId id) const
    {
        return id;
    }

    [[nodiscard]] std::size_t num_places() const noexcept
    {
        return places_.size();
    }

    [[nodiscard]] std::size_t num_transitions() const noexcept
    {
        return transitions_.size();
    }

    [[nodiscard]] Net build();

  private:
    std::vector<Place> places_;
    std::vector<Transition> transitions_;
    Marking initial_marking_;
    std::vector<ArcSpec> pre_arcs_;
    std::vector<ArcSpec> post_arcs_;
    std::unordered_map<int, int> core_parallelism_;
    std::unordered_map<std::size_t, std::size_t> recovery_by_target_;
    TieMode tie_mode_ = TieMode::Fifo;
};

} // namespace ptpn::petri

#endif // PTPN_MODEL_PTPN_NET_H
