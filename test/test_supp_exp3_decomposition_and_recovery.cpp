#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "io/tdg_json_reader.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

const verify::TaskMetrics *find_task(const verify::MetricsReport &report, const std::string &name)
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

verify::AnalysisWorkflowResult run_json_case(const std::string &json_text, const verify::AnalysisOptions &opts)
{
    const std::string path = ptpn_test::write_temp_file("supp_exp3_", ".json", json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_TRUE(graph_res.ok()) << graph_res.error();
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return std::move(res.value());
}

TEST(SuppExp3DecompositionAndRecovery, Case1AbfHwCostlessDecomposition)
{
    auto gres = io::read_tdg_json_file("benchmarks/fixtures/motivating-examples/hw.json");
    ASSERT_TRUE(gres.ok()) << gres.error();

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = verify::run_analysis_workflow(gres.value(), opts);
    ASSERT_TRUE(res.ok()) << res.error();
    ASSERT_TRUE(res.value().report.has_value());

    const auto *f = find_task(*res.value().report, "F");
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(f->wcrt.value, 19);

    const auto &dec = f->wcrt_decomposition;
    ASSERT_TRUE(dec.available);
    EXPECT_TRUE(dec.completed);
    EXPECT_EQ(dec.recovery_cost_param, 0);
    EXPECT_NEAR(dec.total_response, 19.0, 1e-6);
    EXPECT_NEAR(dec.initial_queue, 6.0, 1e-6);
    EXPECT_NEAR(dec.service_time, 10.0, 1e-6);
    EXPECT_NEAR(dec.interruption_time, 3.0, 1e-6);
    EXPECT_NEAR(dec.recovery_time, 0.0, 1e-6);
    EXPECT_NEAR(dec.first_dispatch_time, 6.0, 1e-6);
    EXPECT_NEAR(dec.first_dispatch_to_completion, 13.0, 1e-6);
    EXPECT_NEAR(dec.identity_residual, 0.0, 1e-6);
    EXPECT_EQ(dec.true_resumptions, 1);
    EXPECT_EQ(dec.recovery_firings, 0);
}

TEST(SuppExp3DecompositionAndRecovery, Case2FourCanonicalTrajectories)
{
    verify::AnalysisOptions opts;
    opts.compute_metrics = true;

    // (a) Initial wait only: H [2,2] & L [4,4] both ready at t=0.
    const std::string traj_a = R"({
  "graph": { "name": "Exp3_TrajA_InitialWaitOnly" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["H", "L"], "end": ["H", "L"]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";
    {
        const auto r = run_json_case(traj_a, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->wcrt_decomposition.available);
        EXPECT_NEAR(l->wcrt_decomposition.initial_queue, 2.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.service_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.interruption_time, 0.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.total_response, 6.0, 1e-6);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 0);
        EXPECT_NEAR(l->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    }

    // (b) Zero-progress co-instantaneous rescheduling: L@0 -> H1@1 [1,1] -> Z [0,0] (core 1) -> H2 [1,1].
    const std::string traj_b = R"({
  "graph": { "name": "Exp3_TrajB_ZeroProgressMerge" },
  "configuration": {
    "num_cpus": 2, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H2"],
    "periodic": [ { "task": "L", "period": 20, "offset": 0 }, { "task": "H1", "period": 20, "offset": 1 } ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] },
    { "id": "Z", "type": "task", "priority": 2, "core": 1, "time": [[0, 0, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] }
  ],
  "edges": [ { "source": "H1", "target": "Z", "label": "0" }, { "source": "Z", "target": "H2", "label": "0" } ]
})";
    {
        const auto r = run_json_case(traj_b, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->wcrt_decomposition.available);
        EXPECT_NEAR(l->wcrt_decomposition.initial_queue, 0.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.service_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.interruption_time, 2.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.total_response, 6.0, 1e-6);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 1);
        EXPECT_NEAR(l->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    }

    // (c) Two back-to-back higher-priority jobs during one suspension: H1@1 [1,1] + H2@2 [1,1] on Core 0.
    const std::string traj_c = R"({
  "graph": { "name": "Exp3_TrajC_BackToBackHighJobs" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H1", "H2"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H1", "period": 20, "offset": 1 },
      { "task": "H2", "period": 20, "offset": 2 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 3, "core": 0, "time": [[1, 1, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] }
  ],
  "edges": []
})";
    {
        const auto r = run_json_case(traj_c, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->wcrt_decomposition.available);
        EXPECT_NEAR(l->wcrt_decomposition.initial_queue, 0.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.service_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.interruption_time, 2.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.total_response, 6.0, 1e-6);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 1);
        EXPECT_NEAR(l->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    }

    // (d) True resumption followed by second preemption: H1@1 [1,1] + H2@4 [1,1].
    const std::string traj_d = R"({
  "graph": { "name": "Exp3_TrajD_TwoSeparatePreemptions" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H1", "H2"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H1", "period": 20, "offset": 1 },
      { "task": "H2", "period": 20, "offset": 4 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[1, 1, true]], "locks": [] }
  ],
  "edges": []
})";
    {
        const auto r = run_json_case(traj_d, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->wcrt_decomposition.available);
        EXPECT_NEAR(l->wcrt_decomposition.initial_queue, 0.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.service_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.interruption_time, 2.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.total_response, 6.0, 1e-6);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 2);
        EXPECT_NEAR(l->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    }
}

TEST(SuppExp3DecompositionAndRecovery, Case3NonCompletedJobMarkedUncompleted)
{
    const std::string starve_json = R"({
  "graph": { "name": "Exp3_Case3_Uncompleted" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H"],
    "periodic": [ { "task": "L", "period": 20, "offset": 0 }, { "task": "H", "period": 4, "offset": 1 } ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[4, 4, true]], "locks": [] }
  ],
  "edges": []
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(starve_json, opts);
    const auto *l = find_task(*res.report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->wcrt.infinite);
    EXPECT_TRUE(l->wcrt_decomposition.available);
    EXPECT_FALSE(l->wcrt_decomposition.completed);
}

TEST(SuppExp3DecompositionAndRecovery, Case4RecoveryCostZeroMatchesBaseline)
{
    auto gres = io::read_tdg_json_file("benchmarks/fixtures/motivating-examples/hw.json");
    ASSERT_TRUE(gres.ok()) << gres.error();

    verify::AnalysisOptions opts0;
    opts0.compute_metrics = true;
    opts0.recovery_cost = 0;
    const auto r0 = verify::run_analysis_workflow(gres.value(), opts0);
    ASSERT_TRUE(r0.ok());

    const auto *f = find_task(*r0.value().report, "F");
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(f->wcrt.value, 19);
    EXPECT_EQ(r0.value().report->recovery_cost, 0);
    EXPECT_EQ(f->wcrt_decomposition.recovery_firings, 0);
    EXPECT_NEAR(f->wcrt_decomposition.recovery_time, 0.0, 1e-6);
}

TEST(SuppExp3DecompositionAndRecovery, Case5BoundaryReschedulingUnderRecoveryCost)
{
    // Scaled x2 integer units of: L@0 needs 4, H1@1 needs 1, H2@5.5 needs 1 ->
    // L@0 [8,8], H1@2 [2,2], H2@11 [2,2].
    const std::string boundary_x2 = R"({
  "graph": { "name": "Exp3_Case5_BoundaryScaledX2" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H1", "H2"],
    "periodic": [
      { "task": "L", "period": 100, "offset": 0 },
      { "task": "H1", "period": 100, "offset": 2 },
      { "task": "H2", "period": 100, "offset": 11 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[8, 8, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";

    // delta = 0 (orig 0.0): L finishes at 10 (5.0), H2 does not preempt.
    {
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        opts.recovery_cost = 0;
        const auto r = run_json_case(boundary_x2, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->wcrt.value, 10);
        EXPECT_EQ(l->wcrt_decomposition.recovery_firings, 0);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 1);
    }

    // delta = 2 (orig 1.0): L is still executing at t=11 (h=7 < 8), gets preempted by H2,
    // triggers 2nd recovery -> L finishes at 16 (8.0), NOT post-hoc 10 + 1*2 = 12 (6.0)!
    {
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        opts.recovery_cost = 2;
        const auto r = run_json_case(boundary_x2, opts);
        const auto *l = find_task(*r.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->wcrt.value, 16);
        EXPECT_EQ(l->wcrt_decomposition.recovery_firings, 2);
        EXPECT_EQ(l->wcrt_decomposition.true_resumptions, 2);
        EXPECT_NEAR(l->wcrt_decomposition.initial_queue, 0.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.service_time, 8.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.interruption_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.recovery_time, 4.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.total_response, 16.0, 1e-6);
        EXPECT_NEAR(l->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    }
}

TEST(SuppExp3DecompositionAndRecovery, Case6AbfHwRecoveryCostSensitivity)
{
    auto gres = io::read_tdg_json_file("benchmarks/fixtures/motivating-examples/hw.json");
    ASSERT_TRUE(gres.ok()) << gres.error();

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    opts.recovery_cost = 1;
    const auto r1 = verify::run_analysis_workflow(gres.value(), opts);
    ASSERT_TRUE(r1.ok());
    const auto *f1 = find_task(*r1.value().report, "F");
    ASSERT_NE(f1, nullptr);
    EXPECT_GE(f1->wcrt.value, 20);
    ASSERT_TRUE(f1->wcrt_decomposition.available);
    EXPECT_NEAR(f1->wcrt_decomposition.identity_residual, 0.0, 1e-6);
    EXPECT_EQ(f1->wcrt_decomposition.recovery_firings, f1->wcrt_decomposition.true_resumptions);
}

TEST(SuppExp3DecompositionAndRecovery, Case7CliRecoveryCostAndDecompositionJson)
{
    const std::string input_path = ptpn_test::write_temp_file("supp_exp3_cli_", ".json", R"({
  "graph": { "name": "Exp3_CLI" },
  "configuration": {
    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
    "start": ["L"], "end": ["L", "H1", "H2"],
    "periodic": [
      { "task": "L", "period": 100, "offset": 0 },
      { "task": "H1", "period": 100, "offset": 2 },
      { "task": "H2", "period": 100, "offset": 11 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[8, 8, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})");
    const std::string metrics_path = ptpn_test::test_artifact_name("supp_exp3_metrics_", ".json");
    const auto cli = ptpn_test::run_cli(
        {"analyze", "-f", input_path, "--recovery-cost", "2", "--diagnostics", "json", "--export-metrics", metrics_path});

    std::string metrics_text;
    if (std::filesystem::exists(metrics_path))
    {
        metrics_text = ptpn_test::read_file(metrics_path);
        std::filesystem::remove(metrics_path);
    }
    std::filesystem::remove(input_path);

    ASSERT_EQ(cli.exit_code, 0) << cli.stderr_text;
    ASSERT_FALSE(metrics_text.empty());
    const auto mjson = nlohmann::json::parse(metrics_text);
    EXPECT_EQ(mjson.at("recovery_cost").get<int>(), 2);
    bool found_l = false;
    for (const auto &t : mjson.at("tasks"))
    {
        if (t.at("name") == "L")
        {
            found_l = true;
            EXPECT_EQ(t.at("wcrt").get<int>(), 16);
            ASSERT_TRUE(t.contains("wcrt_decomposition"));
            const auto &dec = t.at("wcrt_decomposition");
            EXPECT_NEAR(dec.at("total_response").get<double>(), 16.0, 1e-6);
            EXPECT_NEAR(dec.at("recovery_time").get<double>(), 4.0, 1e-6);
            EXPECT_EQ(dec.at("recovery_firings").get<int>(), 2);
            EXPECT_EQ(dec.at("true_resumptions").get<int>(), 2);
        }
    }
    EXPECT_TRUE(found_l);
}

} // namespace
