// ============================================================================
// Module: engine/explorer.h
// Role:   Pure symbolic State-Class Graph (SCG) reachability explorer over
//         `petri::Net` with pluggable `ISchedulerRule`, `JobClockProbe`s,
//         symmetry canonicalizer, k-extrapolation (stopwatch-aware), zone
//         merging, response-dominance pruning, horizon pruning, and sound
//         early stop-on-miss / certified-deadlock detection.
// Invariants:
//   - Every DBM constructed by `StateClassExplorer` populates
//     `zone.frozen_clocks()` with the exact set of rate-0 stopwatch clocks
//     (suspended/waiting execution clocks and actively executing laxity clocks).
//   - Per-core job-clock allocation masks restrict Release/Laxity clocks to
//     non-ISR tasks on cores whose policy requires them (or focused observation).
// ============================================================================

#ifndef PTPN_ENGINE_EXPLORER_H
#define PTPN_ENGINE_EXPLORER_H

#include <ankerl/unordered_dense.h>
#include <chrono>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/semantics.h"
#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "model/ptpn/net.h"

namespace ptpn::engine
{

/// Zone deduplication / canonicalization strategy for symbolic state classes.
/// `Equality` performs exact DBM matching; `MaxLowerBound` and `Intersection`
/// currently share sound zone-inclusion deduplication (`cand ⊆ existing`).
enum class CanonicalizationMode
{
    Equality,
    MaxLowerBound,
    Intersection,
};

/// Reachability graph reduction mode inside the symbolic explorer.
enum class ReductionMode
{
    None,
    UpperBound,
};

/// Wall-clock and resident-memory safety caps for bounded exploration.
struct ResourceBudget
{
    std::optional<double> timeout_seconds;
    std::optional<std::size_t> max_memory_mb;
};

using StateCanonicalizerFn = std::function<StateClass(StateClass)>;

/// Configuration options controlling state-class exploration, canonicalization,
/// zone merging, extrapolation, horizon pruning, and deadline-miss early stopping.
struct ExplorationConfig
{
    CanonicalizationMode canonicalization = CanonicalizationMode::Equality;
    ReductionMode reduction = ReductionMode::None;
    bool extrapolation = false;
    bool project_suspension_clocks = true;
    std::vector<std::size_t> suspension_observer_transitions;
    std::optional<int> time_horizon;
    bool completion_observation = false;
    bool saturate_observation = true;
    std::size_t response_dominance_task = NO_TASK;
    bool stop_on_miss = false;
    std::size_t max_states = std::numeric_limits<std::size_t>::max();
    ResourceBudget budget;
};

// Pure symbolic state-class reachability explorer over petri::Net.
// Zero knowledge of TDG, LoweringTrace, or specific reduction passes; accepts
// optional JobClockProbes, an ISchedulerRule, and a StateCanonicalizerFn hook.
class StateClassExplorer
{
  public:
    explicit StateClassExplorer(const petri::Net &net, ExplorationConfig config = {},
                                std::unique_ptr<ISchedulerRule> rule = nullptr, std::vector<JobClockProbe> probes = {},
                                StateCanonicalizerFn canonicalizer = {});

    void set_firing_rule(std::unique_ptr<ISchedulerRule> rule);
    void set_probes(std::vector<JobClockProbe> probes);
    void set_canonicalizer(StateCanonicalizerFn canonicalizer);

    void set_canonicalization_mode(CanonicalizationMode mode);
    [[nodiscard]] CanonicalizationMode canonicalization_mode() const noexcept
    {
        return config_.canonicalization;
    }

    void set_reduction_mode(ReductionMode mode);
    [[nodiscard]] ReductionMode reduction_mode() const noexcept
    {
        return config_.reduction;
    }

    void set_extrapolation(bool enabled);
    [[nodiscard]] bool extrapolation() const noexcept
    {
        return config_.extrapolation;
    }
    [[nodiscard]] int extrapolation_bound() const noexcept
    {
        return extrapolation_k_;
    }

    void set_suspension_clock_projection(bool enabled);
    [[nodiscard]] bool suspension_clock_projection() const noexcept
    {
        return config_.project_suspension_clocks;
    }

    void set_time_horizon(int horizon);
    [[nodiscard]] bool has_time_horizon() const noexcept
    {
        return config_.time_horizon.has_value();
    }
    [[nodiscard]] int time_horizon() const noexcept
    {
        return config_.time_horizon.value_or(0);
    }

    void set_resource_budget(ResourceBudget budget);
    void set_completion_observation(bool enabled, bool saturate = true);
    void set_response_dominance(std::size_t probe_ordinal);
    void set_response_dominance_by_name(std::string_view task_name);

    [[nodiscard]] bool completion_observation() const noexcept
    {
        return config_.completion_observation;
    }
    [[nodiscard]] bool observation_active() const noexcept;

    void set_stop_on_miss(bool enabled) noexcept
    {
        config_.stop_on_miss = enabled;
    }
    [[nodiscard]] bool stop_on_miss() const noexcept
    {
        return config_.stop_on_miss;
    }

    std::size_t build(std::size_t max_states = std::numeric_limits<std::size_t>::max());

    [[nodiscard]] const ZoneGraph &graph() const noexcept
    {
        return graph_;
    }
    [[nodiscard]] ZoneGraph &graph() noexcept
    {
        return graph_;
    }

    [[nodiscard]] SCVertex initial_vertex() const noexcept
    {
        return initial_vertex_;
    }
    [[nodiscard]] const std::vector<SCVertex> &initial_vertices() const noexcept
    {
        return initial_vertices_;
    }

    [[nodiscard]] std::vector<StateClass> compute_initial_classes();
    [[nodiscard]] StateClass compute_initial_class();

    [[nodiscard]] StateClass time_elapse(const StateClass &state) const;
    [[nodiscard]] bool is_firable(const StateClass &elapsed, std::size_t t) const;
    bool fire(const StateClass &elapsed, std::size_t t, StateClass &successor) const;
    [[nodiscard]] std::vector<StateClass> fire_all(const StateClass &elapsed, std::size_t t) const;

    struct Statistics
    {
        std::size_t total_states = 0;
        std::size_t total_transitions = 0;
        std::size_t dedup_hits = 0;
        std::size_t zone_merges = 0;
        std::size_t merged_states = 0;
        std::size_t response_dominated = 0;
        bool truncated = false;
        bool budget_exhausted = false;
        std::string budget_reason;
        std::size_t horizon_pruned_states = 0;
        bool horizon_truncated = false;
        bool stopped_on_miss = false;
        std::optional<SCVertex> certified_deadlock_vertex;
        std::vector<PlaceId> overflowed_places;
    };

    [[nodiscard]] const Statistics &statistics() const noexcept
    {
        return stats_;
    }

    [[nodiscard]] const std::vector<JobClockProbe> &probes() const noexcept
    {
        return probes_;
    }

  private:
    const petri::Net &net_;
    ExplorationConfig config_;
    std::unique_ptr<ISchedulerRule> firing_rule_;
    std::vector<JobClockProbe> probes_;
    StateCanonicalizerFn canonicalizer_;

    ZoneGraph graph_;
    SCVertex initial_vertex_ = 0;
    std::vector<SCVertex> initial_vertices_;
    Statistics stats_;

    std::chrono::steady_clock::time_point build_start_{};
    std::size_t budget_check_counter_ = 0;
    int extrapolation_k_ = -1;
    std::vector<char> task_overlapped_;
    std::size_t next_id_ = 0;

    mutable std::vector<int> execution_task_of_transition_;
    mutable bool execution_task_valid_ = false;
    mutable std::vector<PlaceId> overflow_scratch_;
    mutable std::vector<char> overflow_flags_;
    std::vector<char> response_upstream_places_;
    std::vector<SCVertex> bfs_parent_vertex_;
    std::vector<std::size_t> bfs_parent_transition_;

    ankerl::unordered_dense::map<std::uint32_t, std::vector<SCVertex>> vertices_by_layout_;
    ankerl::unordered_dense::map<std::size_t, std::vector<SCVertex>> vertices_by_hash_;
    ankerl::unordered_dense::set<SCVertex> merge_targets_;

    [[nodiscard]] int effective_earliest(std::size_t transition) const;
    [[nodiscard]] int effective_latest(std::size_t transition) const;
    [[nodiscard]] bool response_dominated(const StateClass &state, std::uint32_t layout_id) const;
    [[nodiscard]] bool resource_budget_exhausted();
    [[nodiscard]] bool include_release_clocks() const noexcept;
    [[nodiscard]] bool job_clock_layout() const noexcept;
    [[nodiscard]] int observation_cap(std::size_t task) const;
    [[nodiscard]] int observe_completion(const StateClass &elapsed, std::size_t transition,
                                         std::span<const int> target_marking) const;
    [[nodiscard]] const std::vector<int> &execution_task_of_transition() const;
    [[nodiscard]] int laxity_reset_value(std::size_t task) const;

    void recompute_sets(StateClass &state, const TransitionSet &active) const;
    void recompute_sets(StateClass &state, const TransitionSet &struct_enabled, const TransitionSet &active) const;
    void build_layout(StateClass &state) const;
    /// Computes the sorted DBM clock indices that are frozen (rate 0) in `state`:
    /// every `Execution` clock not in `priority_enabled` and every `Laxity` clock
    /// whose task is currently executing on its core.
    [[nodiscard]] std::vector<std::size_t> compute_frozen_clocks(const StateClass &state) const;
    /// Returns true if any transition in `net_` can freeze a positive execution clock.
    [[nodiscard]] bool has_stopwatch_transitions() const noexcept;
    [[nodiscard]] DBM build_initial_zone(const StateClass &state) const;
    void build_successor_zone(StateClass &successor, const DBM &fired, const StateClass &source,
                              std::size_t fired_transition) const;
    void force_completed_transitions(StateClass &state) const;
    void canonicalize_state(StateClass &state) const;

    [[nodiscard]] bool find_match(const StateClass &state, std::uint32_t layout_id, std::size_t zone_hash,
                                  SCVertex &match) const;
    SCVertex add_state(StateClass state, std::optional<std::uint32_t> known_layout_id = std::nullopt,
                       std::optional<std::size_t> known_zone_hash = std::nullopt);
    [[nodiscard]] std::size_t hash_state_with_layout(std::uint32_t layout_id, const DBM &zone) const noexcept;
    void record_task_overlap(std::span<const int> marking);
    [[nodiscard]] bool check_stop_on_miss_edge(SCVertex source_vertex, const StateClass &source, std::size_t transition,
                                               std::span<const int> target_marking, int observed_response) const;
    [[nodiscard]] bool response_focus_reachable(const StateClass &state) const;
    [[nodiscard]] bool has_work_remaining(SCVertex v) const;

    struct ExpansionRecord
    {
        SCVertex target;
        FiringEdge edge;
        bool is_new;
    };
    struct ExpandResult
    {
        std::vector<ExpansionRecord> records;
        bool pruned_by_dominance = false;
    };
    ExpandResult expand_vertex(SCVertex source, std::size_t max_states);
};

} // namespace ptpn::engine

#endif // PTPN_ENGINE_EXPLORER_H
