/// @file path_witness_lp.h
/// @brief Exact polyhedral continuous-time path LP verification over P-TPN ZoneGraphs.
///
/// Stopwatch DBMs over-approximate linear relations of the form
/// `sum(d_i) == c` across preempted/frozen clocks (e.g., jitter cancellation).
/// This module formulates exact linear programs over step dwell durations
/// `d_0, ..., d_{m-1} >= 0` and entry zone variables to:
/// 1. Compute exact continuous `[min_response, max_response]` along a symbolic
///    SCG path (`solve_scg_window_lp`), recovering exact polyhedral WCRT/BCRT.
/// 2. Certify repeatable positive-time periodic starvation/non-completion cycles
///    via fixed-point clock equality + 3-unroll concrete replay
///    (`solve_scg_periodic_cycle_lp`, `verify_periodic_cycle_replay`).
/// 3. Certify continuous post-service suspension episodes and distinguish
///    achievable maxima from strict suprema (`solve_scg_suspension_episode_lp`).
///
/// Fail-closed contract: every LP result struct carries `bool solver_error`.
/// When `solver_error == true`, HiGHS returned a non-conclusive status (limit,
/// numerical/solve error, etc.) and callers MUST NOT treat `feasible == false`
/// or `certified == false` as a proof of infeasibility.

#ifndef PTPN_VERIFY_PATH_WITNESS_LP_H
#define PTPN_VERIFY_PATH_WITNESS_LP_H

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::verify
{

/// Result of a continuous path-timing LP query (`verify_path_timing_lp` or `solve_scg_window_lp`).
struct PathTimingResult
{
    bool feasible = false;
    bool unbounded = false;
    bool solver_error = false; ///< True iff HiGHS failed to reach a conclusive optimal/infeasible/unbounded status.
    double min_response = 0.0;
    double max_response = 0.0;
    // Solved step durations d_0, ..., d_{m-1} matching the max-response LP
    // (or min-response if max is unbounded).
    std::vector<double> step_durations;
};

/// One symbolic edge `(source_compact_id --transition_id--> target_compact_id)` in a ZoneGraph path.
struct ScgPathStep
{
    std::size_t source_compact_id = 0;
    std::size_t target_compact_id = 0;
    std::size_t transition_id = 0;
};

/// Result of periodic starvation / non-completion cycle LP certification + multi-unroll replay.
struct PeriodicCycleLpResult
{
    bool certified = false;
    bool solver_error = false; ///< True iff HiGHS failed to reach a conclusive status during cycle LP solve.
    double cycle_duration = 0.0;
    double prior_service = 0.0;
    std::vector<double> prefix_durations;
    std::vector<double> cycle_durations;
};

/// Solves the exact continuous path timing LP for a pure static-net firing sequence
/// starting from `net.initial_marking()`.
///
/// Scope & limitations:
/// - Simulates solely from `net.initial_marking()` under fixed-priority resume /
///   non-preemptive execution clock accumulation (no dynamic EDF/FIFO/LLF job clocks,
///   no hardware interrupts/masking, no FixedRestart resets, no CRPD recovery, and no
///   non-initial entry DBM zone constraints).
/// - For symbolic paths extracted from an explored `ZoneGraph` (especially windows
///   starting from non-initial release states or models using dynamic schedulers,
///   ISRs, Restart cores, or CRPD recovery), callers MUST use `solve_scg_window_lp`.
PathTimingResult verify_path_timing_lp(const petri::Net &net, const std::vector<std::size_t> &firing_sequence,
                                       std::optional<std::size_t> release_step = std::nullopt,
                                       std::optional<std::size_t> completion_step = std::nullopt);

/// Solves the exact continuous path timing LP over a symbolic ZoneGraph path
/// starting at `start_compact_id` (carrying entry DBM zone constraints) and
/// honoring exact per-step `priority_enabled` active sets, T_S / T_NS preemption
/// persistence, Resume vs Restart resets (preserving ISR & ISR recovery clocks),
/// `force_completed_transitions` exclusion, and dynamic EDF/FIFO/LLF guards.
/// When `step_weights` is non-empty, its length must match `steps.size()` and
/// gives the objective weight on each step duration; otherwise sums steps in
/// `[window_start, steps.size())`.
PathTimingResult solve_scg_window_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                     const lower::LoweringTrace *trace, std::size_t start_compact_id,
                                     const std::vector<ScgPathStep> &steps, std::size_t window_start = 0,
                                     const std::vector<double> &step_weights = {}, bool solve_min = true,
                                     bool solve_max = true,
                                     std::span<const engine::SCVertex> compact_to_vertex = {});

/// Verifies whether `prefix_steps` followed by `cycle_steps` admits a concretely
/// repeatable positive-time periodic cycle from `initial_compact_id` (enforcing
/// exact point initial clocks, periodic fixed-point clock equality at the cycle
/// anchor, optional positive prior-service & zero-merge constraints, and an
/// independent multi-unroll continuous replay check).
PeriodicCycleLpResult solve_scg_periodic_cycle_lp(const petri::Net &net, const engine::ZoneGraph &graph,
                                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                                  const std::vector<ScgPathStep> &prefix_steps,
                                                  const std::vector<ScgPathStep> &cycle_steps,
                                                  const std::vector<double> &cycle_weights = {},
                                                  std::span<const engine::SCVertex> compact_to_vertex = {},
                                                  const std::vector<std::size_t> &prior_active_indices = {},
                                                  const std::vector<std::size_t> &zero_merge_indices = {});

/// Result of a single-episode continuous post-service suspension LP query.
struct SuspensionEpisodeLpResult
{
    bool feasible = false;
    bool unbounded = false;
    bool solver_error = false; ///< True iff HiGHS failed to reach a conclusive status during any sub-LP.
    double max_duration = 0.0;
    double witness_duration = 0.0;
    double prior_service = 0.0;
    std::string attainment = "none"; // none | achievable_max | supremum | unbounded
    std::vector<double> step_durations;
};

/// Solves a single-episode continuous suspension LP over a complete ZoneGraph path
/// starting at an initial vertex `start_compact_id`:
///   - constrains zero-duration merged scheduling transitions (`zero_merge_indices`) to `d_s == 0`
///   - maximizes `W = sum_{s in episode_offcore_indices} d_s`
///   - enforces strict positive prior service `H_before = sum_{s in prior_active_indices} d_s > 0`
///   - distinguishes achievable maxima from strict suprema (`H_before -> 0+`) and
///     produces a concrete LP-feasible witness with `H_before > 0` whenever possible.
SuspensionEpisodeLpResult solve_scg_suspension_episode_lp(
    const petri::Net &net, const engine::ZoneGraph &graph, const lower::LoweringTrace *trace,
    std::size_t start_compact_id, const std::vector<ScgPathStep> &steps,
    const std::vector<std::size_t> &prior_active_indices, const std::vector<std::size_t> &episode_offcore_indices,
    const std::vector<std::size_t> &zero_merge_indices, std::optional<double> threshold = std::nullopt,
    std::span<const engine::SCVertex> compact_to_vertex = {});

/// Independently replays `prefix_steps` followed by `unrolls` repetitions of
/// `cycle_steps` using concrete continuous clock valuations and step durations.
bool verify_periodic_cycle_replay(const petri::Net &net, const engine::ZoneGraph &graph,
                                  const lower::LoweringTrace *trace, std::size_t initial_compact_id,
                                  const std::vector<ScgPathStep> &prefix_steps,
                                  const std::vector<double> &prefix_durations,
                                  const std::vector<ScgPathStep> &cycle_steps,
                                  const std::vector<double> &cycle_durations, std::size_t unrolls = 3,
                                  std::span<const engine::SCVertex> compact_to_vertex = {});

} // namespace ptpn::verify

#endif // PTPN_VERIFY_PATH_WITNESS_LP_H
