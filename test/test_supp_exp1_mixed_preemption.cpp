#include <algorithm>
#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "io/json_writers.h"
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

const verify::ChainMetrics *find_chain(const verify::MetricsReport &report, const std::string &id)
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

verify::AnalysisWorkflowResult run_json_case(const std::string &json_text, const verify::AnalysisOptions &opts = {})
{
    const std::string path = ptpn_test::write_temp_file("supp_exp1_", ".json", json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_TRUE(graph_res.ok()) << graph_res.error();
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return std::move(res.value());
}

double trace_total_duration(const std::vector<verify::WitnessStep> &trace)
{
    double sum = 0.0;
    for (const auto &step : trace)
    {
        sum += step.duration;
    }
    return sum;
}

std::string make_minimal_lh_case(bool l_preemptible, bool simultaneous_at_zero)
{
    const std::string l_seg = l_preemptible ? "[4, 4, true]" : "[4, 4, false]";
    if (simultaneous_at_zero)
    {
        return std::string(R"({
  "graph": { "name": "Exp1_Case3_Simultaneous" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L", "H"],
    "end": ["L", "H"]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [)") +
               l_seg + R"(], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";
    }

    return std::string(R"({
  "graph": { "name": "Exp1_LH" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H"],
    "periodic": [
      { "task": "H", "period": 20, "offset": 1 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [)") +
           l_seg + R"(], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";
}

TEST(SuppExp1MixedPreemption, Case1PreemptibleLvsH)
{
    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(make_minimal_lh_case(/*l_preemptible=*/true, /*simultaneous=*/false), opts);
    ASSERT_TRUE(res.report.has_value());
    const auto &report = *res.report;

    const auto *l = find_task(report, "L");
    const auto *h = find_task(report, "H");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(h, nullptr);

    EXPECT_EQ(l->wcrt.value, 6);
    EXPECT_EQ(l->bcrt.value, 6);
    EXPECT_EQ(l->worst_interference.value, 2);
    EXPECT_EQ(l->worst_initial_wait.value, 0);
    EXPECT_EQ(l->max_preemptions, 1);

    EXPECT_EQ(h->wcrt.value, 2);
    EXPECT_EQ(h->bcrt.value, 2);
    EXPECT_EQ(h->worst_initial_wait.value, 0);
    EXPECT_EQ(h->worst_blocking.value, 0);

    ASSERT_EQ(l->worst_case_trace.size(), 3u);
    EXPECT_EQ(l->worst_case_trace[0].transition, "H_offset_fire");
    EXPECT_NEAR(l->worst_case_trace[0].duration, 1.0, 1e-6);
    EXPECT_NEAR(trace_total_duration(l->worst_case_trace), 6.0, 1e-6);
    EXPECT_NEAR(l->worst_case_trace[1].duration, 2.0, 1e-6);
    EXPECT_NEAR(l->worst_case_trace[2].duration, 3.0, 1e-6);
}

TEST(SuppExp1MixedPreemption, Case2NonPreemptibleLBlocksH)
{
    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(make_minimal_lh_case(/*l_preemptible=*/false, /*simultaneous=*/false), opts);
    ASSERT_TRUE(res.report.has_value());
    const auto &report = *res.report;

    const auto *l = find_task(report, "L");
    const auto *h = find_task(report, "H");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(h, nullptr);

    EXPECT_EQ(l->wcrt.value, 4);
    EXPECT_EQ(l->bcrt.value, 4);
    EXPECT_EQ(l->worst_interference.value, 0);
    EXPECT_EQ(l->worst_initial_wait.value, 0);
    EXPECT_EQ(l->max_preemptions, 0);

    EXPECT_EQ(h->wcrt.value, 5);
    EXPECT_EQ(h->bcrt.value, 2);
    EXPECT_EQ(h->worst_initial_wait.value, 3);
    EXPECT_EQ(h->worst_blocking.value, 3);
    EXPECT_NEAR(trace_total_duration(h->worst_case_trace), 5.0, 1e-6);
}

TEST(SuppExp1MixedPreemption, Case3SimultaneousReleaseReadyNonPreemptibleCannotPreemptPriority)
{
    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(make_minimal_lh_case(/*l_preemptible=*/false, /*simultaneous=*/true), opts);
    ASSERT_TRUE(res.report.has_value());
    const auto &report = *res.report;

    const auto *l = find_task(report, "L");
    const auto *h = find_task(report, "H");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(h, nullptr);

    EXPECT_EQ(h->wcrt.value, 2);
    EXPECT_EQ(h->worst_initial_wait.value, 0);
    EXPECT_EQ(h->worst_blocking.value, 0);

    EXPECT_EQ(l->wcrt.value, 6);
    EXPECT_EQ(l->worst_initial_wait.value, 2);
    EXPECT_EQ(l->max_preemptions, 0);
    EXPECT_NEAR(trace_total_duration(l->worst_case_trace), 6.0, 1e-6);
}

TEST(SuppExp1MixedPreemption, Case4SplitSegmentBoundaryDelayedPreemption)
{
    const std::string json_text = R"({
  "graph": { "name": "Exp1_Case4_SplitBoundary" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L_seg1"],
    "end": ["L_seg2", "H"],
    "periodic": [
      { "task": "H", "period": 20, "offset": 1 }
    ],
    "chains": [
      { "id": "L", "tasks": ["L_seg1", "L_seg2"], "deadline": 10 }
    ]
  },
  "nodes": [
    { "id": "L_seg1", "type": "task", "priority": 1, "core": 0, "time": [[2, 2, false]], "locks": [] },
    { "id": "L_seg2", "type": "task", "priority": 1, "core": 0, "time": [[2, 2, false]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": [
    { "source": "L_seg1", "target": "L_seg2", "label": "0" }
  ]
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto &report = *res.report;

    const auto *l1 = find_task(report, "L_seg1");
    const auto *l2 = find_task(report, "L_seg2");
    const auto *h = find_task(report, "H");
    const auto *chain_l = find_chain(report, "L");
    ASSERT_NE(l1, nullptr);
    ASSERT_NE(l2, nullptr);
    ASSERT_NE(h, nullptr);
    ASSERT_NE(chain_l, nullptr);

    EXPECT_EQ(l1->wcrt.value, 2);
    EXPECT_EQ(h->wcrt.value, 3);
    EXPECT_EQ(h->worst_initial_wait.value, 1);
    EXPECT_EQ(h->worst_blocking.value, 1);
    EXPECT_EQ(l2->wcrt.value, 4);
    EXPECT_EQ(l2->worst_initial_wait.value, 2);
    EXPECT_EQ(chain_l->wcrt.value, 6);
    EXPECT_EQ(chain_l->bcrt.value, 6);
    EXPECT_EQ(chain_l->worst_case_path.size(), 4u);
    EXPECT_NEAR(trace_total_duration(chain_l->worst_case_trace), 6.0, 1e-6);
}

TEST(SuppExp1MixedPreemption, Case5EqualPriorityArbitraryTieAndZeroDurationOrdering)
{
    const std::string equal_prio_pos = R"({
  "graph": { "name": "Exp1_Case5_EqualPrioPos" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["A", "B"],
    "end": ["A", "B"]
  },
  "nodes": [
    { "id": "A", "type": "task", "priority": 5, "core": 0, "time": [[2, 2, false]], "locks": [] },
    { "id": "B", "type": "task", "priority": 5, "core": 0, "time": [[3, 3, false]], "locks": [] }
  ],
  "edges": []
})";

    verify::AnalysisOptions arb_opts;
    arb_opts.compute_metrics = true;
    arb_opts.tie_mode = petri::TieMode::Arbitrary;
    arb_opts.build_scg_graph = true;
    const auto pos_res = run_json_case(equal_prio_pos, arb_opts);
    ASSERT_TRUE(pos_res.report.has_value());

    const auto *a = find_task(*pos_res.report, "A");
    const auto *b = find_task(*pos_res.report, "B");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);

    // Under Arbitrary tie, either A or B can win at t=0, and the winner holds ownership throughout.
    EXPECT_EQ(a->bcrt.value, 2);
    EXPECT_EQ(a->wcrt.value, 5);
    EXPECT_EQ(a->max_preemptions, 0);
    EXPECT_EQ(b->bcrt.value, 3);
    EXPECT_EQ(b->wcrt.value, 5);
    EXPECT_EQ(b->max_preemptions, 0);

    // Zero-duration co-instantaneous events enumerate both firing orders under Arbitrary tie.
    const std::string zero_dur_json = R"({
  "graph": { "name": "Exp1_Case5_ZeroDuration" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["Z1", "Z2"],
    "end": ["Z1", "Z2"]
  },
  "nodes": [
    { "id": "Z1", "type": "task", "priority": 5, "core": 0, "time": [[0, 0, true]], "locks": [] },
    { "id": "Z2", "type": "task", "priority": 5, "core": 0, "time": [[0, 0, true]], "locks": [] }
  ],
  "edges": []
})";

    const auto zero_arb = run_json_case(zero_dur_json, arb_opts);
    ASSERT_TRUE(zero_arb.report.has_value());
    ASSERT_TRUE(zero_arb.graph.has_value());
    ASSERT_GE(zero_arb.graph->num_vertices(), 2u);
    std::vector<std::size_t> in_deg(zero_arb.graph->num_vertices(), 0);
    for (std::size_t v = 0; v < zero_arb.graph->num_vertices(); ++v)
    {
        for (const auto &rec : zero_arb.graph->out_edges(v))
        {
            if (rec.target < in_deg.size())
            {
                ++in_deg[rec.target];
            }
        }
    }
    std::set<int> first_edges_arb;
    for (std::size_t v = 0; v < zero_arb.graph->num_vertices(); ++v)
    {
        if (in_deg[v] == 0)
        {
            for (const auto &rec : zero_arb.graph->out_edges(v))
            {
                first_edges_arb.insert(rec.weight.transition_id);
            }
        }
    }
    EXPECT_EQ(first_edges_arb.size(), 2u);

    const auto *z1 = find_task(*zero_arb.report, "Z1");
    const auto *z2 = find_task(*zero_arb.report, "Z2");
    ASSERT_NE(z1, nullptr);
    ASSERT_NE(z2, nullptr);
    EXPECT_EQ(z1->wcrt.value, 0);
    EXPECT_EQ(z2->wcrt.value, 0);

    verify::AnalysisOptions fifo_opts = arb_opts;
    fifo_opts.tie_mode = petri::TieMode::Fifo;
    const auto zero_fifo = run_json_case(zero_dur_json, fifo_opts);
    ASSERT_TRUE(zero_fifo.report.has_value());
    ASSERT_TRUE(zero_fifo.graph.has_value());
    EXPECT_EQ(zero_fifo.graph->num_vertices(), zero_arb.graph->num_vertices());
}

TEST(SuppExp1MixedPreemption, Case6SelfReEnablingProtectedSegmentRearbitrates)
{
    const std::string json_text = R"({
  "graph": { "name": "Exp1_Case6_SelfReEnabling" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H"],
    "periodic": [
      { "task": "L", "period": 4, "offset": 0 },
      { "task": "H", "period": 16, "offset": 2 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, false]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json_case(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto *l = find_task(*res.report, "L");
    const auto *h = find_task(*res.report, "H");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(h, nullptr);

    // At t=4, L's first instance completes and L immediately re-enables a fresh instance,
    // which must re-arbitrate against waiting H (prio 2 > prio 1), so H runs [4,6] and L_2 waits [4,6].
    EXPECT_EQ(h->wcrt.value, 4);
    EXPECT_EQ(h->worst_initial_wait.value, 2);
    EXPECT_EQ(l->wcrt.value, 6);
    EXPECT_EQ(l->bcrt.value, 4);
    EXPECT_EQ(l->worst_initial_wait.value, 2);
}

TEST(SuppExp1MixedPreemption, Case7CliExportMetricsAndDiagnosticsFields)
{
    const std::string input_path =
        ptpn_test::write_temp_file("supp_exp1_cli_", ".json", make_minimal_lh_case(false, false));
    const std::string metrics_path = ptpn_test::test_artifact_name("supp_exp1_metrics_", ".json");

    const auto cli =
        ptpn_test::run_cli({"analyze", "-f", input_path, "--diagnostics", "json", "--export-metrics", metrics_path});

    std::string metrics_text;
    if (std::filesystem::exists(metrics_path))
    {
        metrics_text = ptpn_test::read_file(metrics_path);
        std::filesystem::remove(metrics_path);
    }
    std::filesystem::remove(input_path);

    ASSERT_EQ(cli.exit_code, 0) << cli.stderr_text;
    ASSERT_FALSE(metrics_text.empty());

    const auto diag = nlohmann::json::parse(cli.stdout_text);
    ASSERT_TRUE(diag.contains("result") && diag["result"].contains("analysis"));
    const auto &analysis = diag["result"]["analysis"];
    EXPECT_TRUE(analysis.contains("peak_clock_dim"));
    EXPECT_TRUE(analysis.contains("peak_memory_kb"));
    EXPECT_TRUE(analysis.contains("lowering_ms"));
    EXPECT_TRUE(analysis.contains("exploration_ms"));
    EXPECT_TRUE(analysis.contains("metrics_ms"));
    EXPECT_GT(analysis["peak_clock_dim"].get<std::size_t>(), 0u);
    EXPECT_GT(analysis["peak_memory_kb"].get<std::size_t>(), 0u);

    const auto metrics = nlohmann::json::parse(metrics_text);
    EXPECT_GT(metrics.at("peak_clock_dim").get<std::size_t>(), 0u);
    EXPECT_GT(metrics.at("peak_memory_kb").get<std::size_t>(), 0u);
    bool found_h = false;
    for (const auto &t : metrics.at("tasks"))
    {
        if (t.at("name") == "H")
        {
            found_h = true;
            EXPECT_EQ(t.at("worst_initial_wait").get<int>(), 3);
            ASSERT_TRUE(t.contains("worst_case_trace"));
            EXPECT_FALSE(t.at("worst_case_trace").empty());
        }
    }
    EXPECT_TRUE(found_h);
}

} // namespace
