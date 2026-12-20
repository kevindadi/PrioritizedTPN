#include <algorithm>
#include <cstddef>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "passes/cone_projection.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;
using ptpn_test::load_tdg;

ptpn::lower::LoweredSystem lower_json(const std::string &json)
{
    return ptpn_test::lower_tdg_json(json);
}

lower::LoweredSystem lower_file(const std::string &path)
{
    return ptpn_test::lower_tdg_file(path);
}

std::vector<std::string> cone_task_names(const lower::LoweredSystem &sys, const std::string &focus)
{
    const lower::LoweredSystem cone = passes::project_task_cone(sys, focus);
    std::vector<std::string> names;
    names.reserve(cone.trace.tasks.size());
    for (const auto &t : cone.trace.tasks)
    {
        names.push_back(t.name);
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool contains(const std::vector<std::string> &values, const std::string &value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}

const char *kIndependentCores = R"({
  "graph": {"name": "IndependentCores"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "periodic": [{"task": "A", "period": 10}, {"task": "B", "period": 12}]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 2, "core": 0, "time": [[2, 2]], "locks": []},
    {"id": "B", "type": "task", "priority": 1, "core": 1, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

const char *kSharedLock = R"({
  "graph": {"name": "SharedLock"},
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "shared_locks": ["mutex0"],
    "policy": "fixed"
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [2, 2], [1, 1]], "locks": ["mutex0"]},
    {"id": "B", "type": "task", "priority": 1, "core": 1,
     "time": [[1, 1], [2, 2], [1, 1]], "locks": ["mutex0"]}
  ],
  "edges": []
})";

const char *kDependencyChain = R"({
  "graph": {"name": "DependencyChain"},
  "configuration": {
    "num_cpus": 3,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "periodic": [{"task": "A", "period": 10}]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 3, "core": 0, "time": [[2, 2]], "locks": []},
    {"id": "B", "type": "task", "priority": 2, "core": 1, "time": [[2, 2]], "locks": []},
    {"id": "C", "type": "task", "priority": 1, "core": 2, "time": [[2, 2]], "locks": []}
  ],
  "edges": [
    {"source": "A", "target": "B", "label": "1"},
    {"source": "B", "target": "C", "label": "1"}
  ]
})";

const verify::TaskMetrics *find_task(const verify::MetricsReport &report, const std::string &name)
{
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(),
                                 [&](const verify::TaskMetrics &metrics) { return metrics.name == name; });
    return it == report.tasks.end() ? nullptr : &*it;
}

void expect_same_task_metrics(const verify::TaskMetrics &expected, const verify::TaskMetrics &actual)
{
    EXPECT_EQ(actual.name, expected.name);
    EXPECT_EQ(actual.wcrt.value, expected.wcrt.value);
    EXPECT_EQ(actual.wcrt.infinite, expected.wcrt.infinite);
    EXPECT_EQ(actual.wcrt_lb.value, expected.wcrt_lb.value);
    EXPECT_EQ(actual.wcrt_lb.infinite, expected.wcrt_lb.infinite);
    EXPECT_EQ(actual.bcet, expected.bcet);
    EXPECT_EQ(actual.wcet, expected.wcet);
    EXPECT_EQ(actual.deadline_missed, expected.deadline_missed);
    EXPECT_EQ(actual.local_deadlock, expected.local_deadlock);
}

void expect_cone_metrics_match_full_net(const lower::LoweredSystem &full_sys, const std::string &label)
{
    auto full_graph = ptpn_test::make_explorer(full_sys);
    const std::size_t full_states = full_graph.build(100000);
    ASSERT_FALSE(full_graph.statistics().truncated) << label << " exceeded the test state cap";
    auto full_analyzer = ptpn_test::make_metrics_analyzer(full_graph, full_sys, /*exact=*/true);
    const verify::MetricsReport full_report = full_analyzer.analyze();
    ASSERT_GT(full_report.tasks.size(), 0u);
    EXPECT_EQ(full_states, full_graph.statistics().total_states);

    for (const auto &expected : full_report.tasks)
    {
        SCOPED_TRACE(label + " task " + expected.name);
        const lower::LoweredSystem cone_sys = passes::project_task_cone(full_sys, expected.name);

        auto cone_graph = ptpn_test::make_explorer(cone_sys);
        cone_graph.build(100000);
        ASSERT_FALSE(cone_graph.statistics().truncated)
            << "cone for " << expected.name << " exceeded the test state cap";
        auto cone_analyzer = ptpn_test::make_metrics_analyzer(cone_graph, cone_sys, /*exact=*/true);
        const verify::MetricsReport cone_report = cone_analyzer.analyze();
        const verify::TaskMetrics *actual = find_task(cone_report, expected.name);
        ASSERT_NE(actual, nullptr) << "cone analysis dropped the focus task";
        expect_same_task_metrics(expected, *actual);
    }
}

void expect_cone_metrics_match_full_graph(const std::string &path)
{
    expect_cone_metrics_match_full_net(lower_file(path), path);
}

} // namespace

TEST(ConeProjection, IndependentCoresExcludeEachOther)
{
    const lower::LoweredSystem sys = lower_json(kIndependentCores);
    ASSERT_NE(sys.trace.find_task("A"), nullptr);
    ASSERT_NE(sys.trace.find_task("B"), nullptr);

    const std::vector<std::string> cone_a = cone_task_names(sys, "A");
    const std::vector<std::string> cone_b = cone_task_names(sys, "B");

    EXPECT_TRUE(contains(cone_a, "A"));
    EXPECT_FALSE(contains(cone_a, "B"));
    EXPECT_TRUE(contains(cone_b, "B"));
    EXPECT_FALSE(contains(cone_b, "A"));

    const lower::LoweredSystem projected_a = passes::project_task_cone(sys, "A");
    EXPECT_LT(projected_a.net.num_places(), sys.net.num_places());
    EXPECT_LT(projected_a.net.num_transitions(), sys.net.num_transitions());
    expect_cone_metrics_match_full_net(sys, "independent-cores");
}

TEST(ConeProjection, SharedLockPullsBothHoldersIntoEachCone)
{
    const lower::LoweredSystem sys = lower_json(kSharedLock);
    ASSERT_NE(sys.trace.find_task("A"), nullptr);
    ASSERT_NE(sys.trace.find_task("B"), nullptr);
    ASSERT_EQ(sys.trace.find_task("A")->locks.size(), 1u);
    ASSERT_EQ(sys.trace.find_task("B")->locks.size(), 1u);

    const std::vector<std::string> cone_a = cone_task_names(sys, "A");
    const std::vector<std::string> cone_b = cone_task_names(sys, "B");

    EXPECT_TRUE(contains(cone_a, "A"));
    EXPECT_TRUE(contains(cone_a, "B"));
    EXPECT_TRUE(contains(cone_b, "A"));
    EXPECT_TRUE(contains(cone_b, "B"));

    const lower::LoweredSystem projected = passes::project_task_cone(sys, "A");
    EXPECT_EQ(projected.trace.lock_places.count("mutex0"), 1u);
}

TEST(ConeProjection, DependencyChainIncludesAllPredecessors)
{
    const lower::LoweredSystem sys = lower_json(kDependencyChain);
    for (const char *task : {"A", "B", "C"})
    {
        ASSERT_NE(sys.trace.find_task(task), nullptr) << task;
    }
    ASSERT_EQ(sys.trace.find_task("A")->core, 0);
    ASSERT_EQ(sys.trace.find_task("B")->core, 1);
    ASSERT_EQ(sys.trace.find_task("C")->core, 2);

    const std::vector<std::string> cone_c = cone_task_names(sys, "C");

    EXPECT_TRUE(contains(cone_c, "C"));
    EXPECT_TRUE(contains(cone_c, "B"));
    EXPECT_TRUE(contains(cone_c, "A"));

    expect_cone_metrics_match_full_net(sys, "dependency-chain");
}

TEST(ConeProjection, PerTaskMetricsMatchFullGraph)
{
    for (const char *path : {"benchmarks/fixtures/s-bench/a.json", "benchmarks/fixtures/s-bench/b.json",
                             "benchmarks/fixtures/p-bench/initial.json", "benchmarks/fixtures/p-bench/no-period.json"})
    {
        SCOPED_TRACE(path);
        expect_cone_metrics_match_full_graph(path);
    }
}

TEST(ConeProjection, UnknownTaskThrows)
{
    const lower::LoweredSystem sys = lower_json(kIndependentCores);
    EXPECT_THROW(static_cast<void>(passes::project_task_cone(sys, "missing")), std::invalid_argument);
}

TEST(PriorityWcrt, DropsLowerPriorityPeriodicInterleavingsAndPreservesResponse)
{
    const auto input = ptpn_test::write_temp_file("ptpn", ".json", R"({
    "graph": {"name": "PriorityProjection"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": [{"task": "H"}, {"task": "A"}],
      "periodic": [{"task": "L", "period": 3}]},
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "time": [[3, 4]], "locks": []},
      {"id": "A", "type": "task", "priority": 2, "deadline": 9,
       "time": [[2, 3]], "locks": []},
      {"id": "L", "type": "task", "priority": 1, "time": [[1, 2]], "locks": []}],
    "edges": []
  })");
    const auto full = ptpn_test::run_cli({"tdg", "-f", input, "--diagnostics", "json"});
    const auto reduced = ptpn_test::run_cli({"tdg", "-f", input, "--priority-wcrt", "A", "--diagnostics", "json"});
    // L misses its own deadline in the full system. The target meets its deadline.
    ASSERT_EQ(full.exit_code, 6) << full.stdout_text << full.stderr_text;
    ASSERT_EQ(reduced.exit_code, 0) << reduced.stdout_text << reduced.stderr_text;
    const auto baseline = nlohmann::json::parse(full.stdout_text).at("result").at("analysis");
    const auto focused = nlohmann::json::parse(reduced.stdout_text).at("result").at("analysis");
    ASSERT_EQ(focused.at("tasks").size(), 1u);
    const auto &task = focused.at("tasks").at(0);
    ASSERT_EQ(task.at("task"), "A");
    EXPECT_EQ(task.at("wcrt"), 7);
    EXPECT_EQ(task.at("verdict"), "meets");
    EXPECT_TRUE(task.at("wcrt_exact").get<bool>());
    EXPECT_EQ(focused.at("scope").at("task"), "A");
    EXPECT_TRUE(focused.at("schedulable").is_null());
    EXPECT_TRUE(focused.at("deadlock").is_null());
    EXPECT_TRUE(focused.at("local_deadlocks").is_null());
    EXPECT_LT(focused.at("states").get<size_t>(), baseline.at("states").get<size_t>());
    bool matched = false;
    for (const auto &row : baseline.at("tasks"))
    {
        if (row.at("task") == "A")
        {
            matched = true;
            EXPECT_EQ(row.at("wcrt"), task.at("wcrt"));
            EXPECT_EQ(row.at("verdict"), task.at("verdict"));
        }
    }
    EXPECT_TRUE(matched);
}

TEST(PriorityWcrt, RejectsSharedLocksAndDependencies)
{
    for (const char *model : {kSharedLock, kDependencyChain})
    {
        const auto input = ptpn_test::write_temp_file("ptpn", ".json", model);
        const auto run = ptpn_test::run_cli({"tdg", "-f", input, "--priority-wcrt", "A", "--diagnostics", "json"});
        ASSERT_EQ(run.exit_code, 4) << run.stdout_text << run.stderr_text;
        EXPECT_NE(run.stdout_text.find("E-UNS-001"), std::string::npos);
    }
}

TEST(PriorityWcrt, KeepsTiedForegroundJobsAndReportsExactDeadlineMiss)
{
    const auto input = ptpn_test::write_temp_file("ptpn", ".json", R"({
    "graph": {"name": "PriorityProjectionTies"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
      "start": [{"task": "H"}, {"task": "A"}, {"task": "B"}],
      "periodic": [{"task": "L", "period": 3}, {"task": "R", "period": 2}]},
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "time": [[4, 4]], "locks": []},
      {"id": "A", "type": "task", "priority": 2, "deadline": 7,
       "time": [[2, 2]], "locks": []},
      {"id": "B", "type": "task", "priority": 2, "time": [[5, 5]], "locks": []},
      {"id": "L", "type": "task", "priority": 1, "time": [[1, 1]], "locks": []},
      {"id": "R", "type": "task", "core": 1, "priority": 9,
       "time": [[1, 1]], "locks": []}],
    "edges": []
  })");
    const auto metrics = ptpn_test::test_artifact_name("priority", ".json");
    const auto run = ptpn_test::run_cli(
        {"tdg", "-f", input, "--priority-wcrt", "A", "--diagnostics", "json", "--export-metrics", metrics});
    ASSERT_EQ(run.exit_code, 6) << run.stdout_text << run.stderr_text;
    const auto report = nlohmann::json::parse(ptpn_test::read_file(metrics));
    EXPECT_EQ(report.at("scope").at("task"), "A");
    ASSERT_EQ(report.at("tasks").size(), 1u);
    const auto &task = report.at("tasks").at(0);
    EXPECT_EQ(task.at("wcrt"), 11);
    EXPECT_EQ(task.at("verdict"), "misses");
    EXPECT_TRUE(task.at("wcrt_exact").get<bool>());
    EXPECT_FALSE(task.at("wcrt_capped").get<bool>());
}
