/// @file allocation.cpp
/// @brief Implementation of multicore task-to-core allocation synthesis.
///
/// Invariants:
/// - `check_capacity_lower_bound` prunes only assignments whose best-case
///   constrained-deadline utilization strictly exceeds a core's parallel slot
///   capacity `core_cap` (never prunes a potentially schedulable assignment).
/// - `max_utilization` is consistently normalized per slot (`util / core_cap`)
///   across capacity checks, MILP seed formulation, and verified candidate summaries.
/// - `CandidateSummary::analysis_exact` requires `!stats.truncated && report.exact && report.wcrt_exact`.
/// - Model validation / supported-class exceptions (`UnsupportedClassError`,
///   `std::invalid_argument`) reject only the offending candidate rather than aborting search.

#include "verify/allocation.h"

#include <algorithm>
#include <limits>
#include <set>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/result.h"
#include "engine/explorer.h"
#include "lower/lower.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "verify/lp_solver.h"
#include "verify/metrics.h"

namespace ptpn::verify
{

namespace
{

constexpr std::size_t kParetoLimit = 32;
constexpr double kUtilizationEpsilon = 1e-12;
constexpr double kCapacityEpsilon = 1e-9;

} // namespace

CapacityCheckResult check_capacity_lower_bound(const std::vector<TaskAllocSpec> &specs, const std::vector<int> &cores,
                                               std::size_t real_cores, int cores_per_cpu,
                                               std::span<const int> core_capacities)
{
    CapacityCheckResult out;
    if (real_cores == 0 || specs.size() != cores.size())
    {
        return out;
    }

    const double default_cap = static_cast<double>(std::max(1, cores_per_cpu));
    std::vector<double> min_util_by_core(real_cores, 0.0);
    std::vector<double> max_util_by_core(real_cores, 0.0);
    std::vector<long long> load_by_core(real_cores, 0);

    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        const int c = cores[i];
        if (c < 0 || static_cast<std::size_t>(c) >= real_cores)
        {
            continue;
        }
        const std::size_t cu = static_cast<std::size_t>(c);
        const long long wcet = specs[i].wcet_for_core(c);
        const long long bcet = specs[i].bcet_for_core(c);
        load_by_core[cu] += wcet;
        if (specs[i].period > 0)
        {
            const double p = static_cast<double>(specs[i].period);
            max_util_by_core[cu] += static_cast<double>(wcet) / p;
            const int eff_deadline = specs[i].deadline > 0 ? specs[i].deadline : specs[i].period;
            if (eff_deadline <= specs[i].period)
            {
                min_util_by_core[cu] += static_cast<double>(bcet) / p;
            }
        }
    }

    for (std::size_t c = 0; c < real_cores; ++c)
    {
        const double core_cap = c < core_capacities.size() ? static_cast<double>(std::max(1, core_capacities[c]))
                                                           : default_cap;
        // Normalize utilization by per-core parallel slot capacity so heterogeneous
        // multi-slot cores are scored on a uniform per-slot scale.
        out.max_utilization = std::max(out.max_utilization, max_util_by_core[c] / core_cap);
        out.max_core_load = std::max(out.max_core_load, load_by_core[c]);
        if (min_util_by_core[c] > core_cap + kCapacityEpsilon)
        {
            out.prunable = true;
        }
    }
    return out;
}

std::optional<std::vector<int>> compute_milp_seed_assignment(const std::vector<TaskAllocSpec> &specs,
                                                             std::size_t real_cores, bool minimize_utilization,
                                                             int cores_per_cpu, std::span<const int> core_capacities)
{
    if (specs.empty() || real_cores == 0)
    {
        return std::nullopt;
    }
    const double default_cap = static_cast<double>(std::max(1, cores_per_cpu));

    std::vector<std::vector<int>> var_of(specs.size());
    std::size_t next_col = 0;
    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        if (specs[i].domain.empty())
        {
            return std::nullopt;
        }
        std::vector<char> seen_core(real_cores, 0);
        var_of[i].resize(specs[i].domain.size(), -1);
        for (std::size_t k = 0; k < specs[i].domain.size(); ++k)
        {
            const int core = specs[i].domain[k];
            if (core < 0 || static_cast<std::size_t>(core) >= real_cores || seen_core[static_cast<std::size_t>(core)])
            {
                return std::nullopt;
            }
            seen_core[static_cast<std::size_t>(core)] = 1;
            var_of[i][k] = static_cast<int>(next_col++);
        }
    }
    const int z_col = static_cast<int>(next_col++);

    LinearProgram milp;
    milp.num_vars = next_col;
    milp.maximize = false;
    milp.obj.assign(next_col, 0.0);
    milp.obj[static_cast<std::size_t>(z_col)] = 1.0;

    milp.col_lower.assign(next_col, 0.0);
    milp.col_upper.assign(next_col, 1.0);
    milp.col_upper[static_cast<std::size_t>(z_col)] = std::numeric_limits<double>::infinity();

    milp.is_integer.assign(next_col, true);
    milp.is_integer[static_cast<std::size_t>(z_col)] = false;

    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        SparseRow row;
        row.cols = var_of[i];
        row.coeffs.assign(row.cols.size(), 1.0);
        row.lower = 1.0;
        row.upper = 1.0;
        milp.rows.push_back(std::move(row));
    }

    for (std::size_t c = 0; c < real_cores; ++c)
    {
        const double core_cap = c < core_capacities.size() ? static_cast<double>(std::max(1, core_capacities[c]))
                                                           : default_cap;
        SparseRow load_row;
        SparseRow util_cap_row;
        for (std::size_t i = 0; i < specs.size(); ++i)
        {
            for (std::size_t k = 0; k < specs[i].domain.size(); ++k)
            {
                if (static_cast<std::size_t>(specs[i].domain[k]) != c)
                {
                    continue;
                }
                const int col = var_of[i][k];
                const long long wcet_c = specs[i].wcet_for_domain_index(k);
                const long long bcet_c = specs[i].bcet_for_domain_index(k);
                const double weight =
                    minimize_utilization && specs[i].period > 0
                        ? (static_cast<double>(wcet_c) / static_cast<double>(specs[i].period)) / core_cap
                        : static_cast<double>(wcet_c);
                load_row.cols.push_back(col);
                load_row.coeffs.push_back(weight);

                if (specs[i].period > 0)
                {
                    const int eff_deadline = specs[i].deadline > 0 ? specs[i].deadline : specs[i].period;
                    if (eff_deadline <= specs[i].period)
                    {
                        util_cap_row.cols.push_back(col);
                        util_cap_row.coeffs.push_back(static_cast<double>(bcet_c) / specs[i].period);
                    }
                }
            }
        }
        if (!load_row.cols.empty())
        {
            load_row.cols.push_back(z_col);
            load_row.coeffs.push_back(-1.0);
            load_row.upper = 0.0;
            milp.rows.push_back(std::move(load_row));
        }
        if (!util_cap_row.cols.empty())
        {
            util_cap_row.upper = core_cap + kCapacityEpsilon;
            milp.rows.push_back(std::move(util_cap_row));
        }
    }

    const SolveResult sol = solve_linear_program(milp);
    if (!sol.optimal || sol.primal.size() < next_col)
    {
        return std::nullopt;
    }

    std::vector<int> assignment(specs.size(), 0);
    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        std::size_t best_k = 0;
        double best_val = -1.0;
        for (std::size_t k = 0; k < specs[i].domain.size(); ++k)
        {
            const double v = sol.primal[static_cast<std::size_t>(var_of[i][k])];
            if (v > best_val)
            {
                best_val = v;
                best_k = k;
            }
        }
        assignment[i] = specs[i].domain[best_k];
    }
    return assignment;
}

namespace
{

long long wcet_upper_of(const tdg::TaskSpec &task)
{
    return task.compute_wcet();
}

long long bcet_lower_of(const tdg::TaskSpec &task)
{
    return task.compute_bcet();
}

std::size_t saturating_product(std::size_t left, std::size_t right)
{
    if (left == 0 || right == 0)
    {
        return 0;
    }
    if (left > std::numeric_limits<std::size_t>::max() / right)
    {
        return std::numeric_limits<std::size_t>::max();
    }
    return left * right;
}

int compare_time(bool left_infinite, long long left, bool right_infinite, long long right)
{
    if (left_infinite != right_infinite)
    {
        return left_infinite ? 1 : -1;
    }
    if (left_infinite)
    {
        return 0;
    }
    if (left < right)
    {
        return -1;
    }
    if (left > right)
    {
        return 1;
    }
    return 0;
}

int compare_utilization(double left, double right)
{
    if (left < right - kUtilizationEpsilon)
    {
        return -1;
    }
    if (left > right + kUtilizationEpsilon)
    {
        return 1;
    }
    return 0;
}

int compare_assignments(const std::vector<std::pair<std::string, int>> &left,
                        const std::vector<std::pair<std::string, int>> &right)
{
    if (left == right)
    {
        return 0;
    }
    return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end()) ? -1 : 1;
}

int rank_candidates(const CandidateSummary &left, const CandidateSummary &right, AllocationObjective objective)
{
    if (left.feasible != right.feasible)
    {
        return left.feasible ? -1 : 1;
    }

    if (objective == AllocationObjective::MaxWcrt)
    {
        const int by_time =
            compare_time(left.max_wcrt_infinite, left.max_wcrt, right.max_wcrt_infinite, right.max_wcrt);
        if (by_time != 0)
        {
            return by_time;
        }
    }
    else if (objective == AllocationObjective::MaxUtilization && left.utilization_complete &&
             right.utilization_complete)
    {
        const int by_util = compare_utilization(left.max_utilization, right.max_utilization);
        if (by_util != 0)
        {
            return by_util;
        }
    }
    else
    {
        if (left.max_core_load != right.max_core_load)
        {
            return left.max_core_load < right.max_core_load ? -1 : 1;
        }
    }

    if (left.max_core_load != right.max_core_load)
    {
        return left.max_core_load < right.max_core_load ? -1 : 1;
    }
    const int by_time = compare_time(left.max_wcrt_infinite, left.max_wcrt, right.max_wcrt_infinite, right.max_wcrt);
    if (by_time != 0)
    {
        return by_time;
    }
    return compare_assignments(left.assignment, right.assignment);
}

bool dominates(const CandidateSummary &left, const CandidateSummary &right)
{
    const int by_time = compare_time(left.max_wcrt_infinite, left.max_wcrt, right.max_wcrt_infinite, right.max_wcrt);
    const int by_util = (left.utilization_complete && right.utilization_complete)
                            ? compare_utilization(left.max_utilization, right.max_utilization)
                            : 0;
    const bool time_no_worse = by_time <= 0;
    const bool utilization_no_worse = by_util <= 0;
    const bool load_no_worse = left.max_core_load <= right.max_core_load;
    if (!(time_no_worse && utilization_no_worse && load_no_worse))
    {
        return false;
    }
    return by_time < 0 || by_util < 0 || left.max_core_load < right.max_core_load;
}

bool pareto_sort_less(const CandidateSummary &left, const CandidateSummary &right)
{
    const int by_time = compare_time(left.max_wcrt_infinite, left.max_wcrt, right.max_wcrt_infinite, right.max_wcrt);
    if (by_time != 0)
    {
        return by_time < 0;
    }
    if (left.max_core_load != right.max_core_load)
    {
        return left.max_core_load < right.max_core_load;
    }
    return compare_assignments(left.assignment, right.assignment) < 0;
}

CandidateSummary evaluate_candidate(const tdg::Graph &graph, const std::vector<TaskAllocSpec> &specs,
                                    const std::vector<int> &cores, const AllocationOptions &options,
                                    std::size_t real_cores, bool utilization_complete,
                                    std::span<const int> core_capacities)
{
    CandidateSummary summary;
    summary.assignment.reserve(specs.size());
    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        summary.assignment.emplace_back(specs[i].name, cores[i]);
    }
    summary.utilization_complete = utilization_complete;

    const CapacityCheckResult cap_check =
        check_capacity_lower_bound(specs, cores, real_cores, graph.platform.cores_per_cpu, core_capacities);
    if (cap_check.prunable)
    {
        summary.feasible = false;
        summary.analysis_exact = false;
        summary.max_wcrt_infinite = true;
        summary.max_utilization = cap_check.max_utilization;
        summary.max_core_load = cap_check.max_core_load;
        return summary;
    }

    try
    {
        tdg::Graph candidate = graph;
        for (std::size_t i = 0; i < specs.size(); ++i)
        {
            if (tdg::TaskSpec *t = candidate.find_task(specs[i].name))
            {
                t->core = cores[i];
                t->has_core = true;
            }
        }

        const lower::LoweredSystem lowered = lower::lower_tdg(candidate);

        engine::ExplorationConfig cfg;
        cfg.canonicalization = engine::CanonicalizationMode::Equality;
        cfg.project_suspension_clocks = true;
        cfg.reduction = engine::ReductionMode::None;
        cfg.extrapolation = false;
        cfg.max_states = options.candidate_max_states;

        engine::StateClassExplorer explorer(
            lowered.net, cfg, passes::ext::make_scheduler_rule(lowered.trace.policy, lowered.net, &lowered.trace),
            passes::build_job_probes(lowered.net, lowered.trace));
        explorer.build(options.candidate_max_states);

        const auto &stats = explorer.statistics();
        const bool analysis_exact = !stats.truncated;

        MetricsAnalyzer analyzer(explorer.graph(), lowered.net, explorer.initial_vertices(), &lowered.trace,
                                 analysis_exact, /*wcrt_lb_valid=*/true);
        analyzer.set_graph_truncated(stats.truncated);
        analyzer.set_certified_deadlock_vertex(stats.certified_deadlock_vertex);
        analyzer.set_overflowed_places(stats.overflowed_places);
        const MetricsReport report = analyzer.analyze();

        summary.analysis_exact = !stats.truncated && report.exact && report.wcrt_exact;
        summary.states = stats.total_states;
        summary.deadlock_states = report.deadlock_states.size();
        summary.feasible = report.deadlock_analysis_certified && report.bounded && !stats.truncated &&
                           !report.truncated && report.schedulable && report.deadlock_states.empty();

        for (const auto &task : report.tasks)
        {
            if (!task.observed)
            {
                continue;
            }
            if (task.wcrt.infinite)
            {
                summary.max_wcrt_infinite = true;
            }
            else if (!summary.max_wcrt_infinite)
            {
                summary.max_wcrt = std::max(summary.max_wcrt, task.wcrt.value);
            }
            if (task.has_deadline && task.deadline_missed)
            {
                summary.deadline_misses.push_back(task.name);
            }
        }
        std::sort(summary.deadline_misses.begin(), summary.deadline_misses.end());

        for (const auto &core : report.cores)
        {
            if (core.core < 0 || static_cast<std::size_t>(core.core) >= real_cores)
            {
                continue;
            }
            const std::size_t cu = static_cast<std::size_t>(core.core);
            const double core_cap = cu < core_capacities.size()
                                        ? static_cast<double>(std::max(1, core_capacities[cu]))
                                        : static_cast<double>(std::max(1, core.capacity));
            summary.max_utilization = std::max(summary.max_utilization, core.util_max / core_cap);
        }

        std::vector<long long> load_by_core(real_cores, 0);
        for (const auto &task : report.tasks)
        {
            if (task.core < 0 || static_cast<std::size_t>(task.core) >= real_cores)
            {
                continue;
            }
            load_by_core[static_cast<std::size_t>(task.core)] += task.wcet;
        }
        for (const long long load : load_by_core)
        {
            summary.max_core_load = std::max(summary.max_core_load, load);
        }
    }
    catch (const UnsupportedClassError &error)
    {
        spdlog::debug("[ALLOC] candidate rejected by the supported class: {}", error.what());
        summary.feasible = false;
        summary.analysis_exact = false;
        summary.max_wcrt_infinite = true;
    }
    catch (const std::invalid_argument &error)
    {
        spdlog::debug("[ALLOC] candidate rejected by model validation: {}", error.what());
        summary.feasible = false;
        summary.analysis_exact = false;
        summary.max_wcrt_infinite = true;
    }

    return summary;
}

std::vector<int> seed_assignment(const std::vector<TaskAllocSpec> &specs, std::size_t real_cores)
{
    std::vector<int> cores(specs.size(), 0);
    std::vector<long long> load_by_core(real_cores, 0);

    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        if (!specs[i].fixed)
        {
            continue;
        }
        cores[i] = specs[i].domain.front();
        load_by_core[static_cast<std::size_t>(cores[i])] += specs[i].wcet_for_domain_index(0);
    }

    std::vector<std::size_t> flexible;
    for (std::size_t i = 0; i < specs.size(); ++i)
    {
        if (!specs[i].fixed)
        {
            flexible.push_back(i);
        }
    }
    std::sort(flexible.begin(), flexible.end(), [&](std::size_t left, std::size_t right) {
        if (specs[left].wcet_upper != specs[right].wcet_upper)
        {
            return specs[left].wcet_upper > specs[right].wcet_upper;
        }
        return specs[left].name < specs[right].name;
    });

    for (const std::size_t index : flexible)
    {
        int best_core = specs[index].domain.front();
        long long best_after = load_by_core[static_cast<std::size_t>(best_core)] + specs[index].wcet_for_domain_index(0);
        long long best_wcet = specs[index].wcet_for_domain_index(0);
        for (std::size_t k = 0; k < specs[index].domain.size(); ++k)
        {
            const int core = specs[index].domain[k];
            const long long w = specs[index].wcet_for_domain_index(k);
            const long long after = load_by_core[static_cast<std::size_t>(core)] + w;
            if (after < best_after)
            {
                best_core = core;
                best_after = after;
                best_wcet = w;
            }
        }
        cores[index] = best_core;
        load_by_core[static_cast<std::size_t>(best_core)] += best_wcet;
    }

    return cores;
}

bool advance_assignment(const std::vector<TaskAllocSpec> &specs, std::vector<int> &indices)
{
    for (std::size_t i = specs.size(); i-- > 0;)
    {
        if (++indices[i] < static_cast<int>(specs[i].domain.size()))
        {
            return true;
        }
        indices[i] = 0;
    }
    return false;
}

struct SearchAccumulator
{
    std::size_t feasible_count = 0;
    std::vector<CandidateSummary> pareto;
    std::optional<CandidateSummary> best;
    bool require_certified_wcet = false;
    bool all_wcet_certified = false;
    AllocationObjective objective = AllocationObjective::MaxWcrt;

    void add(const CandidateSummary &candidate)
    {
        if (candidate.feasible)
        {
            ++feasible_count;

            const bool dominated_by_existing =
                std::any_of(pareto.begin(), pareto.end(),
                            [&](const CandidateSummary &existing) { return dominates(existing, candidate); });
            if (!dominated_by_existing)
            {
                pareto.erase(
                    std::remove_if(pareto.begin(), pareto.end(),
                                   [&](const CandidateSummary &existing) { return dominates(candidate, existing); }),
                    pareto.end());
                pareto.push_back(candidate);
            }
        }

        const bool certification_eligible = !require_certified_wcet || all_wcet_certified;
        if (candidate.feasible && certification_eligible &&
            (!best.has_value() || rank_candidates(candidate, best.value(), objective) < 0))
        {
            best = candidate;
        }
    }
};

void append_reason(std::string &reason, const std::string &text)
{
    if (text.empty())
    {
        return;
    }
    if (!reason.empty())
    {
        reason += "; ";
    }
    reason += text;
}

} // namespace

AllocationReport search_allocations(const tdg::Graph &graph, const AllocationOptions &options)
{
    AllocationReport report;
    report.objective = options.objective;

    std::vector<const tdg::TaskSpec *> task_nodes = graph.tasks();
    std::sort(task_nodes.begin(), task_nodes.end(),
              [](const tdg::TaskSpec *left, const tdg::TaskSpec *right) { return left->id < right->id; });

    report.all_wcet_certified = true;
    for (const tdg::TaskSpec *task : task_nodes)
    {
        report.task_names.push_back(task->id);
        const std::string &kind = task->wcet.kind.empty() ? std::string("model") : task->wcet.kind;
        report.wcet_kinds.emplace_back(task->id, kind);
        if (kind != "certified")
        {
            report.all_wcet_certified = false;
        }
    }

    std::size_t tasks_without_period = 0;
    for (const tdg::TaskSpec *task : task_nodes)
    {
        if (graph.period_of(task->id) <= 0)
        {
            ++tasks_without_period;
        }
    }
    report.utilization_complete = tasks_without_period == 0;

    if (graph.platform.num_cpus <= 0)
    {
        report.complete = false;
        report.truncated = false;
        report.reason = "num_cpus must be positive to define real allocation cores";
        return report;
    }
    const std::size_t real_cores = static_cast<std::size_t>(graph.platform.num_cpus);
    std::vector<int> core_capacities(real_cores, std::max(1, graph.platform.cores_per_cpu));
    for (std::size_t c = 0; c < real_cores; ++c)
    {
        core_capacities[c] = graph.core_capacity_of(static_cast<int>(c));
    }

    std::vector<TaskAllocSpec> specs;
    specs.reserve(task_nodes.size());
    for (const tdg::TaskSpec *task : task_nodes)
    {
        TaskAllocSpec spec;
        spec.name = task->id;
        spec.domain = graph.effective_allowed_cores(*task);
        if (spec.domain.empty())
        {
            report.complete = false;
            report.reason = "task '" + task->id + "' has an empty allocation domain";
            return report;
        }

        std::sort(spec.domain.begin(), spec.domain.end());
        spec.domain.erase(std::unique(spec.domain.begin(), spec.domain.end()), spec.domain.end());
        for (const int core : spec.domain)
        {
            if (core < 0 || static_cast<std::size_t>(core) >= real_cores)
            {
                report.complete = false;
                report.reason = "task '" + task->id + "' allows core " + std::to_string(core) +
                                ", but real cores are 0.." + std::to_string(real_cores - 1);
                return report;
            }
        }

        spec.wcet_by_domain.reserve(spec.domain.size());
        spec.bcet_by_domain.reserve(spec.domain.size());
        long long max_w = 0;
        long long min_b = std::numeric_limits<long long>::max();
        for (const int core : spec.domain)
        {
            const auto [bc, wc] = graph.effective_bcet_wcet_for_core(*task, core);
            spec.bcet_by_domain.push_back(bc);
            spec.wcet_by_domain.push_back(wc);
            max_w = std::max(max_w, wc);
            min_b = std::min(min_b, bc);
        }
        spec.wcet_upper = spec.domain.empty() ? wcet_upper_of(*task) : max_w;
        spec.bcet_lower = spec.domain.empty() ? bcet_lower_of(*task) : min_b;
        spec.period = graph.period_of(task->id);
        spec.deadline = task->deadline > 0 ? task->deadline : 0;
        spec.fixed = spec.domain.size() == 1;
        specs.push_back(std::move(spec));
    }

    std::size_t domain_size = 1;
    for (const TaskAllocSpec &spec : specs)
    {
        domain_size = saturating_product(domain_size, spec.domain.size());
    }
    report.domain_size = domain_size;

    SearchAccumulator accumulator;
    accumulator.require_certified_wcet = options.require_certified_wcet;
    accumulator.all_wcet_certified = report.all_wcet_certified;
    accumulator.objective = options.objective;

    const bool exhaustive =
        domain_size <= options.max_candidates && domain_size != std::numeric_limits<std::size_t>::max();

    if (exhaustive)
    {
        report.strategy = AllocationStrategy::Exhaustive;
        std::vector<int> indices(specs.size(), 0);
        std::vector<int> cores(specs.size(), 0);

        while (true)
        {
            if (report.evaluated >= options.max_candidates)
            {
                report.truncated = true;
                break;
            }
            for (std::size_t i = 0; i < specs.size(); ++i)
            {
                cores[i] = specs[i].domain[static_cast<std::size_t>(indices[i])];
            }
            accumulator.add(
                evaluate_candidate(graph, specs, cores, options, real_cores, report.utilization_complete, core_capacities));
            ++report.evaluated;
            if (!advance_assignment(specs, indices))
            {
                break;
            }
        }
        report.complete = !report.truncated;
    }
    else
    {
        report.strategy = AllocationStrategy::Heuristic;
        report.complete = false;

        if (options.max_candidates == 0)
        {
            report.truncated = true;
        }
        else
        {
            const bool use_milp_util =
                options.objective == AllocationObjective::MaxUtilization && report.utilization_complete;
            std::vector<int> cores =
                compute_milp_seed_assignment(specs, real_cores, use_milp_util, graph.platform.cores_per_cpu,
                                             core_capacities)
                    .value_or(seed_assignment(specs, real_cores));
            std::set<std::vector<int>> visited_assignments;
            visited_assignments.insert(cores);
            CandidateSummary current =
                evaluate_candidate(graph, specs, cores, options, real_cores, report.utilization_complete, core_capacities);
            ++report.evaluated;
            accumulator.add(current);

            std::vector<std::size_t> flexible;
            for (std::size_t i = 0; i < specs.size(); ++i)
            {
                if (!specs[i].fixed)
                {
                    flexible.push_back(i);
                }
            }

            bool converged = false;
            while (!converged)
            {
                bool improved = false;
                bool budget_blocked = false;
                for (const std::size_t task_index : flexible)
                {
                    for (const int core : specs[task_index].domain)
                    {
                        if (core == cores[task_index])
                        {
                            continue;
                        }
                        std::vector<int> trial = cores;
                        trial[task_index] = core;
                        if (!visited_assignments.insert(trial).second)
                        {
                            continue;
                        }
                        if (report.evaluated >= options.max_candidates)
                        {
                            budget_blocked = true;
                            break;
                        }
                        CandidateSummary candidate =
                            evaluate_candidate(graph, specs, trial, options, real_cores, report.utilization_complete,
                                               core_capacities);
                        ++report.evaluated;
                        accumulator.add(candidate);
                        if (rank_candidates(candidate, current, options.objective) < 0)
                        {
                            current = std::move(candidate);
                            cores = std::move(trial);
                            improved = true;
                            break;
                        }
                    }
                    if (budget_blocked || improved)
                    {
                        break;
                    }
                }

                if (budget_blocked)
                {
                    report.truncated = true;
                    converged = true;
                }
                else if (!improved)
                {
                    converged = true;
                }
            }

            if (report.truncated)
            {
                append_reason(report.reason, "candidate evaluation budget (" + std::to_string(options.max_candidates) +
                                                 ") was exhausted before the local search converged");
            }
        }
    }

    report.feasible_count = accumulator.feasible_count;
    report.best = accumulator.best;

    std::sort(accumulator.pareto.begin(), accumulator.pareto.end(),
              [&](const CandidateSummary &left, const CandidateSummary &right) {
                  const int cmp = rank_candidates(left, right, options.objective);
                  if (cmp != 0)
                  {
                      return cmp < 0;
                  }
                  return pareto_sort_less(left, right);
              });
    if (accumulator.pareto.size() > kParetoLimit)
    {
        accumulator.pareto.resize(kParetoLimit);
        report.pareto_truncated = true;
    }
    report.pareto = std::move(accumulator.pareto);

    if (options.max_candidates == 0)
    {
        append_reason(report.reason, "candidate evaluation budget is zero; no candidate was evaluated");
    }

    if (options.objective == AllocationObjective::MaxUtilization && !report.utilization_complete)
    {
        append_reason(report.reason, "utilization is incomplete (" + std::to_string(tasks_without_period) +
                                         " task(s) without a positive period); max-utilization falls back to "
                                         "max_core_load");
    }

    if (!report.best.has_value() && options.max_candidates > 0)
    {
        if (report.feasible_count == 0)
        {
            append_reason(report.reason,
                          "no feasible allocation among " + std::to_string(report.evaluated) + " evaluated candidates");
        }
        else if (options.require_certified_wcet && !report.all_wcet_certified)
        {
            append_reason(report.reason, "no feasible allocation has fully certified WCET provenance "
                                         "(require_certified_wcet=true)");
        }
        else
        {
            append_reason(report.reason, "no eligible allocation was found");
        }
    }

    return report;
}

} // namespace ptpn::verify
