#include <gtest/gtest.h>
#include <set>
#include <vector>

#include "engine/explorer.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "passes/cone_projection.h"
#include "passes/priority_projection.h"
#include "passes/probes.h"
#include "passes/symmetry.h"
#include "test_helpers.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

TEST(ReductionsCoreTest, ZoneMergingPreservesReachableMarkingsAndWcrtUpperBound)
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId pa = net.add_place("pa", 1);
    const PlaceId pb = net.add_place("pb", 1);
    const PlaceId p_obs = net.add_place("p_obs", 1);
    const PlaceId da = net.add_place("da", 1);
    const PlaceId db = net.add_place("db", 1);
    const PlaceId done = net.add_place("done", 1);
    net.set_initial_marking(pa, 1);
    net.set_initial_marking(pb, 1);
    net.set_initial_marking(p_obs, 1);

    const TransitionId a_exec = net.add_transition("a_exec", petri::TimeInterval(1, 5), 0, kControlCore);
    const TransitionId b_exec = net.add_transition("b_exec", petri::TimeInterval(4, 10), 0, kControlCore);
    const TransitionId c_exec = net.add_transition("c_exec", petri::TimeInterval(100, 100), 0, kControlCore);
    net.set_pre_arc(pa, a_exec, 1);
    net.set_post_arc(a_exec, da, 1);
    net.set_pre_arc(pb, b_exec, 1);
    net.set_post_arc(b_exec, db, 1);
    net.set_pre_arc(p_obs, c_exec, 1);
    net.set_post_arc(c_exec, done, 1);

    lower::TaskTrace task;
    task.name = "T";
    task.core = kControlCore;
    task.wcet = 100;
    task.bcet = 100;
    task.entry_place = p_obs;
    task.exit_place = done;
    task.all_places = {p_obs, done};
    task.in_flight_places = {p_obs};
    task.all_transitions = {c_exec};
    task.exec_transitions = {c_exec};
    task.completion_transitions = {c_exec};
    sys.trace.tasks.push_back(std::move(task));
    sys.trace.rebuild_index();

    engine::StateClassExplorer exact(sys.net);
    const std::size_t exact_states = exact.build(10000);
    ASSERT_FALSE(exact.statistics().truncated);

    engine::StateClassExplorer merged(sys.net);
    merged.set_reduction_mode(engine::ReductionMode::UpperBound);
    const std::size_t merged_states = merged.build(10000);
    ASSERT_FALSE(merged.statistics().truncated);

    EXPECT_LT(merged_states, exact_states);
    EXPECT_GT(merged.statistics().zone_merges, 0u);

    auto collect_markings = [](const engine::ZoneGraph &g) {
        std::set<std::vector<int>> ms;
        for (engine::SCVertex v = 0; v < g.num_vertices(); ++v)
        {
            ms.insert(g.discrete(v).marking);
        }
        return ms;
    };
    EXPECT_EQ(collect_markings(merged.graph()), collect_markings(exact.graph()));

    verify::MetricsAnalyzer exact_an(exact.graph(), sys.net, exact.initial_vertex(), &sys.trace, true, true);
    verify::MetricsAnalyzer merged_an(merged.graph(), sys.net, merged.initial_vertex(), &sys.trace, false, false);
    const auto er = exact_an.analyze();
    const auto mr = merged_an.analyze();
    EXPECT_FALSE(mr.exact);
    EXPECT_FALSE(mr.wcrt_lb_valid);
    EXPECT_LE(er.tasks[0].wcrt.value, mr.tasks[0].wcrt.value);
}

TEST(ReductionsCoreTest, ResponseDominanceReducesStatesAndPreservesExactWcrt)
{
    tdg::Graph g;
    g.platform.num_cpus = 3;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"H", 1}, {"B", 1}, {"C", 1}, {"D", 1}, {"A", 1}};
    g.add_task(ptpn_test::make_task("H", 2, 1, {ptpn_test::seg(1, 7)}));
    g.add_task(ptpn_test::make_task("B", 0, 3, {ptpn_test::seg(4, 9)}));
    g.add_task(ptpn_test::make_task("C", 0, 2, {ptpn_test::seg(1, 7)}));
    g.add_task(ptpn_test::make_task("D", 2, 1, {ptpn_test::seg(5, 10)}));
    g.add_task(ptpn_test::make_task("A", 1, 2, {ptpn_test::seg(2, 6)}, 20));

    const auto full = ptpn_test::run_workflow(g);
    verify::AnalysisOptions dom_opts;
    dom_opts.response_dominance_task = "A";
    const auto focused = ptpn_test::run_workflow(g, dom_opts);

    ASSERT_TRUE(full.report.has_value());
    ASSERT_TRUE(focused.report.has_value());
    ASSERT_EQ(focused.report->tasks.size(), 1u);
    EXPECT_EQ(focused.report->tasks[0].wcrt.value, ptpn_test::find_task(*full.report, "A")->wcrt.value);
    EXPECT_TRUE(focused.report->tasks[0].wcrt_exact);
    EXPECT_LT(focused.report->states, full.report->states);
}

TEST(ReductionsCoreTest, ExtrapolationMakesUnboundedNetFiniteAndHorizonPrunesSoundly)
{
    // Unbounded interval [1, inf) becomes finite under k-extrapolation — even when a
    // frozen preempted stopwatch clock coexists in the same zone.
    {
        petri::Net net;
        const PlaceId p_low = net.add_place("p_low", 1);
        const PlaceId p_low_done = net.add_place("p_low_done", 1);
        const PlaceId p_gate = net.add_place("p_gate", 1);
        const PlaceId p_high = net.add_place("p_high", 1);
        const PlaceId p_unb = net.add_place("p_unb", 1);
        net.set_initial_marking(p_low, 1);
        net.set_initial_marking(p_gate, 1);
        net.set_initial_marking(p_unb, 1);

        const TransitionId t_low = net.add_transition("t_low", petri::TimeInterval(4, 6), 1, 0, /*suspendable=*/true);
        const TransitionId t_arr = net.add_transition("t_arr", petri::TimeInterval(1, 1), 0, kControlCore);
        const TransitionId t_high = net.add_transition("t_high", petri::TimeInterval(1, 1), 10, 0, false);
        const TransitionId t_unb = net.add_transition("t_unb", petri::TimeInterval(2, kInfTime), 0, kControlCore);
        net.set_pre_arc(p_low, t_low, 1);
        net.set_post_arc(t_low, p_low_done, 1);
        net.set_pre_arc(p_gate, t_arr, 1);
        net.set_post_arc(t_arr, p_high, 1);
        net.set_pre_arc(p_high, t_high, 1);
        net.set_post_arc(t_high, p_high, 1);
        net.set_pre_arc(p_unb, t_unb, 1);

        engine::StateClassExplorer exp(net);
        exp.set_extrapolation(true);
        exp.build(256);
        EXPECT_FALSE(exp.statistics().truncated);
    }

    // Time-horizon pruning: small horizon truncates and marks exact=false; large horizon matches exhaustive WCRT.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"H", 1}, {"L", 1}};
        g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(3, 4)}, 10));
        g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(2, 3)}, 10));

        verify::AnalysisOptions small_h;
        small_h.time_horizon = 2;
        const auto r_small = ptpn_test::run_workflow(g, small_h);
        ASSERT_TRUE(r_small.report.has_value());
        EXPECT_TRUE(r_small.horizon_truncated);
        EXPECT_FALSE(r_small.report->exact);

        verify::AnalysisOptions large_h;
        large_h.time_horizon = 20;
        const auto r_large = ptpn_test::run_workflow(g, large_h);
        ASSERT_TRUE(r_large.report.has_value());
        EXPECT_FALSE(r_large.horizon_truncated);
        EXPECT_EQ(ptpn_test::find_task(*r_large.report, "L")->wcrt.value, 7);
    }
}

TEST(ReductionsCoreTest, ConePriorityAndSymmetryReductionsPreserveCoreMetrics)
{
    // Cone projection isolates independent cores and preserves recovery cost & lock deadlocks.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task("T0", 0, 5, {ptpn_test::seg(2, 4)}, 10));
        g.add_task(ptpn_test::make_task("T1", 1, 5, {ptpn_test::seg(3, 5)}, 10));

        const auto sys = lower::lower_tdg(g);
        const auto cone0 = passes::project_task_cone(sys, "T0");
        EXPECT_EQ(cone0.trace.tasks.size(), 1u);
        EXPECT_EQ(cone0.trace.tasks[0].name, "T0");

        verify::AnalysisOptions cone_opts;
        cone_opts.reduction = verify::WorkflowReduction::Cone;
        const auto wf = ptpn_test::run_workflow(g, cone_opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->wcrt.value, 4);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->wcrt.value, 5);
    }

    // Priority projection drops lower-priority tasks and honors per-segment priority overrides.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"Focus", 1}, {"Boosted", 1}, {"LowBg", 1}};
        g.add_task(ptpn_test::make_task("Focus", 0, 5, {ptpn_test::seg(3, 3)}, 6));
        g.add_task(ptpn_test::make_task("Boosted", 0, 1, {ptpn_test::seg(4, 4, true, /*seg_prio=*/10)}, 10));
        g.add_task(ptpn_test::make_task("LowBg", 0, 1, {ptpn_test::seg(2, 2)}, 10));

        const tdg::Graph proj = passes::project_priority_wcrt(g, "Focus");
        EXPECT_NE(proj.find_task("Focus"), nullptr);
        EXPECT_NE(proj.find_task("Boosted"), nullptr);
        EXPECT_EQ(proj.find_task("LowBg"), nullptr);

        verify::AnalysisOptions opts;
        opts.priority_wcrt_task = "Focus";
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_EQ(wf.report->tasks[0].wcrt.value, 7);
        EXPECT_EQ(wf.report->tasks[0].verdict, verify::DeadlineVerdict::Misses);
    }

    // Task symmetry quotient pools both BCRT and WCRT across symmetric lock-contending tasks.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.shared_locks = {"mutex0"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 1, {ptpn_test::seg(1, 1), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 20, {"mutex0"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 1, {ptpn_test::seg(1, 1), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 20, {"mutex0"}));

        verify::AnalysisOptions sym_opts;
        sym_opts.reduction = verify::WorkflowReduction::Symmetry;
        const auto wf = ptpn_test::run_workflow(g, sym_opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.symmetry_applied);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->bcrt.value, 5);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->wcrt.value, 8);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->bcrt.value, 5);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->wcrt.value, 8);
    }
}

} // namespace
