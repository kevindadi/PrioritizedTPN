/// @file allocation.h
/// @brief Multicore task-to-core allocation synthesis backed by exact P-TPN verification.
///
/// Explores per-task `allowed_cores` domains using:
/// - Sound capacity lower-bound pruning (`min_util_by_core[c] > core_cap`)
/// - HiGHS MILP load/utilization-balanced seeding (normalizing utilization by
///   each core's parallel slot capacity `core_cap` for fair heterogeneous scoring)
/// - Full exact P-TPN state-class exploration + metrics verification per candidate
/// - Multi-objective Pareto frontier tracking over `(max_wcrt, max_utilization, max_core_load)`.

#ifndef PTPN_VERIFY_ALLOCATION_H
#define PTPN_VERIFY_ALLOCATION_H

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "model/tdg/graph.h"

namespace ptpn::verify
{

/// Optimization objective for multicore task allocation search.
enum class AllocationObjective
{
    MaxWcrt,
    MaxUtilization,
    MaxLoad
};

/// Search strategy (`Exhaustive` enumeration vs MILP-seeded `Heuristic`).
enum class AllocationStrategy
{
    Exhaustive,
    Heuristic
};

/// Configuration parameters for `search_allocations`.
struct AllocationOptions
{
    std::size_t max_candidates = 64;
    std::size_t candidate_max_states = 200000;
    AllocationObjective objective = AllocationObjective::MaxWcrt;
    bool require_certified_wcet = false;
};

/// Verification summary for a single candidate task-to-core assignment.
/// `max_utilization` is normalized by per-core parallel slot capacity (`util / core_cap`)
/// so heterogeneous multi-slot and single-slot cores are scored on a uniform `[0, 1]` scale.
struct CandidateSummary
{
    std::vector<std::pair<std::string, int>> assignment;
    bool feasible = false;
    bool analysis_exact = false;
    bool utilization_complete = false;
    bool max_wcrt_infinite = false;
    long long max_wcrt = 0;
    double max_utilization = 0.0;
    long long max_core_load = 0;
    std::size_t states = 0;
    std::size_t deadlock_states = 0;
    std::vector<std::string> deadline_misses;
};

struct AllocationReport
{
    AllocationStrategy strategy = AllocationStrategy::Exhaustive;
    bool complete = false;
    std::size_t domain_size = 0;
    std::size_t evaluated = 0;
    std::size_t feasible_count = 0;
    bool truncated = false;
    bool all_wcet_certified = false;
    std::vector<std::string> task_names;
    std::vector<CandidateSummary> pareto;
    std::optional<CandidateSummary> best;
    std::string reason;

    AllocationObjective objective = AllocationObjective::MaxWcrt;
    bool utilization_complete = true;
    bool pareto_truncated = false;
    std::vector<std::pair<std::string, std::string>> wcet_kinds;
};

struct TaskAllocSpec
{
    std::string name;
    std::vector<int> domain;
    long long wcet_upper = 0;
    long long bcet_lower = 0;
    int period = 0;
    int deadline = 0;
    bool fixed = false;
    // Optional per-domain-core execution bounds (parallel to `domain`) for heterogeneous platforms.
    std::vector<long long> wcet_by_domain;
    std::vector<long long> bcet_by_domain;

    [[nodiscard]] long long wcet_for_domain_index(std::size_t idx) const noexcept
    {
        return idx < wcet_by_domain.size() ? wcet_by_domain[idx] : wcet_upper;
    }

    [[nodiscard]] long long bcet_for_domain_index(std::size_t idx) const noexcept
    {
        return idx < bcet_by_domain.size() ? bcet_by_domain[idx] : bcet_lower;
    }

    [[nodiscard]] long long wcet_for_core(int core) const noexcept
    {
        for (std::size_t i = 0; i < domain.size() && i < wcet_by_domain.size(); ++i)
        {
            if (domain[i] == core)
            {
                return wcet_by_domain[i];
            }
        }
        return wcet_upper;
    }

    [[nodiscard]] long long bcet_for_core(int core) const noexcept
    {
        for (std::size_t i = 0; i < domain.size() && i < bcet_by_domain.size(); ++i)
        {
            if (domain[i] == core)
            {
                return bcet_by_domain[i];
            }
        }
        return bcet_lower;
    }
};

struct CapacityCheckResult
{
    bool prunable = false;
    double max_utilization = 0.0;
    long long max_core_load = 0;
};

/// Checks whether candidate `cores` passes per-core capacity/utilization pruning.
[[nodiscard]] CapacityCheckResult check_capacity_lower_bound(const std::vector<TaskAllocSpec> &specs,
                                                             const std::vector<int> &cores, std::size_t real_cores,
                                                             int cores_per_cpu = 1,
                                                             std::span<const int> core_capacities = {});

/// Uses HiGHS MILP to compute a load-balanced initial core assignment seed.
[[nodiscard]] std::optional<std::vector<int>> compute_milp_seed_assignment(const std::vector<TaskAllocSpec> &specs,
                                                                           std::size_t real_cores,
                                                                           bool minimize_utilization,
                                                                           int cores_per_cpu = 1,
                                                                           std::span<const int> core_capacities = {});

/// Searches over `allowed_cores` domains using capacity pruning, MILP seeding,
/// and exact P-TPN verification to find Pareto-optimal feasible core allocations.
[[nodiscard]] AllocationReport search_allocations(const tdg::Graph &graph, const AllocationOptions &options = {});

} // namespace ptpn::verify

#endif // PTPN_VERIFY_ALLOCATION_H
