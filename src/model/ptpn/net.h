// =============================================================================
// file: src/model/ptpn/net.h
// Pure mathematical Priority Time Petri Net (PTPN) model and batch builder.
//
// Formal Structure:
//   N = (P, T, Pre, Post, I, Pr, Core, T_S, M_0, Cap, Tie) where:
//     - P, T are finite place and transition sets indexed by PlaceId / TransitionId.
//     - Pre, Post are sparse weighted incidence matrices stored in sorted CSR spans.
//     - I(t) is a validated `TimeInterval` (static firing interval).
//     - Pr(t) is an integer priority (larger value = higher priority).
//     - Core(t) binds t to either a real execution core (`core >= 0`, finite
//       positive parallelism >= 1) or the unlimited control core (`kControlCore = -1`).
//     - T_S / T_NS partitions transitions into suspendable vs non-suspendable.
//
// Core Model Invariants:
//   - Real core parallelism (`core_id >= 0`) MUST be strictly positive (`>= 1`);
//     `parallelism <= 0` is reserved exclusively for `core_id < 0` (`kControlCore`),
//     preventing real cores from accidentally taking the unlimited-concurrency
//     branch in `priority_branches()`.
//   - `Net::fire()` clamps post-place token counts to `place.capacity` for bounded
//     reachability exploration; non-saturating overflows (`saturate == false`) are
//     reported via `non_sat_overflows`.
// =============================================================================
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

/// Pure mathematical Priority Time Petri Net (zero TDG or lowering metadata).
/// Sparse Pre/Post adjacency is stored in contiguous CSR spans for fast firing
/// and minimal memory footprint.
class Net
{
  public:
    Net() = default;

    // --- Construction & Mutation -------------------------------------------

    PlaceId add_place(std::string name, int capacity = 1, bool saturate = false);

    TransitionId add_transition(std::string name, const TimeInterval &interval = TimeInterval(),
                                int priority = kInfTime, int core = kControlCore, bool suspendable = false);

    /// Attaches a synthetic preemption-recovery transition of fixed cost `delta`
    /// (`0 < delta < kInfTime`) to `target_transition`.
    TransitionId add_recovery_transition(std::string name, std::size_t target_transition, int delta, int priority,
                                         int core);

    [[nodiscard]] std::optional<std::size_t> recovery_transition_of(std::size_t target_transition) const noexcept;

    void set_pre_arc(PlaceId place, TransitionId transition, int weight = 1);
    void set_post_arc(TransitionId transition, PlaceId place, int weight = 1);
    void set_arcs(std::span<const ArcSpec> pre_arcs, std::span<const ArcSpec> post_arcs);

    void set_initial_marking(Marking marking);
    void set_initial_marking(PlaceId place, int tokens);

    void set_suspendable(TransitionId transition, bool suspendable);

    /// Configures the execution slot parallelism of `core_id`.
    /// Invariant: real cores (`core_id >= 0`) must have strictly positive
    /// parallelism (`>= 1`); throws `std::invalid_argument` if `core_id >= 0 && parallelism <= 0`
    /// so a real core can never silently enter the unlimited `kControlCore` path.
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

    /// Returns the slot capacity for `core_id`: `0` (unlimited) for `core_id < 0`
    /// (`kControlCore`), or the configured positive parallelism (default `1`) for `core_id >= 0`.
    [[nodiscard]] int parallelism_of_core(int core_id) const noexcept;
    [[nodiscard]] const std::unordered_map<int, int> &core_parallelism() const noexcept
    {
        return core_parallelism_;
    }

    [[nodiscard]] TieMode tie_mode() const noexcept
    {
        return tie_mode_;
    }

    /// Returns true if any transition in this net has an open static firing interval
    /// endpoint (`t.time_interval.has_open_endpoint()`). Downstream verifiers inspect
    /// this flag to detect models subject to closed-integer DBM endpoint contraction.
    [[nodiscard]] bool has_open_intervals() const noexcept;

    // --- Pure Operational Semantics ----------------------------------------

    /// Returns true if all pre-arcs of `transition` are satisfied by `marking`.
    /// Synthetic recovery transitions are never structurally enabled by tokens alone.
    [[nodiscard]] bool is_enabled(std::span<const int> marking, TransitionId transition) const;

    /// Returns true if `candidate` remains persistently enabled across firing `fired`
    /// from `marking` under intermediate-marking semantics (`M_int = M - Pre(., fired)`).
    /// A self-looping fired transition (`candidate == fired`) is always newly enabled.
    [[nodiscard]] bool is_persistently_enabled(std::span<const int> marking, TransitionId fired,
                                               TransitionId candidate) const;

    /// Fires `transition` on `marking`, updating `next = marking - Pre(., t) + Post(t, .)`.
    ///
    /// Capacity-clamping semantics:
    ///   - Whenever a post-place `p` has a finite `capacity != kInfTime` and `next[p] > p.capacity`,
    ///     `next[p]` is clamped to `p.capacity` so symbolic reachability exploration stays bounded.
    ///   - If `p.saturate == true`, clamping is part of the intended saturating-place semantics.
    ///   - If `p.saturate == false`, clamping is only a bounded-exploration projection; every such
    ///     overflowing place is appended to `non_sat_overflows` (when non-null) so verifiers can
    ///     flag a non-saturating overflow hazard.
    [[nodiscard]] Marking fire(std::span<const int> marking, TransitionId transition,
                               std::vector<PlaceId> *non_sat_overflows = nullptr) const;

    /// Checks structural invariants: initial marking length, transition time interval
    /// validity, and positive parallelism for all configured real cores (`core_id >= 0`).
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

/// Batch assembler for constructing a `Net` without intermediate CSR rebuilds.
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

    /// Configures execution slot parallelism for `core_id`.
    /// Throws `std::invalid_argument` if `core_id >= 0 && parallelism <= 0`.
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
