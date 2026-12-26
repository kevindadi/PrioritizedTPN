// ============================================================================
// Module: passes/ext_schedulers/policy_common.h
// Role:   Shared utilities for external scheduler rules in `passes/ext_schedulers/`:
//         transitive priority-inheritance fixpoint propagation (`inherit_priorities`),
//         in-flight job counting/detection consistent with conjunctive AND-join
//         semantics (`count_task_tokens`, `task_is_in_flight`), and validated
//         task/release index construction (`build_release_task_index`) for
//         dynamic job-clock policies (EDF, FIFO, LLF).
// Invariants:
//   - `count_task_tokens` and `task_is_in_flight` agree with
//     `MetricsAnalyzer::count_task_in_flight` and `engine::probe_in_flight`:
//     a partial arrival on a multi-entry AND-join task does NOT count as a
//     released job until all conjunctive `entry_places` are marked.
//   - `ReleaseTaskIndex::task_of_release_transition` maps ONLY release
//     transitions that directly deposit tokens into a task's `entry_places`
//     (so `_fire` posting to `_jitter_p` under `jitter > 0` does not falsely
//     trigger job-overlap rejection before `_jitter` posts to `entry_places`).
// ============================================================================

#ifndef PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H
#define PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes::ext
{

/// Propagates inherited priorities to fixed point along `(waiter, holder)` edges
/// in `O(task_count * |edges|)` time so `effective[holder] >= effective[waiter]`
/// for every reachable wait-for chain.
void inherit_priorities(std::vector<int> &effective, const std::vector<std::pair<int, int>> &edges,
                        std::size_t task_count);

/// Supported-class validation knobs shared by EDF, FIFO, and LLF rule builders.
struct ReleaseClassOptions
{
    const char *label = "EDF";
    bool require_deadline = true;
    bool use_cpu_places = false;
    bool require_deterministic_segments = false;
    bool require_single_core = false;
    bool allow_dependencies = false;
};

/// Precomputed dense lookup tables mapping net transitions to non-ISR task ordinals
/// for dynamic job-clock scheduling rules.
struct ReleaseTaskIndex
{
    std::vector<lower::TaskTrace> tasks;
    /// Transition index -> owning non-ISR task ordinal (`-1` if none).
    std::vector<int> task_of_transition;
    /// Periodic generator transition (`_fire`) -> owning task ordinal (`-1` if none).
    std::vector<int> task_of_periodic_transition;
    /// Direct entry-posting release transition (`_fire` when `jitter == 0`, `_jitter`
    /// when `jitter > 0`, `_offset_fire` when `jitter == 0`) -> owning task ordinal (`-1` if none).
    std::vector<int> task_of_release_transition;
};

/// Counts complete in-flight jobs of `task` at `marking`.
/// For conjunctive AND-join tasks (`entry_places.size() > 1`), ready barrier jobs
/// equal `min_{ep in entry_places} marking[ep]` plus `sum_{ap in admitted_places} marking[ap]`,
/// matching `MetricsAnalyzer::count_task_in_flight`.
[[nodiscard]] std::size_t count_task_tokens(const lower::TaskTrace &task, std::span<const int> marking);

/// Returns true iff `task` currently has at least one complete in-flight job at
/// `marking` (all conjunctive `entry_places` marked, or any admitted place marked).
[[nodiscard]] bool task_is_in_flight(const lower::TaskTrace &task, std::span<const int> marking);

/// Returns `tasks[ordinal].name` if in bounds, else `"#<ordinal>"` for diagnostics.
[[nodiscard]] std::string task_name_or_ordinal(const std::vector<lower::TaskTrace> &tasks, std::size_t ordinal);

/// Validates the supported class for a dynamic job-clock scheduler (EDF/FIFO/LLF)
/// and builds its transition-to-task and direct entry-release lookup tables.
ReleaseTaskIndex build_release_task_index(const petri::Net &net, const lower::LoweringTrace &trace,
                                          const ReleaseClassOptions &options);

} // namespace ptpn::passes::ext

#endif // PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H
