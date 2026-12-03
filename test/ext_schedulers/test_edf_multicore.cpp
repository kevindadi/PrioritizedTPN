#include <algorithm>
#include <cstddef>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/ids.h"
#include "engine/dbm/dbm.h"
#include "engine/explorer.h"
#include "engine/semantics.h"
#include "engine/state_class.h"
#include "lower/lower.h"
#include "lower/trace.h"
#include "model/ptpn/interval.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "model/tdg/policy.h"
#include "passes/ext_schedulers/edf_fifo_llf.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"

namespace
{

using ptpn::engine::BranchConstraint;
using ptpn::engine::ClockKind;
using ptpn::engine::ExplorationConfig;
using ptpn::engine::PolicyBranch;
using ptpn::engine::PolicyContext;
using ptpn::engine::StateClass;
using ptpn::lower::LoweredSystem;
using ptpn::lower::TaskTrace;
using ptpn::passes::ext::EdfRule;
using ptpn::petri::Net;
using ptpn::petri::NetBuilder;
using ptpn::petri::PlaceId;
using ptpn::petri::TimeInterval;
using ptpn::petri::TransitionId;
using ptpn::tdg::SchedulePolicy;
using ptpn::verify::MetricsReport;
using ptpn::verify::TaskMetrics;

namespace tdg = ptpn::tdg;
namespace petri = ptpn::petri;
namespace state_class = ptpn::engine;

tdg::Graph parse_tdg(const std::string &json)
{
    return ptpn_test::parse_tdg(json);
}

LoweredSystem lower(const tdg::Graph &graph)
{
    return ptpn::lower::lower_tdg(graph);
}

std::size_t find_transition(const petri::Net &net, const std::string &name)
{
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        if (net.transition(TransitionId{t}).name == name)
        {
            return t;
        }
    }
    return SIZE_MAX;
}

std::size_t chain_transition(const LoweredSystem &sys, const std::string &task, std::size_t position)
{
    const TaskTrace *trace = sys.trace.find_task(task);
    EXPECT_NE(trace, nullptr) << task;
    if (trace == nullptr || (position % 2) == 0 || ((position - 1) / 2) >= trace->all_transitions.size())
    {
        return SIZE_MAX;
    }
    return trace->all_transitions[(position - 1) / 2].index();
}

MetricsReport analyze(const LoweredSystem &sys, std::size_t max_states = 50000)
{
    ExplorationConfig config;
    config.max_states = max_states;
    auto explorer = ptpn_test::make_explorer(sys, config);
    explorer.build();
    EXPECT_FALSE(explorer.statistics().truncated);
    auto analyzer = ptpn_test::make_metrics_analyzer(explorer, sys, /*exact=*/true);
    return analyzer.analyze();
}

const TaskMetrics &task_metrics(const MetricsReport &report, const std::string &name)
{
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(),
                                 [&](const TaskMetrics &task) { return task.name == name; });
    EXPECT_NE(it, report.tasks.end()) << "missing task metrics for " << name;
    static const TaskMetrics kEmpty;
    return it == report.tasks.end() ? kEmpty : *it;
}

std::size_t task_ordinal(const std::vector<TaskTrace> &tasks, const std::string &name)
{
    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        if (tasks[i].name == name)
        {
            return i;
        }
    }
    return SIZE_MAX;
}

void expect_rejected(const std::string &json, const std::string &message_substring)
{
    try
    {
        (void)lower(parse_tdg(json));
        FAIL() << "expected lowering to reject the model";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find(message_substring), std::string::npos)
            << "unexpected message: " << error.what();
    }
}

// Two statically partitioned cores with two one-shot jobs each. The relative
// deadline orders disagree across cores (B is earliest on core 0, D on core 1),
// so a global EDF ordering would serialize them. Per-core EDF dispatches one
// job on each core concurrently:
//   t=0: B and D run (1 unit each)
//   t=1: A and C run (2 units each)
// Response times: A = 3, B = 1, C = 3, D = 1.
const char *kTwoCoresJson = R"({
  "graph": {"name": "EdfTwoCores"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1},
      {"task": "C", "tokens": 1},
      {"task": "D", "tokens": 1}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0, "deadline": 10,
     "time": [[2, 2]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1, "deadline": 10,
     "time": [[2, 2]], "locks": []},
    {"id": "D", "type": "task", "priority": 0, "core": 1, "deadline": 2,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// Equal deadlines on both cores: every per-core tie is feasible, so the
// Cartesian product is 2 choices on core 0 x 2 choices on core 1 = 4 branches.
const char *kFourWayTieJson = R"({
  "graph": {"name": "EdfFourWayTie"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1},
      {"task": "C", "tokens": 1},
      {"task": "D", "tokens": 1}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "D", "type": "task", "priority": 0, "core": 1, "deadline": 5,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// Core 0 is busy with two tied one-shot jobs; core 1 has no in-flight job but
// its periodic release `C_fire` is a structurally enabled control transition.
const char *kIdleCoreJson = R"({
  "graph": {"name": "EdfIdleCore"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1}
    ],
    "periodic": [
      {"task": "C", "period": 10}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1, "deadline": 10,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// Two cores with two started one-shot jobs each. At r = 0 only B can be
// earliest on core 0 and only C on core 1. Relaxing r_A to [0,4] makes both A
// and B feasible on core 0 while core 1 stays fixed to C: the core-0 order is
// independent of the core-1 order.
const char *kIndependentOrdersJson = R"({
  "graph": {"name": "EdfIndependentOrders"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1},
      {"task": "C", "tokens": 1},
      {"task": "D", "tokens": 1}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0, "deadline": 10,
     "time": [[1, 1]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0, "deadline": 8,
     "time": [[1, 1]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1, "deadline": 5,
     "time": [[1, 1]], "locks": []},
    {"id": "D", "type": "task", "priority": 0, "core": 1, "deadline": 7,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// ---------------------------------------------------------------------------
// 1. Per-core EDF selection, no cross-core ordering, known WCRT values
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, PerCoreSelectionProducesKnownResponseTimes)
{
    const LoweredSystem sys = lower(parse_tdg(kTwoCoresJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Edf);

    const std::vector<TaskTrace> &tasks = sys.trace.tasks;
    ASSERT_EQ(tasks.size(), 4u);
    EXPECT_EQ(tasks[task_ordinal(tasks, "A")].core, 0);
    EXPECT_EQ(tasks[task_ordinal(tasks, "B")].core, 0);
    EXPECT_EQ(tasks[task_ordinal(tasks, "C")].core, 1);
    EXPECT_EQ(tasks[task_ordinal(tasks, "D")].core, 1);

    const MetricsReport report = analyze(sys);
    const TaskMetrics &a = task_metrics(report, "A");
    const TaskMetrics &b = task_metrics(report, "B");
    const TaskMetrics &c = task_metrics(report, "C");
    const TaskMetrics &d = task_metrics(report, "D");

    EXPECT_EQ(a.wcrt.value, 3);
    EXPECT_EQ(b.wcrt.value, 1);
    EXPECT_EQ(c.wcrt.value, 3);
    EXPECT_EQ(d.wcrt.value, 1);
    EXPECT_FALSE(a.wcrt.infinite);
    EXPECT_FALSE(b.wcrt.infinite);
    EXPECT_FALSE(c.wcrt.infinite);
    EXPECT_FALSE(d.wcrt.infinite);
    EXPECT_TRUE(report.schedulable);
}

// ---------------------------------------------------------------------------
// 2. Per-core ties: the Cartesian product is enumerated
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, PerCoreTiesEnumerateCartesianProduct)
{
    const LoweredSystem sys = lower(parse_tdg(kFourWayTieJson));
    auto explorer = ptpn_test::make_explorer(sys);

    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_EQ(initials.size(), 4u);

    const std::size_t a_get_core = chain_transition(sys, "A", 1);
    const std::size_t b_get_core = chain_transition(sys, "B", 1);
    const std::size_t c_get_core = chain_transition(sys, "C", 1);
    const std::size_t d_get_core = chain_transition(sys, "D", 1);
    ASSERT_NE(a_get_core, SIZE_MAX);
    ASSERT_NE(b_get_core, SIZE_MAX);
    ASSERT_NE(c_get_core, SIZE_MAX);
    ASSERT_NE(d_get_core, SIZE_MAX);

    int core0_a = 0;
    int core0_b = 0;
    int core1_c = 0;
    int core1_d = 0;
    for (const StateClass &state : initials)
    {
        const bool picks_a = state_class::contains(state.priority_enabled, a_get_core);
        const bool picks_b = state_class::contains(state.priority_enabled, b_get_core);
        const bool picks_c = state_class::contains(state.priority_enabled, c_get_core);
        const bool picks_d = state_class::contains(state.priority_enabled, d_get_core);
        EXPECT_NE(picks_a, picks_b);
        EXPECT_NE(picks_c, picks_d);
        core0_a += picks_a ? 1 : 0;
        core0_b += picks_b ? 1 : 0;
        core1_c += picks_c ? 1 : 0;
        core1_d += picks_d ? 1 : 0;
    }
    EXPECT_EQ(core0_a, 2);
    EXPECT_EQ(core0_b, 2);
    EXPECT_EQ(core1_c, 2);
    EXPECT_EQ(core1_d, 2);

    EdfRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    const std::vector<PolicyBranch> branches = rule.branches(
        initials.front().struct_enabled, sys.net, PolicyContext{sys.net, &initials.front(), nullptr, probes});
    ASSERT_EQ(branches.size(), 4u);
    for (const PolicyBranch &branch : branches)
    {
        EXPECT_EQ(branch.active.size(), 2u);
        EXPECT_EQ(branch.constraints.size(), 2u);
    }
}

// ---------------------------------------------------------------------------
// 3. One idle core: control transitions combine with the busy core choice
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, IdleCoreControlTransitionsCombineWithBusyCoreChoice)
{
    const LoweredSystem sys = lower(parse_tdg(kIdleCoreJson));
    auto explorer = ptpn_test::make_explorer(sys);

    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_EQ(initials.size(), 2u);

    const std::size_t a_get_core = chain_transition(sys, "A", 1);
    const std::size_t b_get_core = chain_transition(sys, "B", 1);
    const std::size_t c_get_core = chain_transition(sys, "C", 1);
    const std::size_t c_fire = find_transition(sys.net, "C_fire");
    ASSERT_NE(a_get_core, SIZE_MAX);
    ASSERT_NE(b_get_core, SIZE_MAX);
    ASSERT_NE(c_get_core, SIZE_MAX);
    ASSERT_NE(c_fire, SIZE_MAX);
    ASSERT_LT(sys.net.transition(TransitionId{c_fire}).core, 0);

    int a_branches = 0;
    int b_branches = 0;
    for (const StateClass &state : initials)
    {
        EXPECT_TRUE(state_class::contains(state.priority_enabled, c_fire));
        const bool picks_a = state_class::contains(state.priority_enabled, a_get_core);
        const bool picks_b = state_class::contains(state.priority_enabled, b_get_core);
        EXPECT_NE(picks_a, picks_b);
        EXPECT_FALSE(state_class::contains(state.priority_enabled, c_get_core));
        a_branches += picks_a ? 1 : 0;
        b_branches += picks_b ? 1 : 0;
    }
    EXPECT_EQ(a_branches, 1);
    EXPECT_EQ(b_branches, 1);
}

// ---------------------------------------------------------------------------
// 4. Deadline orders on different cores are independent
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, DeadlineOrdersAreIndependentAcrossCores)
{
    const LoweredSystem sys = lower(parse_tdg(kIndependentOrdersJson));
    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_EQ(initials.size(), 1u);

    const std::vector<TaskTrace> &tasks = sys.trace.tasks;
    const std::size_t ordinal_a = task_ordinal(tasks, "A");
    const std::size_t ordinal_b = task_ordinal(tasks, "B");
    const std::size_t ordinal_c = task_ordinal(tasks, "C");
    const std::size_t ordinal_d = task_ordinal(tasks, "D");
    ASSERT_NE(ordinal_a, SIZE_MAX);
    ASSERT_NE(ordinal_b, SIZE_MAX);
    ASSERT_NE(ordinal_c, SIZE_MAX);
    ASSERT_NE(ordinal_d, SIZE_MAX);

    const std::size_t a_get_core = chain_transition(sys, "A", 1);
    const std::size_t b_get_core = chain_transition(sys, "B", 1);
    const std::size_t c_get_core = chain_transition(sys, "C", 1);
    const std::size_t d_get_core = chain_transition(sys, "D", 1);
    ASSERT_NE(a_get_core, SIZE_MAX);
    ASSERT_NE(b_get_core, SIZE_MAX);
    ASSERT_NE(c_get_core, SIZE_MAX);
    ASSERT_NE(d_get_core, SIZE_MAX);

    StateClass relaxed = initials.front();
    const int r_a = relaxed.release_index(ordinal_a);
    ASSERT_GT(r_a, 0);
    const std::size_t r_a_index = static_cast<std::size_t>(r_a);
    relaxed.zone.set_constraint(r_a_index, 0, 4);
    for (std::size_t j = 1; j < relaxed.zone.size(); ++j)
    {
        if (j != r_a_index)
        {
            relaxed.zone.set_constraint(r_a_index, j, 4);
        }
    }
    relaxed.zone.minimize();
    ASSERT_TRUE(relaxed.zone.is_consistent());

    EdfRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    const std::vector<PolicyBranch> branches =
        rule.branches(relaxed.struct_enabled, sys.net, PolicyContext{sys.net, &relaxed, nullptr, probes});
    ASSERT_EQ(branches.size(), 2u);

    const PolicyBranch *a_branch = nullptr;
    const PolicyBranch *b_branch = nullptr;
    for (const PolicyBranch &branch : branches)
    {
        const bool picks_a = state_class::contains(branch.active, a_get_core);
        const bool picks_b = state_class::contains(branch.active, b_get_core);
        EXPECT_NE(picks_a, picks_b);
        EXPECT_TRUE(state_class::contains(branch.active, c_get_core));
        EXPECT_FALSE(state_class::contains(branch.active, d_get_core));
        if (picks_a)
        {
            a_branch = &branch;
        }
        else
        {
            b_branch = &branch;
        }
    }
    ASSERT_NE(a_branch, nullptr);
    ASSERT_NE(b_branch, nullptr);

    ASSERT_EQ(a_branch->constraints.size(), 2u);
    ASSERT_EQ(b_branch->constraints.size(), 2u);

    const auto &a_core0 = a_branch->constraints.front();
    EXPECT_EQ(a_core0.domain, ClockKind::Release);
    EXPECT_EQ(a_core0.left_task, ordinal_a);
    EXPECT_EQ(a_core0.right_task, ordinal_b);
    EXPECT_EQ(a_core0.bound, -2);
    const auto &b_core0 = b_branch->constraints.front();
    EXPECT_EQ(b_core0.domain, ClockKind::Release);
    EXPECT_EQ(b_core0.left_task, ordinal_b);
    EXPECT_EQ(b_core0.right_task, ordinal_a);
    EXPECT_EQ(b_core0.bound, 2);

    for (const PolicyBranch *branch : {a_branch, b_branch})
    {
        const BranchConstraint &core1 = branch->constraints.back();
        EXPECT_EQ(core1.domain, ClockKind::Release);
        EXPECT_EQ(core1.left_task, ordinal_c);
        EXPECT_EQ(core1.right_task, ordinal_d);
        EXPECT_EQ(core1.bound, 2);
    }
}

// ---------------------------------------------------------------------------
// 5. Direct branch check: no cross-core clock comparisons
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, BranchConstraintsNeverReferenceCrossCorePairs)
{
    const LoweredSystem sys = lower(parse_tdg(kFourWayTieJson));
    const std::vector<TaskTrace> &tasks = sys.trace.tasks;

    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_FALSE(initials.empty());

    EdfRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    for (const StateClass &state : initials)
    {
        const std::vector<PolicyBranch> branches =
            rule.branches(state.struct_enabled, sys.net, PolicyContext{sys.net, &state, nullptr, probes});
        ASSERT_FALSE(branches.empty());
        for (const PolicyBranch &branch : branches)
        {
            ASSERT_EQ(branch.constraints.size(), 2u);
            for (const BranchConstraint &constraint : branch.constraints)
            {
                ASSERT_LT(constraint.left_task, tasks.size());
                ASSERT_LT(constraint.right_task, tasks.size());
                EXPECT_EQ(tasks[constraint.left_task].core, tasks[constraint.right_task].core)
                    << "constraint compares tasks on different cores";
                EXPECT_EQ(constraint.domain, ClockKind::Release);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 6. Multi-core guards
// ---------------------------------------------------------------------------

TEST(EdfMultiCoreTest, RejectsUnsupportedMultiCoreModels)
{
    // num_cpus below one.
    expect_rejected(R"({
    "graph": {"name": "EdfNoCpus"},
    "configuration": {"num_cpus": 0, "cores_per_cpu": 1, "policy": "edf",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "deadline": 5, "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "num_cpus >= 1");

    // Task core outside the declared core range.
    expect_rejected(R"({
    "graph": {"name": "EdfCoreOutOfRange"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 2,
               "deadline": 5, "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "outside [0, 2)");

    // More than one core per CPU (per-core parallelism is not modeled).
    expect_rejected(R"({
    "graph": {"name": "EdfCoresPerCpu"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 2, "policy": "edf",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "deadline": 5, "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "cores_per_cpu == 1");

    // Fork/join.
    expect_rejected(R"({
    "graph": {"name": "EdfFork"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [
      {"id": "A", "type": "task", "priority": 0, "core": 0,
       "deadline": 5, "time": [[1, 1]], "locks": []},
      {"id": "F", "type": "fork", "core": 0, "time": [[1, 1]]}
    ],
    "edges": []
  })",
                    "fork/join");

    // Locks.
    expect_rejected(R"({
    "graph": {"name": "EdfLocksMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "shared_locks": ["m"],
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "deadline": 5, "time": [[1, 1]], "locks": ["m"]}],
    "edges": []
  })",
                    "does not include locks");

    // Dependency-driven EDF chains across fixed cores are supported as lock-free
    // single-in-flight chains and are tested in test_stage2_schedulers_and_locks.cpp.

    // Capacity above one (queued jobs are outside the supported class).
    expect_rejected(R"({
    "graph": {"name": "EdfCapacityTwoMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "task_place_capacity": 2,
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "deadline": 5, "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "task_place_capacity == 1");

    // More than one initial job for a task.
    expect_rejected(R"({
    "graph": {"name": "EdfTwoStartsMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "start": [{"task": "A", "tokens": 2}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "deadline": 5, "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "at most one initial job");

    // A periodic release that overlaps a mid-chain job is rejected at the
    // successor state instead of being queued into the single job slot.
    const LoweredSystem overlap_sys = lower(parse_tdg(R"({
    "graph": {"name": "EdfOverlapMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "edf",
                      "periodic": [{"task": "A", "period": 2}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 1,
               "deadline": 4, "time": [[3, 3]], "locks": []}],
    "edges": []
  })"));
    auto overlap_explorer = ptpn_test::make_explorer(overlap_sys);
    try
    {
        overlap_explorer.build(10000);
        FAIL() << "expected the overlapping release to be rejected";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("one job per task"), std::string::npos)
            << "unexpected message: " << error.what();
    }
}

// A net whose TaskTrace core disagrees with its chain transitions is rejected by
// the rule itself, even when the lowering validator is bypassed.
TEST(EdfMultiCoreTest, RejectsChainTransitionOnWrongCore)
{
    NetBuilder builder;
    const PlaceId entry = builder.add_place("A_entry", 1, true, 1);
    const TransitionId get_core = builder.add_transition("A_get_core", TimeInterval(0, 0), 0, 0, false);
    const PlaceId ready = builder.add_place("A_ready", 1, true);
    const TransitionId exec = builder.add_transition("A_exec", TimeInterval(1, 1), 0, 1, true);
    const PlaceId exit = builder.add_place("A_exit", 1, true);
    builder.add_pre_arc(entry, get_core);
    builder.add_post_arc(get_core, ready);
    builder.add_pre_arc(ready, exec);
    builder.add_post_arc(exec, exit);

    LoweredSystem sys;
    sys.net = builder.build();
    sys.trace.policy = SchedulePolicy::Edf;
    TaskTrace task;
    task.name = "A";
    task.core = 0;
    task.deadline = 5;
    task.wcet = 1;
    task.bcet = 1;
    task.entry_place = entry;
    task.exit_place = exit;
    task.all_places = {entry, ready, exit};
    task.in_flight_places = {entry, ready};
    task.admitted_places = {ready};
    task.all_transitions = {get_core, exec};
    task.exec_transitions = {exec};
    task.completion_transitions = {exec};
    sys.trace.tasks.push_back(std::move(task));
    sys.trace.rebuild_index();

    try
    {
        EdfRule rule(sys.net, sys.trace);
        FAIL() << "expected EDF to reject a chain transition on the wrong core";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("chain transition"), std::string::npos)
            << "unexpected message: " << error.what();
    }
}

} // namespace
