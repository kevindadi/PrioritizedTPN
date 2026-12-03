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
#include "passes/ext_schedulers/policy_common.h"
#include "passes/probes.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"

namespace
{

using ptpn::engine::BranchConstraint;
using ptpn::engine::ClockKind;
using ptpn::engine::contains;
using ptpn::engine::DBM;
using ptpn::engine::ExplorationConfig;
using ptpn::engine::PolicyBranch;
using ptpn::engine::PolicyContext;
using ptpn::engine::StateClass;
using ptpn::lower::LoweredSystem;
using ptpn::lower::LoweringTrace;
using ptpn::lower::TaskTrace;
using ptpn::passes::ext::FifoRule;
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

// Hand-built, standard non-preemptive task chain without a structural CPU
// place:
//   entry -(get_core,[0,0])-> ready -(exec,[C,C])-> exit
struct HandTask
{
    std::string name;
    PlaceId entry{0};
    PlaceId ready{0};
    PlaceId exit{0};
    TransitionId get_core{0};
    TransitionId exec{0};
};

HandTask add_hand_task(NetBuilder &builder, LoweringTrace &trace, const std::string &name, int wcet, int core)
{
    HandTask task;
    task.name = name;
    task.entry = builder.add_place(name + "_entry", 1, true, 1);
    task.get_core = builder.add_transition(name + "_get_core", TimeInterval(0, 0), 0, core, false);
    task.ready = builder.add_place(name + "_ready", 1, true);
    task.exec = builder.add_transition(name + "_exec", TimeInterval(wcet, wcet), 0, core, false);
    task.exit = builder.add_place(name + "_exit", 1, true);
    builder.add_pre_arc(task.entry, task.get_core, 1);
    builder.add_post_arc(task.get_core, task.ready, 1);
    builder.add_pre_arc(task.ready, task.exec, 1);
    builder.add_post_arc(task.exec, task.exit, 1);

    TaskTrace tt;
    tt.name = name;
    tt.core = core;
    tt.priority = 0;
    tt.wcet = wcet;
    tt.bcet = wcet;
    tt.deadline = 10;
    tt.entry_place = task.entry;
    tt.exit_place = task.exit;
    tt.all_places = {task.entry, task.ready, task.exit};
    tt.in_flight_places = {task.entry, task.ready};
    tt.admitted_places = {task.ready};
    tt.all_transitions = {task.get_core, task.exec};
    tt.exec_transitions = {task.exec};
    tt.completion_transitions = {task.exec};
    trace.tasks.push_back(std::move(tt));
    return task;
}

void finalize_hand_trace(LoweringTrace &trace, SchedulePolicy policy)
{
    trace.policy = policy;
    std::sort(trace.tasks.begin(), trace.tasks.end(),
              [](const TaskTrace &a, const TaskTrace &b) { return a.name < b.name; });
    trace.rebuild_index();
}

// Two statically partitioned cores, each with a long one-shot job and a
// periodic arrival:
//   core 0: L0 [6,6] at 0; A releases at 4 and waits for L0, response 3.
//   core 1: L1 [2,2] at 0; B releases at 2, response 1.
// L0 response 6 and L1 response 2. A single global FIFO queue would serialize
// the cores and inflate these values.
const char *kTwoCoresJson = R"({
  "graph": {"name": "FifoTwoCores"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "fifo",
    "start": [
      {"task": "L0", "tokens": 1},
      {"task": "L1", "tokens": 1}
    ],
    "periodic": [
      {"task": "A", "period": 4},
      {"task": "B", "period": 2}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0,
     "time": [[1, 1]], "locks": []},
    {"id": "L0", "type": "task", "priority": 0, "core": 0,
     "time": [[6, 6]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 1,
     "time": [[1, 1]], "locks": []},
    {"id": "L1", "type": "task", "priority": 0, "core": 1,
     "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

// Two one-shot jobs per core, all released together: every per-core arrival
// tie is feasible, so the Cartesian product is 2 x 2 = 4 branches.
const char *kFourWayTieJson = R"({
  "graph": {"name": "FifoFourWayTie"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "fifo",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1},
      {"task": "C", "tokens": 1},
      {"task": "D", "tokens": 1}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0,
     "time": [[2, 2]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0,
     "time": [[2, 2]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1,
     "time": [[2, 2]], "locks": []},
    {"id": "D", "type": "task", "priority": 0, "core": 1,
     "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

// Core 0 has two tied in-flight jobs; core 1 has no in-flight job but its
// periodic release is a structurally enabled control transition.
const char *kIdleCoreJson = R"({
  "graph": {"name": "FifoIdleCore"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "fifo",
    "start": [
      {"task": "A", "tokens": 1},
      {"task": "B", "tokens": 1}
    ],
    "periodic": [
      {"task": "C", "period": 10}
    ]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 0, "core": 0,
     "time": [[1, 1]], "locks": []},
    {"id": "B", "type": "task", "priority": 0, "core": 0,
     "time": [[1, 1]], "locks": []},
    {"id": "C", "type": "task", "priority": 0, "core": 1,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// ---------------------------------------------------------------------------
// 1. Per-core FIFO selection, no cross-core serialization, known WCRT values
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, PerCoreFifoProducesKnownResponseTimes)
{
    const LoweredSystem sys = lower(parse_tdg(kTwoCoresJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Fifo);

    const std::vector<TaskTrace> &tasks = sys.trace.tasks;
    ASSERT_EQ(tasks.size(), 4u);
    EXPECT_EQ(tasks[task_ordinal(tasks, "A")].core, 0);
    EXPECT_EQ(tasks[task_ordinal(tasks, "L0")].core, 0);
    EXPECT_EQ(tasks[task_ordinal(tasks, "B")].core, 1);
    EXPECT_EQ(tasks[task_ordinal(tasks, "L1")].core, 1);

    const MetricsReport report = analyze(sys);
    const TaskMetrics &a = task_metrics(report, "A");
    const TaskMetrics &l0 = task_metrics(report, "L0");
    const TaskMetrics &b = task_metrics(report, "B");
    const TaskMetrics &l1 = task_metrics(report, "L1");

    EXPECT_EQ(a.wcrt.value, 3);
    EXPECT_EQ(l0.wcrt.value, 6);
    EXPECT_EQ(b.wcrt.value, 1);
    EXPECT_EQ(l1.wcrt.value, 2);
    EXPECT_FALSE(a.wcrt.infinite);
    EXPECT_FALSE(l0.wcrt.infinite);
    EXPECT_FALSE(b.wcrt.infinite);
    EXPECT_FALSE(l1.wcrt.infinite);
    EXPECT_TRUE(report.schedulable);

    EXPECT_EQ(a.max_preemptions, 0);
    EXPECT_EQ(l0.max_preemptions, 0);
    EXPECT_EQ(b.max_preemptions, 0);
    EXPECT_EQ(l1.max_preemptions, 0);
}

// ---------------------------------------------------------------------------
// 2. Per-core arrival ties enumerate the Cartesian product
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, PerCoreTiesEnumerateCartesianProduct)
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
        const bool picks_a = contains(state.priority_enabled, a_get_core);
        const bool picks_b = contains(state.priority_enabled, b_get_core);
        const bool picks_c = contains(state.priority_enabled, c_get_core);
        const bool picks_d = contains(state.priority_enabled, d_get_core);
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

    FifoRule rule(sys.net, sys.trace);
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
// 3. Arrival orders are local to a core and independent across cores
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, ArrivalOrdersAreIndependentAcrossCores)
{
    const LoweredSystem sys = lower(parse_tdg(kFourWayTieJson));
    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_EQ(initials.size(), 4u);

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
    DBM zone(relaxed.zone.size());
    const auto pin = [&](std::size_t ordinal, int value) {
        const int index = relaxed.release_index(ordinal);
        ASSERT_GT(index, 0);
        zone.set_constraint(static_cast<std::size_t>(index), 0, value);
        zone.set_constraint(0, static_cast<std::size_t>(index), -value);
    };
    pin(ordinal_a, 5);
    pin(ordinal_b, 5);
    pin(ordinal_c, 5);
    pin(ordinal_d, 3);
    zone.minimize();
    ASSERT_TRUE(zone.is_consistent());
    relaxed.zone = zone;

    FifoRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    const std::vector<PolicyBranch> branches =
        rule.branches(relaxed.struct_enabled, sys.net, PolicyContext{sys.net, &relaxed, nullptr, probes});
    ASSERT_EQ(branches.size(), 2u); // {A, C} and {B, C}

    int a_branches = 0;
    int b_branches = 0;
    for (const PolicyBranch &branch : branches)
    {
        const bool picks_a = contains(branch.active, a_get_core);
        const bool picks_b = contains(branch.active, b_get_core);
        EXPECT_NE(picks_a, picks_b);
        EXPECT_TRUE(contains(branch.active, c_get_core));
        EXPECT_FALSE(contains(branch.active, d_get_core));
        a_branches += picks_a ? 1 : 0;
        b_branches += picks_b ? 1 : 0;

        ASSERT_EQ(branch.constraints.size(), 2u);
        bool saw_core0 = false;
        bool saw_core1 = false;
        for (const BranchConstraint &constraint : branch.constraints)
        {
            EXPECT_EQ(constraint.domain, ClockKind::Release);
            EXPECT_EQ(constraint.bound, 0);
            EXPECT_EQ(tasks[constraint.left_task].core, tasks[constraint.right_task].core)
                << "constraint compares tasks on different cores";
            const bool core0_pair = (constraint.left_task == ordinal_a && constraint.right_task == ordinal_b) ||
                                    (constraint.left_task == ordinal_b && constraint.right_task == ordinal_a);
            const bool core1_pair = (constraint.left_task == ordinal_c && constraint.right_task == ordinal_d) ||
                                    (constraint.left_task == ordinal_d && constraint.right_task == ordinal_c);
            EXPECT_TRUE(core0_pair || core1_pair);
            saw_core0 = saw_core0 || core0_pair;
            saw_core1 = saw_core1 || core1_pair;
        }
        EXPECT_TRUE(saw_core0);
        EXPECT_TRUE(saw_core1);
    }
    EXPECT_EQ(a_branches, 1);
    EXPECT_EQ(b_branches, 1);
}

// ---------------------------------------------------------------------------
// 4. An idle core's control transition combines with the busy core choice
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, IdleCoreControlTransitionsCombineWithBusyCoreChoice)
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
        EXPECT_TRUE(contains(state.priority_enabled, c_fire));
        const bool picks_a = contains(state.priority_enabled, a_get_core);
        const bool picks_b = contains(state.priority_enabled, b_get_core);
        EXPECT_NE(picks_a, picks_b);
        EXPECT_FALSE(contains(state.priority_enabled, c_get_core));
        a_branches += picks_a ? 1 : 0;
        b_branches += picks_b ? 1 : 0;
    }
    EXPECT_EQ(a_branches, 1);
    EXPECT_EQ(b_branches, 1);
}

// ---------------------------------------------------------------------------
// 5. Direct branch check: no cross-core arrival constraints
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, BranchConstraintsNeverReferenceCrossCorePairs)
{
    const LoweredSystem sys = lower(parse_tdg(kFourWayTieJson));
    const std::vector<TaskTrace> &tasks = sys.trace.tasks;

    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_FALSE(initials.empty());

    FifoRule rule(sys.net, sys.trace);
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
                EXPECT_EQ(constraint.bound, 0);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 6. Rule-level per-core non-preemption without a structural CPU place
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, BusyCoreExcludesPendingDispatchWithoutCpuPlaces)
{
    NetBuilder builder;
    LoweredSystem sys;
    const HandTask running = add_hand_task(builder, sys.trace, "R", 3, 0);
    const HandTask pending = add_hand_task(builder, sys.trace, "P", 1, 0);
    const HandTask core1_a = add_hand_task(builder, sys.trace, "C", 1, 1);
    const HandTask core1_b = add_hand_task(builder, sys.trace, "D", 1, 1);
    sys.net = builder.build();
    finalize_hand_trace(sys.trace, SchedulePolicy::Fifo);
    ASSERT_TRUE(sys.trace.cpu_places.empty());

    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_EQ(initials.size(), 4u);

    StateClass busy = initials.front();
    busy.marking[running.entry.index()] = 0;
    busy.marking[running.ready.index()] = 1;
    const ptpn::engine::TransitionSet struct_enabled = ptpn::engine::structural_enabled(sys.net, busy.marking);
    EXPECT_TRUE(contains(struct_enabled, running.exec.index()));
    EXPECT_TRUE(contains(struct_enabled, pending.get_core.index()));
    EXPECT_TRUE(contains(struct_enabled, core1_a.get_core.index()));
    EXPECT_TRUE(contains(struct_enabled, core1_b.get_core.index()));

    FifoRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    const std::vector<PolicyBranch> branches =
        rule.branches(struct_enabled, sys.net, PolicyContext{sys.net, &busy, nullptr, probes});
    ASSERT_EQ(branches.size(), 2u);

    int c_branches = 0;
    int d_branches = 0;
    for (const PolicyBranch &branch : branches)
    {
        EXPECT_TRUE(contains(branch.active, running.exec.index()));
        EXPECT_FALSE(contains(branch.active, pending.get_core.index()));
        const bool picks_c = contains(branch.active, core1_a.get_core.index());
        const bool picks_d = contains(branch.active, core1_b.get_core.index());
        EXPECT_NE(picks_c, picks_d);
        c_branches += picks_c ? 1 : 0;
        d_branches += picks_d ? 1 : 0;
    }
    EXPECT_EQ(c_branches, 1);
    EXPECT_EQ(d_branches, 1);
}

TEST(FifoMultiCoreTest, RejectsTwoRunningJobsOnOneCoreWithoutCpuPlaces)
{
    NetBuilder builder;
    LoweredSystem sys;
    const HandTask first = add_hand_task(builder, sys.trace, "R1", 2, 0);
    const HandTask second = add_hand_task(builder, sys.trace, "R2", 2, 0);
    sys.net = builder.build();
    finalize_hand_trace(sys.trace, SchedulePolicy::Fifo);
    ASSERT_TRUE(sys.trace.cpu_places.empty());

    auto explorer = ptpn_test::make_explorer(sys);
    const std::vector<StateClass> initials = explorer.compute_initial_classes();
    ASSERT_FALSE(initials.empty());

    StateClass two_running = initials.front();
    two_running.marking[first.entry.index()] = 0;
    two_running.marking[first.ready.index()] = 1;
    two_running.marking[second.entry.index()] = 0;
    two_running.marking[second.ready.index()] = 1;
    const ptpn::engine::TransitionSet struct_enabled = ptpn::engine::structural_enabled(sys.net, two_running.marking);

    FifoRule rule(sys.net, sys.trace);
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    try
    {
        (void)rule.branches(struct_enabled, sys.net, PolicyContext{sys.net, &two_running, nullptr, probes});
        FAIL() << "expected FIFO to reject two running jobs on one core";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("at most one running job per real core"), std::string::npos)
            << "unexpected message: " << error.what();
    }
}

// ---------------------------------------------------------------------------
// 7. Multi-core guards
// ---------------------------------------------------------------------------

TEST(FifoMultiCoreTest, RejectsUnsupportedMultiCoreModels)
{
    // num_cpus below one.
    expect_rejected(R"({
    "graph": {"name": "FifoNoCpus"},
    "configuration": {"num_cpus": 0, "cores_per_cpu": 1, "policy": "fifo",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "num_cpus >= 1");

    // Task core outside the declared core range.
    expect_rejected(R"({
    "graph": {"name": "FifoCoreOutOfRange"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 2,
               "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "outside [0, 2)");

    // More than one core per CPU (per-core parallelism is not modeled).
    expect_rejected(R"({
    "graph": {"name": "FifoCoresPerCpu"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 2, "policy": "fifo",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "cores_per_cpu == 1");

    // Locks.
    expect_rejected(R"({
    "graph": {"name": "FifoLocksMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "shared_locks": ["m"],
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "time": [[1, 1]], "locks": ["m"]}],
    "edges": []
  })",
                    "does not include locks");

    // Fork/join.
    expect_rejected(R"({
    "graph": {"name": "FifoForkMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [
      {"id": "A", "type": "task", "priority": 0, "core": 0,
       "time": [[1, 1]], "locks": []},
      {"id": "F", "type": "fork", "core": 0, "time": [[1, 1]]}
    ],
    "edges": []
  })",
                    "fork/join");

    // Dependency-driven release between tasks on different cores.
    expect_rejected(R"({
    "graph": {"name": "FifoDependencyMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "periodic": [{"task": "A", "period": 10},
                                   {"task": "B", "period": 10}]},
    "nodes": [
      {"id": "A", "type": "task", "priority": 0, "core": 0,
       "time": [[1, 1]], "locks": []},
      {"id": "B", "type": "task", "priority": 0, "core": 1,
       "time": [[1, 1]], "locks": []}
    ],
    "edges": [{"source": "A", "target": "B", "label": "10"}]
  })",
                    "dependency-driven releases");

    // Capacity above one (queued jobs are outside the supported class).
    expect_rejected(R"({
    "graph": {"name": "FifoCapacityTwoMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "task_place_capacity": 2,
                      "start": [{"task": "A", "tokens": 1}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "task_place_capacity == 1");

    // More than one initial job for a task.
    expect_rejected(R"({
    "graph": {"name": "FifoTwoStartsMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "start": [{"task": "A", "tokens": 2}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 0,
               "time": [[1, 1]], "locks": []}],
    "edges": []
  })",
                    "at most one initial job");

    // A periodic release that overlaps a mid-chain job is rejected at the
    // successor state instead of being queued into the single job slot.
    const LoweredSystem overlap_sys = lower(parse_tdg(R"({
    "graph": {"name": "FifoOverlapMultiCore"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fifo",
                      "periodic": [{"task": "A", "period": 2}]},
    "nodes": [{"id": "A", "type": "task", "priority": 0, "core": 1,
               "time": [[3, 3]], "locks": []}],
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

// The rule itself rejects a chain transition whose core disagrees with
// TaskTrace, even when the lowering validator is bypassed.
TEST(FifoMultiCoreTest, RejectsChainTransitionOnWrongCore)
{
    NetBuilder builder;
    const PlaceId entry = builder.add_place("A_entry", 1, true, 1);
    const TransitionId get_core = builder.add_transition("A_get_core", TimeInterval(0, 0), 0, 1, false);
    const PlaceId ready = builder.add_place("A_ready", 1, true);
    const TransitionId exec = builder.add_transition("A_exec", TimeInterval(1, 1), 0, 1, false);
    const PlaceId exit = builder.add_place("A_exit", 1, true);
    builder.add_pre_arc(entry, get_core);
    builder.add_post_arc(get_core, ready);
    builder.add_pre_arc(ready, exec);
    builder.add_post_arc(exec, exit);

    LoweredSystem sys;
    sys.net = builder.build();
    sys.trace.policy = SchedulePolicy::Fifo;
    TaskTrace task;
    task.name = "A";
    task.core = 0; // transitions are on core 1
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
        FifoRule rule(sys.net, sys.trace);
        FAIL() << "expected FIFO to reject a chain transition on the wrong core";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("chain transition"), std::string::npos)
            << "unexpected message: " << error.what();
    }
}

} // namespace
