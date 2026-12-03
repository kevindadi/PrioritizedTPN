#include <algorithm>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "cli_test_helpers.h"
#include "engine/explorer.h"
#include "io/tdg_json_reader.h"
#include "lower/lower.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;
using ptpn_test::CliResult;
using ptpn_test::run_cli;

std::string write_temp_json(const std::string &contents)
{
    return ptpn_test::write_temp_file("minimal_ptpn_", ".json", contents);
}

lower::LoweredSystem lower_json_string(const std::string &json_text)
{
    const std::string path = write_temp_json(json_text);
    auto sys = ptpn_test::lower_tdg_file(path);
    std::filesystem::remove(path);
    return sys;
}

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

verify::AnalysisWorkflowResult run_json(const std::string &json_text, const verify::AnalysisOptions &opts = {})
{
    const std::string path = write_temp_json(json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_TRUE(graph_res.ok()) << graph_res.error();
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return std::move(res.value());
}

TEST(MinimalPtpnAndScgLp, MinimalLoweringIsomorphismAndNoSyntheticNodes)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed_prior_with_restart", "start": ["A"]},
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 10, "time": [[2, 5]]}
    ],
    "edges": []
  })";
    const auto sys = lower_json_string(json);
    EXPECT_EQ(sys.net.num_places(), 1u);
    EXPECT_EQ(sys.net.num_transitions(), 1u);
    EXPECT_TRUE(sys.trace.cpu_places.empty());
    EXPECT_EQ(sys.net.place(PlaceId{0}).name, "A_ready");
    EXPECT_EQ(sys.net.transition(TransitionId{0}).name, "A_exec");
    EXPECT_TRUE(sys.net.post_arcs(TransitionId{0}).empty());
    for (const auto &tr : sys.net.transitions())
    {
        EXPECT_EQ(tr.name.find("_restart_preempt_"), std::string::npos);
    }
    EXPECT_EQ(sys.net.initial_marking()[0], 1);
}

TEST(MinimalPtpnAndScgLp, OffsetJitterAndSporadicReleases)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["S"],
      "periodic": [
        {"task": "L", "period": 100, "offset": 3, "jitter": 2},
        {"task": "H", "period": 100, "offset": 3, "jitter": 2}
      ]
    },
    "nodes": [
      {"id": "L", "type": "task", "core": 0, "priority": 5, "deadline": 20, "time": [[4, 5]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 20, "time": [[2, 2]]},
      {"id": "S", "type": "task", "core": 0, "priority": 1, "sporadic": 100, "deadline": 20, "time": [[3, 4]]}
    ],
    "edges": []
  })";
    const auto wf = run_json(json);
    ASSERT_TRUE(wf.report.has_value());
    const verify::TaskMetrics *h = find_task(*wf.report, "H");
    const verify::TaskMetrics *l = find_task(*wf.report, "L");
    const verify::TaskMetrics *s = find_task(*wf.report, "S");
    ASSERT_NE(h, nullptr);
    ASSERT_NE(l, nullptr);
    ASSERT_NE(s, nullptr);

    EXPECT_EQ(h->wcrt.value, 2);
    EXPECT_EQ(h->bcrt.value, 2);
    EXPECT_EQ(l->wcrt.value, 7);
    EXPECT_EQ(l->bcrt.value, 4);
    EXPECT_EQ(l->worst_interference.value, 2);
    EXPECT_FALSE(s->wcrt.infinite);
    EXPECT_EQ(s->bcrt.value, 3);
    EXPECT_EQ(s->wcrt.value, s->wcrt_lb.value);
}

TEST(MinimalPtpnAndScgLp, AndBroadcastVsXorBranchAndJoinPolicies)
{
    const std::string and_join_json = R"({
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed", "start": ["A"]},
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "B", "type": "task", "core": 0, "priority": 5, "time": [[2, 2]]},
      {"id": "C", "type": "task", "core": 1, "priority": 5, "time": [[5, 6]]},
      {"id": "D", "type": "task", "core": 0, "priority": 8, "join_policy": "and", "time": [[1, 1]]}
    ],
    "edges": [
      {"source": "A", "target": "B"},
      {"source": "A", "target": "C"},
      {"source": "B", "target": "D"},
      {"source": "C", "target": "D"}
    ]
  })";
    const auto and_wf = run_json(and_join_json);
    ASSERT_TRUE(and_wf.report.has_value());
    const verify::TaskMetrics *d = find_task(*and_wf.report, "D");
    ASSERT_NE(d, nullptr);
    EXPECT_TRUE(d->observed);
    EXPECT_EQ(d->activations, 1);
    EXPECT_EQ(d->bcrt.value, 1);
    EXPECT_EQ(d->wcrt.value, 1);

    const std::string xor_branch_json = R"({
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed", "start": ["A"]},
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "B", "type": "task", "core": 0, "priority": 5, "time": [[2, 2]]},
      {"id": "C", "type": "task", "core": 1, "priority": 5, "time": [[4, 4]]}
    ],
    "edges": [
      {"source": "A", "target": "B", "kind": "branch"},
      {"source": "A", "target": "C", "kind": "branch"}
    ]
  })";
    verify::AnalysisOptions xor_opts;
    xor_opts.build_scg_graph = true;
    const auto xor_wf = run_json(xor_branch_json, xor_opts);
    ASSERT_TRUE(xor_wf.report.has_value());
    EXPECT_EQ(find_task(*xor_wf.report, "B")->activations, 1);
    EXPECT_EQ(find_task(*xor_wf.report, "C")->activations, 1);
    // Both branch targets can trigger independently via XOR choice, never simultaneously.
    const auto &trace = xor_wf.system.trace;
    const PlaceId b_ready = trace.find_task("B")->entry_place;
    const PlaceId c_ready = trace.find_task("C")->entry_place;
    ASSERT_TRUE(xor_wf.graph.has_value());
    for (std::size_t v = 0; v < xor_wf.graph->num_vertices(); ++v)
    {
        const auto &m = xor_wf.graph->discrete(v).marking;
        EXPECT_FALSE(m[b_ready.index()] > 0 && m[c_ready.index()] > 0);
    }
}

TEST(MinimalPtpnAndScgLp, BipolarNonSuspendableCoreLockLaw)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["L"],
      "periodic": [{"task": "H", "period": 100, "offset": 2, "jitter": 0}]
    },
    "nodes": [
      {"id": "L", "type": "task", "core": 0, "priority": 1, "preemptible": false, "deadline": 10, "time": [[5, 5]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 10, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto wf = run_json(json);
    ASSERT_TRUE(wf.report.has_value());
    const verify::TaskMetrics *l = find_task(*wf.report, "L");
    const verify::TaskMetrics *h = find_task(*wf.report, "H");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(l->wcrt.value, 5);
    EXPECT_EQ(l->bcrt.value, 5);
    EXPECT_EQ(l->worst_interference.value, 0);
    EXPECT_EQ(l->max_preemptions, 0);
    EXPECT_EQ(h->wcrt.value, 5);
    EXPECT_EQ(h->bcrt.value, 2);
    EXPECT_EQ(h->worst_blocking.value, 3);
}

TEST(MinimalPtpnAndScgLp, NativeRestartPreemptionWithoutPreemptTransitions)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed_prior_with_restart",
      "start": ["L"],
      "periodic": [{"task": "H", "period": 100, "offset": 2, "jitter": 0}]
    },
    "nodes": [
      {"id": "L", "type": "task", "core": 0, "priority": 1, "preemptible": true, "deadline": 15, "time": [[4, 4]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 10, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto wf = run_json(json);
    ASSERT_TRUE(wf.report.has_value());
    for (const auto &tr : wf.system.net.transitions())
    {
        EXPECT_EQ(tr.name.find("_restart_preempt_"), std::string::npos);
    }
    const verify::TaskMetrics *l = find_task(*wf.report, "L");
    ASSERT_NE(l, nullptr);
    // L executes 2 units [0,2], gets restarted by H [2,4], then runs full 4 units [4,8].
    EXPECT_EQ(l->wcrt.value, 8);
    EXPECT_EQ(l->wcrt_lb.value, 8);
    EXPECT_TRUE(l->wcrt_exact);
    EXPECT_EQ(l->worst_interference.value, 2);
}

TEST(MinimalPtpnAndScgLp, MulticoreRtosSpinLockBusyOccupancyBlocksLocalLowPriority)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "resources": [{"id": "s1", "kind": "spin"}],
      "start": ["SpinH", "LocalL", "OtherH"]
    },
    "nodes": [
      {"id": "SpinH", "type": "task", "core": 0, "priority": 10, "locks": ["s1"], "time": [[1, 1], [3, 3], [1, 1]]},
      {"id": "LocalL", "type": "task", "core": 0, "priority": 1, "time": [[2, 2]]},
      {"id": "OtherH", "type": "task", "core": 1, "priority": 10, "locks": ["s1"], "time": [[0, 0], [5, 5], [1, 1]]}
    ],
    "edges": []
  })";
    const auto wf = run_json(json);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->deadlock_states.empty());
    const verify::TaskMetrics *local_l = find_task(*wf.report, "LocalL");
    ASSERT_NE(local_l, nullptr);
    // At t=0 OtherH grabs s1 for [0,5]; SpinH runs pre-CS [0,1] then busy-spins on Core 0 during [1,5],
    // holding the Core 0 slot against LocalL until SpinH finishes at t=9 -> LocalL finishes at t=11.
    EXPECT_EQ(local_l->wcrt.value, 11);
    EXPECT_EQ(local_l->wcrt_lb.value, 11);
    EXPECT_TRUE(local_l->wcrt_exact);
    EXPECT_EQ(local_l->worst_interference.value, 9);
}

TEST(MinimalPtpnAndScgLp, ObservationFreeDefaultScgAndStopOnMissCli)
{
    const std::string miss_json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["H", "L"]
    },
    "nodes": [
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 10, "time": [[5, 6]]},
      {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 8, "time": [[4, 4]]}
    ],
    "edges": []
  })";
    const auto sys = lower_json_string(miss_json);
    engine::ExplorationConfig cfg;
    EXPECT_FALSE(cfg.completion_observation);
    engine::StateClassExplorer explorer(sys.net, cfg,
                                        passes::ext::make_scheduler_rule(sys.trace.policy, sys.net, &sys.trace),
                                        passes::build_job_probes(sys.net, sys.trace));
    explorer.build(500);
    EXPECT_FALSE(explorer.observation_active());
    for (std::size_t v = 0; v < explorer.graph().num_vertices(); ++v)
    {
        const auto st = explorer.graph().vertex(v);
        for (const auto &cv : st.clock_vars)
        {
            EXPECT_NE(cv.kind, engine::ClockKind::Release);
        }
    }
    verify::MetricsAnalyzer analyzer(explorer.graph(), sys.net, explorer.initial_vertices(), &sys.trace, true, true);
    const auto report = analyzer.analyze();
    const verify::TaskMetrics *l = find_task(report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->wcrt_exact);
    EXPECT_EQ(l->wcrt.value, 10);
    EXPECT_EQ(l->wcrt_lb.value, 10);
    EXPECT_EQ(l->bcrt.value, 9);
    EXPECT_EQ(l->worst_interference.value, 6);
    EXPECT_FALSE(l->worst_case_path.empty());

    const std::string path = write_temp_json(miss_json);
    const CliResult cli = run_cli({"tdg", "-f", path, "--stop-on-miss", "--diagnostics", "json"});
    std::filesystem::remove(path);
    EXPECT_EQ(cli.exit_code, 6);
    const nlohmann::json env = nlohmann::json::parse(cli.stdout_text);
    EXPECT_EQ(env.at("result").at("analysis").value("counterexample", ""), "deadline");
}

TEST(MinimalPtpnAndScgLp, EndToEndChainExactLatencyAndDiagnostics)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["A"],
      "periodic": [{"task": "H", "period": 100, "offset": 1, "jitter": 4}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 5, "time": [[3, 4]]},
      {"id": "B", "type": "task", "core": 1, "priority": 5, "time": [[2, 3]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]]}
    ],
    "edges": [{"source": "A", "target": "B"}],
    "chains": [{"id": "e2e", "tasks": ["A", "B"], "deadline": 7}]
  })";
    const auto wf = run_json(json);
    ASSERT_TRUE(wf.report.has_value());
    const verify::ChainMetrics *chain = find_chain(*wf.report, "e2e");
    ASSERT_NE(chain, nullptr);
    EXPECT_TRUE(chain->observed);
    EXPECT_TRUE(chain->wcrt_exact);
    EXPECT_EQ(chain->wcrt.value, 9);
    EXPECT_EQ(chain->wcrt_lb.value, 9);
    EXPECT_EQ(chain->bcrt.value, 5);
    EXPECT_EQ(chain->jitter.value, 4);
    EXPECT_EQ(chain->slack.value, -2);
    EXPECT_TRUE(chain->deadline_missed);
    EXPECT_EQ(chain->verdict, verify::DeadlineVerdict::Misses);

    const std::string path = write_temp_json(json);
    const CliResult cli = run_cli({"tdg", "-f", path, "--diagnostics", "json"});
    std::filesystem::remove(path);
    EXPECT_EQ(cli.exit_code, 6);
    const nlohmann::json env = nlohmann::json::parse(cli.stdout_text);
    ASSERT_TRUE(env.at("result").at("analysis").contains("chains"));
    EXPECT_EQ(env.at("result").at("analysis").at("chains").at(0).at("wcrt").get<int>(), 9);
    bool found_r_ana_002 = false;
    for (const auto &d : env.at("diagnostics"))
    {
        if (d.value("code", "") == "R-ANA-002" && d.value("subject", "") == "chain:e2e")
        {
            found_r_ana_002 = true;
        }
    }
    EXPECT_TRUE(found_r_ana_002);
}

TEST(MinimalPtpnAndScgLp, HeterogeneousCorePoliciesAndDynamicSchedulerSmoke)
{
    // Core 0 runs EDF (earlier deadline T1 runs first -> T2 wcrt=6), Core 1 runs Fixed.
    const std::string hetero_json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "core_policies": {"0": "edf", "1": "fixed"},
      "start": ["T1", "T2", "F1"]
    },
    "nodes": [
      {"id": "T1", "type": "task", "core": 0, "deadline": 5, "time": [[2, 2]]},
      {"id": "T2", "type": "task", "core": 0, "deadline": 12, "time": [[3, 4]]},
      {"id": "F1", "type": "task", "core": 1, "priority": 10, "deadline": 10, "time": [[2, 3]]}
    ],
    "edges": []
  })";
    const auto hetero = run_json(hetero_json);
    ASSERT_TRUE(hetero.report.has_value());
    EXPECT_EQ(find_task(*hetero.report, "T1")->wcrt.value, 2);
    EXPECT_EQ(find_task(*hetero.report, "T2")->wcrt.value, 6);
    EXPECT_EQ(find_task(*hetero.report, "F1")->wcrt.value, 3);

    // Smoke check FIFO and LLF under minimal lowering.
    for (const char *pol : {"fifo", "llf"})
    {
        const std::string dyn_json = std::string(R"({
      "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": ")") +
                                     pol + R"(", "start": ["A", "B"]},
      "nodes": [
        {"id": "A", "type": "task", "core": 0, "deadline": 6, "time": [[2, 2]]},
        {"id": "B", "type": "task", "core": 0, "deadline": 10, "time": [[3, 3]]}
      ],
      "edges": []
    })";
        const auto dyn = run_json(dyn_json);
        ASSERT_TRUE(dyn.report.has_value());
        EXPECT_TRUE(dyn.report->schedulable);
    }

    // Incompatible release-clock (EDF) + laxity-clock (LLF) cores must be rejected cleanly.
    const std::string bad_hetero = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "core_policies": {"0": "edf", "1": "llf"},
      "start": ["A", "B"]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 6, "time": [[2, 2]]},
      {"id": "B", "type": "task", "core": 1, "deadline": 6, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const std::string path = write_temp_json(bad_hetero);
    const CliResult bad_cli = run_cli({"tdg", "-f", path, "--diagnostics", "json"});
    std::filesystem::remove(path);
    EXPECT_EQ(bad_cli.exit_code, 4);
}

} // namespace
