#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>

#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "tdg_test_helpers.h"

namespace
{

using namespace ptpn;

std::size_t find_place(const petri::Net &net, const std::string &name)
{
    for (std::size_t p = 0; p < net.num_places(); ++p)
    {
        if (net.place(PlaceId{p}).name == name)
        {
            return p;
        }
    }
    return SIZE_MAX;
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

const char *kBaseGraph = R"({
  "graph": {"name": "SelfLoop"},
  "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed"},
  "nodes": [
    {"id": "A", "type": "task", "priority": 1, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

const char *kSelfLoopGraph = R"({
  "graph": {"name": "SelfLoop"},
  "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed"},
  "nodes": [
    {"id": "A", "type": "task", "priority": 1, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": [{"source": "A", "target": "A", "label": "10"}]
})";

} // namespace

TEST(Tdg2pnLoweringTest, ExplicitDeadlineIsPropagatedToTaskTrace)
{
    const std::string explicit_deadline = R"({
    "graph": {"name": "Deadline"},
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "periodic": [{"task": "A", "period": 10}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0, "deadline": 6,
       "time": [[2, 2]], "locks": []}
    ],
    "edges": []
  })";
    const lower::LoweredSystem explicit_sys = ptpn_test::lower_tdg_json(explicit_deadline);
    const auto *explicit_info = explicit_sys.trace.find_task("A");
    ASSERT_NE(explicit_info, nullptr);
    EXPECT_EQ(explicit_info->period, 10);
    EXPECT_EQ(explicit_info->deadline, 6);

    const std::string implicit_deadline = R"({
    "graph": {"name": "Deadline"},
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "periodic": [{"task": "A", "period": 10}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0,
       "time": [[2, 2]], "locks": []}
    ],
    "edges": []
  })";
    const lower::LoweredSystem implicit_sys = ptpn_test::lower_tdg_json(implicit_deadline);
    const auto *implicit_info = implicit_sys.trace.find_task("A");
    ASSERT_NE(implicit_info, nullptr);
    EXPECT_EQ(implicit_info->deadline, 10);
}

TEST(Tdg2pnLoweringTest, SelfLoopEdgeIsIgnored)
{
    const lower::LoweredSystem plain = ptpn_test::lower_tdg_json(kBaseGraph);
    const lower::LoweredSystem looped = ptpn_test::lower_tdg_json(kSelfLoopGraph);

    EXPECT_EQ(looped.net.num_places(), plain.net.num_places());
    EXPECT_EQ(looped.net.num_transitions(), plain.net.num_transitions());
    EXPECT_EQ(find_place(looped.net, "Adeadline"), SIZE_MAX);
    EXPECT_EQ(find_place(looped.net, "Atimeout"), SIZE_MAX);
    EXPECT_EQ(find_transition(looped.net, "Acomplete"), SIZE_MAX);
    EXPECT_EQ(find_transition(looped.net, "Aout"), SIZE_MAX);
}

TEST(Tdg2pnLoweringTest, PeriodicReleaseAppliesDespiteSelfLoopEdge)
{
    const std::string json = R"({
    "graph": {"name": "SelfLoopPeriodic"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "periodic": [{"task": "A", "period": 10}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0, "time": [[2, 2]], "locks": []}
    ],
    "edges": [{"source": "A", "target": "A", "label": "10"}]
  })";

    const lower::LoweredSystem sys = ptpn_test::lower_tdg_json(json);
    EXPECT_NE(find_place(sys.net, "A_period"), SIZE_MAX);
    EXPECT_NE(find_transition(sys.net, "A_fire"), SIZE_MAX);
}

TEST(Tdg2pnLoweringTest, SpinLockCriticalSectionIsNotSuspendable)
{
    const std::string spin_lock = R"({
    "graph": {"name": "SpinLock"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed"},
    "nodes": [
      {"id": "W", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [2, 2], [1, 1]], "locks": ["spin1"]}
    ],
    "edges": []
  })";
    const lower::LoweredSystem spin_sys = ptpn_test::lower_tdg_json(spin_lock);
    EXPECT_TRUE(spin_sys.net.transition(TransitionId{find_transition(spin_sys.net, "W_exec_1")}).suspendable);
    EXPECT_FALSE(spin_sys.net.transition(TransitionId{find_transition(spin_sys.net, "W_exec_2")}).suspendable);
    EXPECT_TRUE(spin_sys.net.transition(TransitionId{find_transition(spin_sys.net, "W_exec_3")}).suspendable);

    std::string mutex_lock = spin_lock;
    const std::size_t position = mutex_lock.find("spin1");
    ASSERT_NE(std::string::npos, position);
    mutex_lock.replace(position, 5, "mutex1");
    const lower::LoweredSystem mutex_sys = ptpn_test::lower_tdg_json(mutex_lock);
    for (const char *name : {"W_exec_1", "W_exec_2", "W_exec_3"})
    {
        EXPECT_TRUE(mutex_sys.net.transition(TransitionId{find_transition(mutex_sys.net, name)}).suspendable) << name;
    }
}

TEST(Tdg2pnLoweringTest, NestedLocksKeepEveryCoveredSegmentNonSuspendable)
{
    const std::string nested = R"({
    "graph": {"name": "NestedLocks"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed"},
    "nodes": [
      {"id": "W", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [2, 2], [3, 3], [2, 2], [1, 1]], "locks": ["spin1", "mutex1"]}
    ],
    "edges": []
  })";
    const lower::LoweredSystem sys = ptpn_test::lower_tdg_json(nested);
    const bool expected[] = {true, false, false, false, true};
    for (std::size_t index = 0; index < 5; ++index)
    {
        const std::string name = "W_exec_" + std::to_string(index + 1);
        EXPECT_EQ(expected[index], sys.net.transition(TransitionId{find_transition(sys.net, name)}).suspendable)
            << name;
    }
}
