// ============================================================================
// File: test/test_helpers.h
// Role: Shared TDG, P-TPN, explorer, workflow, and diagnostic test builders
//       for deterministic GTest unit and regression suites.
// ============================================================================

#ifndef PTPN_TEST_HELPERS_H
#define PTPN_TEST_HELPERS_H

#include <algorithm>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/diagnostics.h"
#include "engine/explorer.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace ptpn_test
{

inline ptpn::tdg::TimeSegment seg(int lo, int hi, std::optional<bool> preemptible = std::nullopt,
                                  std::optional<int> priority = std::nullopt, bool disable_irq = false)
{
    ptpn::tdg::TimeSegment s;
    s.min = lo;
    s.max = hi;
    s.preemptible = preemptible;
    s.priority = priority;
    s.disable_irq = disable_irq;
    return s;
}

inline ptpn::tdg::TaskSpec make_task(std::string id, int core, int priority,
                                     std::vector<ptpn::tdg::TimeSegment> intervals, int deadline = 0,
                                     std::vector<std::string> locks = {},
                                     std::optional<bool> preemptible = std::nullopt)
{
    ptpn::tdg::TaskSpec t;
    t.id = std::move(id);
    t.core = core;
    t.has_core = true;
    t.priority = priority;
    t.has_priority = true;
    t.deadline = deadline;
    t.has_deadline = deadline > 0;
    t.time = std::move(intervals);
    t.locks = std::move(locks);
    t.preemptible = preemptible;
    return t;
}

inline ptpn::tdg::TaskSpec make_isr(std::string id, int core, int irq_priority,
                                    std::vector<ptpn::tdg::TimeSegment> intervals, bool maskable = true,
                                    bool nested = false, int deadline = 0, std::vector<std::string> locks = {})
{
    ptpn::tdg::TaskSpec t = make_task(std::move(id), core, irq_priority, std::move(intervals), deadline,
                                      std::move(locks));
    t.is_isr = true;
    t.irq_priority = irq_priority;
    t.has_irq_priority = true;
    t.maskable = maskable;
    t.nested = nested;
    return t;
}

inline ptpn::tdg::EdgeSpec make_edge(std::string src, std::string dst,
                                     ptpn::tdg::EdgeKind kind = ptpn::tdg::EdgeKind::Precedence,
                                     std::optional<int> delay_min = std::nullopt,
                                     std::optional<int> delay_max = std::nullopt)
{
    ptpn::tdg::EdgeSpec e;
    e.source = std::move(src);
    e.target = std::move(dst);
    e.kind = kind;
    e.delay_min = delay_min;
    e.delay_max = delay_max;
    return e;
}

inline ptpn::tdg::PeriodicBinding make_periodic(std::string task, int period, int offset = 0, int jitter = 0,
                                                bool sporadic = false)
{
    return ptpn::tdg::PeriodicBinding{std::move(task), period, offset, jitter, sporadic};
}

inline ptpn::tdg::ResourceSpec make_resource(std::string id, ptpn::tdg::LockKind kind, int capacity = 1,
                                             std::optional<int> initial_tokens = std::nullopt,
                                             bool disable_irq = false)
{
    ptpn::tdg::ResourceSpec r;
    r.id = std::move(id);
    r.kind = kind;
    r.capacity = capacity;
    r.initial_tokens = initial_tokens;
    r.disable_irq = disable_irq;
    return r;
}

inline ptpn::engine::StateClassExplorer make_explorer(const ptpn::lower::LoweredSystem &sys,
                                                      ptpn::engine::ExplorationConfig config = {},
                                                      ptpn::engine::StateCanonicalizerFn canonicalizer = {})
{
    return ptpn::engine::StateClassExplorer(
        sys.net, config, ptpn::passes::ext::make_scheduler_rule(sys.trace.policy, sys.net, &sys.trace),
        ptpn::passes::build_job_probes(sys.net, sys.trace), std::move(canonicalizer));
}

inline ptpn::verify::AnalysisWorkflowResult run_workflow(const ptpn::tdg::Graph &graph,
                                                         const ptpn::verify::AnalysisOptions &opts = {})
{
    auto res = ptpn::verify::run_analysis_workflow(graph, opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return res.ok() ? std::move(res.value()) : ptpn::verify::AnalysisWorkflowResult{};
}

inline const ptpn::verify::TaskMetrics *find_task(const ptpn::verify::MetricsReport &report, std::string_view name)
{
    for (const auto &t : report.tasks)
    {
        if (t.name == name)
        {
            return &t;
        }
    }
    return nullptr;
}

inline const ptpn::verify::ChainMetrics *find_chain(const ptpn::verify::MetricsReport &report, std::string_view id)
{
    for (const auto &c : report.chains)
    {
        if (c.id == id)
        {
            return &c;
        }
    }
    return nullptr;
}

inline bool has_diagnostic(const ptpn::Diagnostics &diags, std::string_view code,
                           std::optional<std::string_view> subject = std::nullopt)
{
    for (const auto &entry : diags.entries())
    {
        if (entry.code != code)
        {
            continue;
        }
        if (!subject.has_value() || (entry.subject.has_value() && *entry.subject == *subject))
        {
            return true;
        }
    }
    return false;
}

inline ptpn::engine::StateClass make_exact_state(std::size_t id, const ptpn::petri::Net &net,
                                                 const ptpn::petri::Marking &marking,
                                                 const std::vector<std::size_t> &active,
                                                 const std::vector<std::pair<std::size_t, int>> &clocks)
{
    using namespace ptpn;
    engine::StateClass sc;
    sc.id = id;
    sc.marking = marking;
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        if (net.is_enabled(marking, TransitionId{t}))
        {
            sc.struct_enabled.push_back(t);
        }
    }
    sc.priority_enabled = active;
    std::sort(sc.priority_enabled.begin(), sc.priority_enabled.end());
    for (std::size_t t : sc.struct_enabled)
    {
        if (!engine::contains(sc.priority_enabled, t) && net.transition(TransitionId{t}).suspendable)
        {
            sc.suspended.push_back(t);
        }
    }
    sc.clock_vars.push_back({engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK});
    sc.exec_clock_of_transition.assign(net.num_transitions(), -1);
    for (const auto &[t, _] : clocks)
    {
        const int idx = static_cast<int>(sc.clock_vars.size());
        sc.clock_vars.push_back({engine::ClockKind::Execution, t, engine::NO_TASK});
        sc.exec_clock_of_transition[t] = idx;
    }
    sc.zone = engine::DBM(sc.clock_vars.size());
    for (std::size_t i = 0; i < clocks.size(); ++i)
    {
        const std::size_t ci = i + 1;
        sc.zone.set_constraint(0, ci, -clocks[i].second);
        sc.zone.set_constraint(ci, 0, clocks[i].second);
    }
    sc.zone.minimize();
    return sc;
}

} // namespace ptpn_test

#endif // PTPN_TEST_HELPERS_H
