// Task-level structural and semantic symmetry reduction pass over
// `(petri::Net, lower::LoweringTrace)`.
//
// Soundness invariants enforced on every generator permutation pi = (pi_P, pi_T):
//   1. Net automorphism: pi preserves place capacities, saturation flags, initial
//      markings, transition firing intervals, priorities, suspendability, recovery
//      pairings, and all pre/post arc weights.
//   2. Core-behavior bijection: pi induces a bijection sigma on real cores preserving
//      parallelism, scheduling policy, heterogeneous type/speed, and CRPD cost.
//   3. Semantic task-trace invariance: pi induces a bijection on `trace.tasks` such
//      that every moved task matches its image on all scalar timing/IRQ/CRPD bounds,
//      all task-owned place/transition role sets, and all `LockSpanTrace` semantics
//      (distinguishing mutexes, spinlocks, and counting/binary semaphores).
//   4. Pinned tasks & observers: periodic/release transitions, channel/data-edge
//      anchors, tasks participating in chains/channels/data-edges, and caller-excluded
//      tasks (e.g. `--suspension-observer`, `--max-suspension-task`) are never moved.
//
// Quotient-edge permutation lifting roadmap (Wave 2):
//   Currently `engine::FiringEdge` stores only the unpermuted fired transition ID and
//   dwell bounds without the canonicalizing group element `sym_perm_id`. Until
//   `FiringEdge::sym_perm_id` is added and `MetricsAnalyzer` / `PathWitnessLP` lift
//   paths by composing accumulated permutations `Pi_k = pi_k o ... o pi_1`, workflows
//   MUST disable Path-LP (`exact_wcrt = false`) and lower-bound certification
//   (`wcrt_lb_valid = false`) whenever a nontrivial symmetry quotient is applied,
//   relying strictly on permutation-invariant raw DBM dwell DP plus orbit pooling.

#ifndef PTPN_PASSES_SYMMETRY_H
#define PTPN_PASSES_SYMMETRY_H

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

#include "engine/explorer.h"
#include "engine/state_class.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes
{

/// Forward bijection on Petri net place and transition indices.
struct NetPermutation
{
    std::vector<std::size_t> places;
    std::vector<std::size_t> transitions;
};

/// Closed symmetry-group element caching both forward and inverse index maps.
struct SymmetryGroupElement
{
    NetPermutation forward;
    std::vector<std::size_t> place_inverse;
    std::vector<std::size_t> transition_inverse;
};

/// Conservative task-symmetry quotient pass over `(petri::Net, lower::LoweringTrace)`.
/// Discovers verified task-level net automorphisms, closes the generated subgroup
/// up to `kMaxGroupOrder`, reconstructs complete task orbits from the full closed
/// group, and supplies a canonicalizer for `engine::StateClassExplorer`.
class TaskSymmetry
{
  public:
    static constexpr std::size_t kMaxGroupOrder = 720; // |S_6|

    /// Builds the verified task-symmetry subgroup for `(net, trace)`.
    /// Tasks listed in `excluded_tasks` (in addition to tasks participating in
    /// `trace.chains`, `trace.channels`, or `trace.data_edges`) are pinned and
    /// forbidden from being moved by any permutation.
    TaskSymmetry(const petri::Net &net, const lower::LoweringTrace &trace,
                 std::unordered_set<std::string> excluded_tasks = {});

    [[nodiscard]] bool has_nontrivial_group() const noexcept
    {
        return elements_.size() > 1;
    }

    [[nodiscard]] std::size_t group_order() const noexcept
    {
        return elements_.size();
    }

    /// Complete non-singleton task orbits reconstructed across all elements of the
    /// closed symmetry group (including tasks coupled via multi-hop propagation).
    [[nodiscard]] const std::vector<std::vector<std::string>> &task_groups() const noexcept
    {
        return task_groups_;
    }

    /// Maps `state` to the lexicographically minimal representative in its G-orbit.
    [[nodiscard]] engine::StateClass canonicalize(engine::StateClass state) const;

    /// Returns a state canonicalizer callback bound to this pass (empty if trivial).
    [[nodiscard]] engine::StateCanonicalizerFn as_canonicalizer() const;

  private:
    const petri::Net &net_;
    std::vector<SymmetryGroupElement> elements_;
    std::vector<std::vector<std::string>> task_groups_;

    /// Applies `element` to `state`, returning `state` unchanged whenever job-clock
    /// tables or observer phases are active (not yet permutation-lifted).
    [[nodiscard]] engine::StateClass apply(const engine::StateClass &state, const SymmetryGroupElement &element) const;
};

} // namespace ptpn::passes

#endif // PTPN_PASSES_SYMMETRY_H
