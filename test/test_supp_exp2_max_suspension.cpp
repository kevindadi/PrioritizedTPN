#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "io/tdg_json_reader.h"
#include "model/ptpn/net.h"
#include "verify/metrics.h"
#include "verify/path_witness_lp.h"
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
    const std::string path = ptpn_test::write_temp_file("supp_exp2_", ".json", json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_TRUE(graph_res.ok()) << graph_res.error();
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return std::move(res.value());
}

std::string make_case1_json()
{
    return R"({
  "graph": { "name": "Exp2_Case1_DeadlineMetThresholdExceeded" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H", "period": 20, "offset": 1 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "deadline": 7, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "deadline": 3, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";
}

TEST(SuppExp2MaxSuspension, Case1TotalDeadlineMetYetSingleSuspensionExceedsThreshold)
{
    verify::AnalysisOptions opts_viol;
    opts_viol.compute_metrics = true;
    opts_viol.check_max_suspension = true;
    opts_viol.max_suspension_threshold = 1.0;
    const auto r_viol = run_json_case(make_case1_json(), opts_viol);
    ASSERT_TRUE(r_viol.report.has_value());
    EXPECT_TRUE(r_viol.report->schedulable);

    const auto *l_viol = find_task(*r_viol.report, "L");
    const auto *h_viol = find_task(*r_viol.report, "H");
    ASSERT_NE(l_viol, nullptr);
    ASSERT_NE(h_viol, nullptr);
    EXPECT_EQ(l_viol->wcrt.value, 6);
    EXPECT_LE(l_viol->wcrt.value, 7);
    EXPECT_EQ(h_viol->wcrt.value, 2);
    EXPECT_LE(h_viol->wcrt.value, 3);

    ASSERT_TRUE(l_viol->suspension.evaluated);
    EXPECT_EQ(l_viol->suspension.verdict, verify::SuspensionVerdict::Violated);
    EXPECT_NEAR(l_viol->suspension.max_continuous_lb, 2.0, 1e-6);
    EXPECT_NEAR(l_viol->suspension.max_continuous_ub, 2.0, 1e-6);
    EXPECT_EQ(l_viol->suspension.attainment, "achievable_max");
    ASSERT_TRUE(l_viol->suspension.witness.has_value());
    EXPECT_NEAR(l_viol->suspension.witness->duration, 2.0, 1e-6);
    EXPECT_NEAR(l_viol->suspension.witness->prior_service, 1.0, 1e-6);

    verify::AnalysisOptions opts_safe = opts_viol;
    opts_safe.max_suspension_threshold = 2.0;
    const auto r_safe = run_json_case(make_case1_json(), opts_safe);
    ASSERT_TRUE(r_safe.report.has_value());
    const auto *l_safe = find_task(*r_safe.report, "L");
    ASSERT_NE(l_safe, nullptr);
    EXPECT_EQ(l_safe->suspension.verdict, verify::SuspensionVerdict::Safe);
}

TEST(SuppExp2MaxSuspension, Case2CumulativeVsMaxContinuousSuspension)
{
    const std::string json_text = R"({
  "graph": { "name": "Exp2_Case2_TwoPreemptions" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H1", "H2"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H1", "period": 20, "offset": 1 },
      { "task": "H2", "period": 20, "offset": 4 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "deadline": 10, "time": [[4, 4, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "deadline": 5, "time": [[1, 1, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 3, "core": 0, "deadline": 5, "time": [[1, 1, true]], "locks": [] }
  ],
  "edges": []
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    opts.check_max_suspension = true;
    opts.max_suspension_threshold = 1.0;
    const auto r_safe = run_json_case(json_text, opts);
    ASSERT_TRUE(r_safe.report.has_value());
    const auto *l = find_task(*r_safe.report, "L");
    ASSERT_NE(l, nullptr);

    EXPECT_EQ(l->wcrt.value, 6);
    EXPECT_EQ(l->worst_interference.value, 2);
    EXPECT_NEAR(l->suspension.max_continuous_ub, 1.0, 1e-6);
    EXPECT_NEAR(l->suspension.max_continuous_lb, 1.0, 1e-6);
    EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Safe);

    opts.max_suspension_threshold = 0.5;
    const auto r_viol = run_json_case(json_text, opts);
    ASSERT_TRUE(r_viol.report.has_value());
    const auto *l_viol = find_task(*r_viol.report, "L");
    ASSERT_NE(l_viol, nullptr);
    EXPECT_EQ(l_viol->suspension.verdict, verify::SuspensionVerdict::Violated);
}

TEST(SuppExp2MaxSuspension, Case3InitialWaitDoesNotCountAsSuspensionInBothEncodings)
{
    const std::string direct_json = R"({
  "graph": { "name": "Exp2_Case3_DirectCompetition" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["H", "L"],
    "end": ["H", "L"]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": []
})";

    const std::string explicit_req_json = R"({
  "graph": { "name": "Exp2_Case3_ExplicitRequest" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["Req"],
    "end": ["H", "L"]
  },
  "nodes": [
    { "id": "Req", "type": "task", "priority": 3, "core": 0, "time": [[0, 0, true]], "locks": [] },
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, true]], "locks": [] }
  ],
  "edges": [
    { "source": "Req", "target": "L", "label": "0" },
    { "source": "Req", "target": "H", "label": "0" }
  ]
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    opts.check_max_suspension = true;
    opts.max_suspension_threshold = 0.0;

    for (const std::string &model : {direct_json, explicit_req_json})
    {
        const auto res = run_json_case(model, opts);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->wcrt.value, 6);
        EXPECT_EQ(l->worst_initial_wait.value, 2);
        EXPECT_NEAR(l->suspension.max_continuous_ub, 0.0, 1e-6);
        EXPECT_NEAR(l->suspension.max_continuous_lb, 0.0, 1e-6);
        EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Safe);
    }
}

TEST(SuppExp2MaxSuspension, Case4ZeroDurationReschedulingMergesEpisodeAndFlagsClockDiscrepancy)
{
    const std::string json_text = R"({
  "graph": { "name": "Exp2_Case4_ZeroDurationMerge" },
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H2"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H1", "period": 20, "offset": 1 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] },
    { "id": "Z", "type": "task", "priority": 2, "core": 1, "time": [[0, 0, true]], "locks": [] },
    { "id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, true]], "locks": [] }
  ],
  "edges": [
    { "source": "H1", "target": "Z", "label": "0" },
    { "source": "Z", "target": "H2", "label": "0" }
  ]
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    opts.check_max_suspension = true;
    opts.project_suspension_clocks = false;
    opts.max_suspension_threshold = 1.5;

    const auto res = run_json_case(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto *l = find_task(*res.report, "L");
    ASSERT_NE(l, nullptr);

    // Physical suspension episode spans H1 [1,2] + Z [0] + H2 [2,3] = 2.0 > 1.5,
    // while raw suspension clock w_L resets at t=2 (when Z releases H2 on core 1) -> raw_clock_ub == 1.0.
    EXPECT_NEAR(l->suspension.max_continuous_lb, 2.0, 1e-6);
    EXPECT_NEAR(l->suspension.max_continuous_ub, 2.0, 1e-6);
    EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Violated);
    EXPECT_TRUE(l->suspension.has_raw_clock_ub);
    EXPECT_NEAR(l->suspension.raw_clock_ub, 1.0, 1e-6);
    EXPECT_TRUE(l->suspension.raw_vs_merged_discrepancy);
}

TEST(SuppExp2MaxSuspension, Case5StrictSupremumVsAchievableMaxDiscrimination)
{
    // Hand-constructed net + DBM path where d_0 (prior L service) + d_1 (H preemption) <= 2,
    // so max_{d_0 > 0} d_1 = 2.0 is a strict supremum (never attained at d_0 > 0), yet any
    // threshold < 2.0 admits a concrete witness with d_0 > 0 and d_1 > threshold.
    petri::Net net;
    const auto p_gate = net.add_place("p_gate");
    const auto p_l = net.add_place("p_l");
    const auto p_h = net.add_place("p_h");
    const auto p_timer = net.add_place("p_timer");
    const auto p_done = net.add_place("p_done");

    const auto t_gate = net.add_transition("Gate", petri::TimeInterval(0, 2), 1, /*core=*/1, false);
    const auto t_timer = net.add_transition("Timer", petri::TimeInterval(2, 2), 1, /*core=*/2, false);
    const auto t_h = net.add_transition("H", petri::TimeInterval(0, 2), 2, /*core=*/0, true);
    const auto t_l = net.add_transition("L", petri::TimeInterval(3, 3), 1, /*core=*/0, true);

    net.set_initial_marking(p_gate, 1);
    net.set_initial_marking(p_l, 1);
    net.set_initial_marking(p_timer, 1);
    net.set_pre_arc(p_gate, t_gate, 1);
    net.set_post_arc(t_gate, p_h, 1);
    net.set_pre_arc(p_h, t_h, 1);
    net.set_post_arc(t_h, p_done, 1);
    net.set_pre_arc(p_timer, t_timer, 1);
    net.set_pre_arc(p_l, t_l, 1);
    net.set_post_arc(t_l, p_done, 1);

    auto make_state = [&](std::size_t id, const petri::Marking &m, const engine::TransitionSet &active,
                          const engine::TransitionSet &susp) {
        engine::StateClass sc;
        sc.id = id;
        sc.marking = m;
        for (std::size_t tid = 0; tid < net.num_transitions(); ++tid)
        {
            if (net.is_enabled(m, TransitionId{tid}))
            {
                sc.struct_enabled.push_back(tid);
            }
        }
        sc.priority_enabled = active;
        sc.suspended = susp;
        engine::build_clock_layout(sc, net.num_transitions());
        sc.zone = engine::DBM(sc.clock_vars.size());
        return sc;
    };

    petri::Marking m0 = net.initial_marking();
    engine::StateClass s0 = make_state(0, m0, {t_gate.index(), t_timer.index(), t_l.index()}, {});
    for (std::size_t i = 1; i < s0.zone.size(); ++i)
    {
        s0.zone.set_constraint(0, i, 0);
        s0.zone.set_constraint(i, 0, 0);
    }
    s0.zone.minimize();

    petri::Marking m1 = net.fire(m0, t_gate);
    engine::StateClass s1 = make_state(1, m1, {t_timer.index(), t_h.index()}, {t_l.index()});
    petri::Marking m2 = net.fire(m1, t_timer);
    engine::StateClass s2 = make_state(2, m2, {t_h.index()}, {t_l.index()});
    petri::Marking m3 = net.fire(m2, t_h);
    engine::StateClass s3 = make_state(3, m3, {t_l.index()}, {});

    engine::ZoneGraph graph;
    const auto v0 = graph.add_vertex(s0);
    const auto v1 = graph.add_vertex(s1);
    const auto v2 = graph.add_vertex(s2);
    const auto v3 = graph.add_vertex(s3);
    graph.add_edge(v0, v1, engine::FiringEdge{static_cast<int>(t_gate.index()), 0, 2, 0, 2});
    graph.add_edge(v1, v2, engine::FiringEdge{static_cast<int>(t_timer.index()), 2, 2, 0, 2});
    graph.add_edge(v2, v3, engine::FiringEdge{static_cast<int>(t_h.index()), 0, 2, 0, 0});

    // Step 0: Gate fires at d_0 in [0, 2] (L active!). Step 1: Timer completes at d_0 + d_1 == 2.
    // Step 2: H completes immediately at d_2 == 0 (forced by zero_merge or H duration 0).
    const std::vector<verify::ScgPathStep> steps = {
        {0, 1, t_gate.index()},
        {1, 2, t_timer.index()},
        {2, 3, t_h.index()},
    };
    const auto lp_res = verify::solve_scg_suspension_episode_lp(
        net, graph, nullptr, 0, steps, /*prior_active=*/{0}, /*episode_offcore=*/{1}, /*zero_merge=*/{2}, 1.5);
    ASSERT_TRUE(lp_res.feasible);
    EXPECT_FALSE(lp_res.unbounded);
    EXPECT_EQ(lp_res.attainment, "supremum");
    EXPECT_NEAR(lp_res.max_duration, 2.0, 1e-6);
    EXPECT_GT(lp_res.prior_service, 1e-6);
    EXPECT_GT(lp_res.witness_duration, 1.5);
    EXPECT_LT(lp_res.witness_duration, 2.0);
}

TEST(SuppExp2MaxSuspension, Case6PermanentSuspensionVsTruncatedUndecided)
{
    const std::string starve_json = R"({
  "graph": { "name": "Exp2_Case6_PermanentSuspension" },
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "shared_locks": [],
    "policy": "fixed",
    "start": ["L"],
    "end": ["L", "H"],
    "periodic": [
      { "task": "L", "period": 20, "offset": 0 },
      { "task": "H", "period": 4, "offset": 1 }
    ]
  },
  "nodes": [
    { "id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, true]], "locks": [] },
    { "id": "H", "type": "task", "priority": 2, "core": 0, "time": [[4, 4, true]], "locks": [] }
  ],
  "edges": []
})";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    opts.check_max_suspension = true;
    opts.max_suspension_threshold = 10.0;
    const auto res_full = run_json_case(starve_json, opts);
    ASSERT_TRUE(res_full.report.has_value());
    const auto *l_full = find_task(*res_full.report, "L");
    ASSERT_NE(l_full, nullptr);
    EXPECT_TRUE(l_full->suspension.permanent_suspension_certified);
    EXPECT_TRUE(l_full->suspension.max_continuous_ub_infinite);
    EXPECT_EQ(l_full->suspension.verdict, verify::SuspensionVerdict::Violated);

    verify::AnalysisOptions opts_trunc = opts;
    opts_trunc.max_states = 2;
    const auto res_trunc = run_json_case(starve_json, opts_trunc);
    ASSERT_TRUE(res_trunc.report.has_value());
    EXPECT_TRUE(res_trunc.report->truncated);
    const auto *l_trunc = find_task(*res_trunc.report, "L");
    ASSERT_NE(l_trunc, nullptr);
    EXPECT_EQ(l_trunc->suspension.verdict, verify::SuspensionVerdict::Undecided);
    EXPECT_EQ(l_trunc->suspension.verdict_reason, "graph_truncated");
}

TEST(SuppExp2MaxSuspension, Case7ThreeModeEquivalenceAndCliSchema)
{
    // Verify default projected + LP, --keep-suspension-clocks, and --suspension-observer
    // agree on Case 1 and hw.json, while exporting projection dimension accounting.
    const std::string hw_path = "benchmarks/fixtures/motivating-examples/hw.json";
    ASSERT_TRUE(std::filesystem::exists(hw_path));

    auto run_hw_mode = [&](bool keep_susp, const std::string &observer) {
        auto gres = io::read_tdg_json_file(hw_path);
        EXPECT_TRUE(gres.ok()) << gres.error();
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        opts.check_max_suspension = true;
        opts.max_suspension_threshold = 2.0;
        opts.project_suspension_clocks = !keep_susp;
        opts.suspension_observer_task = observer;
        auto wf = verify::run_analysis_workflow(gres.value(), opts);
        EXPECT_TRUE(wf.ok()) << wf.error();
        return std::move(wf.value());
    };

    const auto r_proj = run_hw_mode(false, "");
    const auto r_keep = run_hw_mode(true, "");
    const auto r_obs = run_hw_mode(false, "F");
    ASSERT_TRUE(r_proj.report.has_value() && r_keep.report.has_value() && r_obs.report.has_value());

    EXPECT_TRUE(r_proj.report->suspension_clocks_projected);
    EXPECT_GT(r_proj.report->peak_projected_suspension_dims, 0u);
    EXPECT_EQ(r_proj.report->peak_kept_suspension_dims, 0u);

    EXPECT_FALSE(r_keep.report->suspension_clocks_projected);
    EXPECT_EQ(r_keep.report->peak_projected_suspension_dims, 0u);
    EXPECT_GT(r_keep.report->peak_kept_suspension_dims, 0u);

    EXPECT_GT(r_obs.report->peak_kept_suspension_dims, 0u);

    const auto *f_proj = find_task(*r_proj.report, "F");
    const auto *f_keep = find_task(*r_keep.report, "F");
    const auto *f_obs = find_task(*r_obs.report, "F");
    ASSERT_NE(f_proj, nullptr);
    ASSERT_NE(f_keep, nullptr);
    ASSERT_NE(f_obs, nullptr);

    EXPECT_EQ(f_proj->suspension.verdict, f_keep->suspension.verdict);
    EXPECT_EQ(f_proj->suspension.verdict, f_obs->suspension.verdict);
    EXPECT_NEAR(f_proj->suspension.max_continuous_lb, f_keep->suspension.max_continuous_lb, 1e-6);
    EXPECT_NEAR(f_proj->suspension.max_continuous_lb, f_obs->suspension.max_continuous_lb, 1e-6);
    EXPECT_TRUE(f_keep->suspension.has_raw_clock_ub);
    EXPECT_TRUE(f_obs->suspension.has_raw_clock_ub);

    // Check CLI flags + JSON serialization on Case 1.
    const std::string c1_path = ptpn_test::write_temp_file("supp_exp2_cli_", ".json", make_case1_json());
    const std::string metrics_path = ptpn_test::test_artifact_name("supp_exp2_metrics_", ".json");
    const auto cli = ptpn_test::run_cli({"analyze", "-f", c1_path, "--check-max-suspension",
                                         "--max-suspension-threshold", "1", "--suspension-observer", "L",
                                         "--diagnostics", "json", "--export-metrics", metrics_path});
    std::string metrics_text;
    if (std::filesystem::exists(metrics_path))
    {
        metrics_text = ptpn_test::read_file(metrics_path);
        std::filesystem::remove(metrics_path);
    }
    std::filesystem::remove(c1_path);

    ASSERT_EQ(cli.exit_code, 0) << cli.stderr_text;
    ASSERT_FALSE(metrics_text.empty());
    const auto mjson = nlohmann::json::parse(metrics_text);
    EXPECT_TRUE(mjson.contains("peak_projected_suspension_dims"));
    EXPECT_TRUE(mjson.contains("peak_kept_suspension_dims"));
    bool checked_l = false;
    for (const auto &t : mjson.at("tasks"))
    {
        if (t.at("name") == "L")
        {
            checked_l = true;
            ASSERT_TRUE(t.contains("suspension"));
            EXPECT_EQ(t["suspension"].at("verdict").get<std::string>(), "violated");
            EXPECT_NEAR(t["suspension"].at("max_continuous_lb").get<double>(), 2.0, 1e-6);
        }
    }
    EXPECT_TRUE(checked_l);
}

} // namespace
