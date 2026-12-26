// ============================================================================
// File: test/test_reductions_core.cpp
// Role: Formal unit & regression tests for zone merging, response dominance,
//       k-extrapolation, horizon pruning, symmetry reduction soundness (#74),
//       cone projection kControlCore competition, screen-mode Stage-2 cleanup,
//       and priority-projection preconditions (#75).
// ============================================================================

#include <gtest/gtest.h>
#include <set>
#include <vector>

#include "common/result.h"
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

TEST(ReductionsCoreTest, SymmetryNeverFalselyReportsDeadlineMissOnSymmetricTasks)
{
    // Issue #74:
    // 1a) Symmetric 0-lock tasks [2, 4] with tight deadline 5:
    //     In the unlabeled symmetry quotient, raw DBM dwell DP sums max dwells (4 + 2 = 6 > 5)
    //     while `wcrt_lb_valid == false`. Symmetry MUST honestly report `Unknown` (NEVER false `Misses`!).
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task("T0", 0, 5, {ptpn_test::seg(2, 4)}, 5));
        g.add_task(ptpn_test::make_task("T1", 1, 5, {ptpn_test::seg(2, 4)}, 5));

        verify::AnalysisOptions opts;
        opts.reduction = verify::WorkflowReduction::Symmetry;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.symmetry_applied);
        EXPECT_EQ(wf.symmetry_group_order, 2u);
        EXPECT_FALSE(wf.report->wcrt_lb_valid);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->verdict, verify::DeadlineVerdict::Unknown);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->verdict, verify::DeadlineVerdict::Unknown);
        EXPECT_NE(wf.report->schedulability, verify::Schedulability::Unschedulable);
    }

    // 1b) Symmetric 0-lock fixed-duration tasks [3, 3] with deadline 5: raw DBM dwell sum == 3 <= 5 -> Meets!
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task("T0", 0, 5, {ptpn_test::seg(3, 3)}, 5));
        g.add_task(ptpn_test::make_task("T1", 1, 5, {ptpn_test::seg(3, 3)}, 5));

        verify::AnalysisOptions opts;
        opts.reduction = verify::WorkflowReduction::Symmetry;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.symmetry_applied);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->verdict, verify::DeadlineVerdict::Meets);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->verdict, verify::DeadlineVerdict::Meets);
    }

    // 2) Symmetric shared-lock pair (`mutex0` across Core 0 & Core 1):
    //    - Fixed intervals [1,1], [3,3], [1,1], deadline=8 -> raw DBM WCRT == 8 <= 8 -> Meets!
    //    - Range intervals [1,2], [3,3], [1,1], deadline=9 -> exact WCRT == 9 (Meets), while
    //      unlabeled symmetry quotient raw DBM dwell DP over-approximates > 9 with wcrt_lb_valid == false:
    //      Symmetry MUST honestly report Unknown — NEVER a false Misses!
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.shared_locks = {"mutex0"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 1, {ptpn_test::seg(1, 1), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 8, {"mutex0"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 1, {ptpn_test::seg(1, 1), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 8, {"mutex0"}));

        verify::AnalysisOptions opts;
        opts.reduction = verify::WorkflowReduction::Symmetry;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.symmetry_applied);
        EXPECT_EQ(wf.symmetry_group_order, 2u);
        EXPECT_FALSE(wf.report->wcrt_lb_valid);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->verdict, verify::DeadlineVerdict::Meets);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->verdict, verify::DeadlineVerdict::Meets);
    }
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.shared_locks = {"mutex0"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 1, {ptpn_test::seg(1, 2), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 9, {"mutex0"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 1, {ptpn_test::seg(1, 2), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 9, {"mutex0"}));

        const auto exact_wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(exact_wf.report.has_value());
        EXPECT_EQ(ptpn_test::find_task(*exact_wf.report, "T0")->verdict, verify::DeadlineVerdict::Meets);

        verify::AnalysisOptions opts;
        opts.reduction = verify::WorkflowReduction::Symmetry;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.symmetry_applied);
        EXPECT_EQ(wf.symmetry_group_order, 2u);
        EXPECT_FALSE(wf.report->wcrt_lb_valid);
        for (const char *name : {"T0", "T1"})
        {
            const auto *t = ptpn_test::find_task(*wf.report, name);
            ASSERT_NE(t, nullptr);
            EXPECT_NE(t->verdict, verify::DeadlineVerdict::Misses);
            EXPECT_FALSE(t->deadline_missed);
        }
        EXPECT_NE(wf.report->schedulability, verify::Schedulability::Unschedulable);
    }
}

TEST(ReductionsCoreTest, SymmetryDoesNotHideTwoHopAsymmetricDeadline)
{
    // Issue #74: A0 -> B0 (deadline 10) vs A1 -> B1 (deadline 4, misses since B1 runs 5).
    // Even though A0 and A1 have identical local attributes, the 2-hop downstream deadline
    // asymmetry MUST prevent swapping A0<->A1 (or B0<->B1) and faithfully detect B1's miss!
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A0", 1}, {"A1", 1}};
    g.add_task(ptpn_test::make_task("A0", 0, 10, {ptpn_test::seg(1, 1)}, 10));
    g.add_task(ptpn_test::make_task("B0", 0, 5, {ptpn_test::seg(5, 5)}, 10));
    g.add_task(ptpn_test::make_task("A1", 1, 10, {ptpn_test::seg(1, 1)}, 10));
    g.add_task(ptpn_test::make_task("B1", 1, 5, {ptpn_test::seg(5, 5)}, 4));
    g.edges.push_back(ptpn_test::make_edge("A0", "B0"));
    g.edges.push_back(ptpn_test::make_edge("A1", "B1"));

    const auto sys = lower::lower_tdg(g);
    const passes::TaskSymmetry sym(sys.net, sys.trace);
    EXPECT_FALSE(sym.has_nontrivial_group());
    EXPECT_EQ(sym.group_order(), 1u);

    verify::AnalysisOptions opts;
    opts.reduction = verify::WorkflowReduction::Symmetry;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_FALSE(wf.symmetry_applied);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "B0")->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "B1")->verdict, verify::DeadlineVerdict::Misses);
    EXPECT_EQ(wf.report->schedulability, verify::Schedulability::Unschedulable);
}

TEST(ReductionsCoreTest, SymmetryDoesNotSwapSpinlockWithMutex)
{
    // Issue #74: Mutex and Spinlock have distinct busy-occupancy semantics even when
    // place capacities and segment intervals match -> TaskSymmetry MUST NOT swap T0 and T1!
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.resources.push_back(ptpn_test::make_resource("mutex_0", tdg::LockKind::Mutex));
    g.resources.push_back(ptpn_test::make_resource("spin_1", tdg::LockKind::Spin));
    g.start_bindings = {{"T0", 1}, {"T1", 1}};
    g.add_task(ptpn_test::make_task(
        "T0", 0, 5, {ptpn_test::seg(1, 1), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1)}, 20, {"mutex_0"}, false));
    g.add_task(ptpn_test::make_task(
        "T1", 1, 5, {ptpn_test::seg(1, 1), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1)}, 20, {"spin_1"}, false));

    const auto sys = lower::lower_tdg(g);
    const passes::TaskSymmetry sym(sys.net, sys.trace);
    EXPECT_FALSE(sym.has_nontrivial_group());
    EXPECT_EQ(sym.group_order(), 1u);
}

TEST(ReductionsCoreTest, SymmetryExcludesSuspensionObserverTask)
{
    // Issue #74: `--suspension-observer` (and `excluded_tasks`) MUST pin the observed task
    // out of all symmetry orbits.
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"T0", 1}, {"T1", 1}};
    g.add_task(ptpn_test::make_task("T0", 0, 5, {ptpn_test::seg(2, 4)}, 10, {}, true));
    g.add_task(ptpn_test::make_task("T1", 1, 5, {ptpn_test::seg(2, 4)}, 10, {}, true));

    const auto sys = lower::lower_tdg(g);
    const passes::TaskSymmetry unrestricted(sys.net, sys.trace);
    EXPECT_TRUE(unrestricted.has_nontrivial_group());
    EXPECT_EQ(unrestricted.group_order(), 2u);

    const passes::TaskSymmetry excluded(sys.net, sys.trace, {"T0"});
    EXPECT_FALSE(excluded.has_nontrivial_group());
    EXPECT_EQ(excluded.group_order(), 1u);

    verify::AnalysisOptions opts;
    opts.reduction = verify::WorkflowReduction::Symmetry;
    opts.suspension_observer_task = "T0";
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_FALSE(wf.symmetry_applied);
    EXPECT_EQ(wf.symmetry_group_order, 1u);
}

TEST(ReductionsCoreTest, ConeProjectionPreservesControlCorePriorityCompetition)
{
    // Issue #75: When `kControlCore (-1)` transitions carry differing priorities, they compete
    // globally in `priority_branches`, so projecting `T0`'s cone MUST retain the competing
    // `kControlCore` transition (and its upstream dependency). When uniform, `T1` IS pruned.
    auto build_control_system = [](int ctl1_priority) {
        lower::LoweredSystem sys;
        petri::Net &net = sys.net;
        const PlaceId p0_pre = net.add_place("p0_pre", 1);
        const PlaceId p0_ready = net.add_place("p0_ready", 1);
        const PlaceId p1_pre = net.add_place("p1_pre", 1);
        const PlaceId p1_ready = net.add_place("p1_ready", 1);
        net.set_initial_marking(p0_pre, 1);
        net.set_initial_marking(p1_pre, 1);

        const TransitionId t0_ctl = net.add_transition("t0_ctl", petri::TimeInterval(0, 0), 1, kControlCore, false);
        const TransitionId t0_exec = net.add_transition("t0_exec", petri::TimeInterval(2, 2), 5, 0, true);
        const TransitionId t1_ctl =
            net.add_transition("t1_ctl", petri::TimeInterval(0, 0), ctl1_priority, kControlCore, false);
        const TransitionId t1_exec = net.add_transition("t1_exec", petri::TimeInterval(2, 2), 5, 1, true);

        net.set_pre_arc(p0_pre, t0_ctl, 1);
        net.set_post_arc(t0_ctl, p0_ready, 1);
        net.set_pre_arc(p0_ready, t0_exec, 1);
        net.set_pre_arc(p1_pre, t1_ctl, 1);
        net.set_post_arc(t1_ctl, p1_ready, 1);
        net.set_pre_arc(p1_ready, t1_exec, 1);
        net.set_core_parallelism(0, 1);
        net.set_core_parallelism(1, 1);

        auto add_trace = [&](std::string name, int core, PlaceId ready, TransitionId exec) {
            lower::TaskTrace tr;
            tr.name = std::move(name);
            tr.core = core;
            tr.priority = 5;
            tr.wcet = 2;
            tr.bcet = 2;
            tr.entry_place = ready;
            tr.entry_places = {ready};
            tr.all_places = {ready};
            tr.in_flight_places = {ready};
            tr.all_transitions = {exec};
            tr.exec_transitions = {exec};
            tr.completion_transitions = {exec};
            sys.trace.tasks.push_back(std::move(tr));
        };
        add_trace("T0", 0, p0_ready, t0_exec);
        add_trace("T1", 1, p1_ready, t1_exec);
        sys.trace.rebuild_index();
        return sys;
    };

    // Uniform kControlCore priorities (1 vs 1): T1's control transition is cleanly pruned.
    {
        const auto sys = build_control_system(/*ctl1_priority=*/1);
        const auto cone = passes::project_task_cone(sys, "T0");
        bool has_t1_ctl = false;
        for (const auto &tr : cone.net.transitions())
        {
            if (tr.name == "t1_ctl")
            {
                has_t1_ctl = true;
            }
        }
        EXPECT_FALSE(has_t1_ctl);
        EXPECT_EQ(cone.trace.tasks.size(), 1u);
    }

    // Mixed kControlCore priorities (1 vs 10): t1_ctl can mask t0_ctl -> MUST be retained!
    {
        const auto sys = build_control_system(/*ctl1_priority=*/10);
        const auto cone = passes::project_task_cone(sys, "T0");
        bool has_t1_ctl = false;
        for (const auto &tr : cone.net.transitions())
        {
            if (tr.name == "t1_ctl")
            {
                has_t1_ctl = true;
            }
        }
        EXPECT_TRUE(has_t1_ctl);
    }
}

TEST(ReductionsCoreTest, ScreenModeClearsSpuriousStage1DeadlockOnStage2Fallback)
{
    // Issue #75: Stage 1 (`UpperBound` zone merging) may merge clock zones across discrete
    // states and introduce uncertified over-approximate misses/deadlocks/overflows.
    // Stage 2 (`Screen`) clears Stage-1 uncertified deadlocks/overflows and refines exact
    // cones to certify `Schedulable` with `deadlock_analysis_certified == true`.
    //
    // Construct a 2-core TDG where Core 0 runs the jitter-cancel deadline-11 tasks (causing
    // Stage-1 UpperBound to report Unknown/unverified) alongside a Stage-1-spurious
    // AB/BA lock ordering guarded by exact timing separation on Core 1/2:
    //   - Core 1: P0 (start, [0,1] pre, mutex_a [1,1], mutex_b [1,1]) finishes by t=3
    //   - Core 2: P1 (offset=4, mutex_b [1,1], mutex_a [1,1]) starts only at t=4 > 3 -> ZERO exact deadlock!
    tdg::Graph g;
    g.platform.num_cpus = 3;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.shared_locks = {"mutex_a", "mutex_b"};
    g.start_bindings = {{"L", 1}, {"P0", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H1", 20, /*offset=*/1, /*jitter=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H2", 20, /*offset=*/6, /*jitter=*/0));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("P1", 20, /*offset=*/4, /*jitter=*/0));

    g.add_task(ptpn_test::make_task("H1", 0, 99, {ptpn_test::seg(2, 2)}, 20));
    g.add_task(ptpn_test::make_task("H2", 0, 98, {ptpn_test::seg(3, 3)}, 20));
    g.add_task(ptpn_test::make_task("L", 0, 96, {ptpn_test::seg(6, 6)}, /*deadline=*/11));
    g.add_task(ptpn_test::make_task(
        "P0", 1, 5,
        {ptpn_test::seg(0, 1), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
         ptpn_test::seg(0, 0)},
        10, {"mutex_a", "mutex_b"}));
    g.add_task(ptpn_test::make_task(
        "P1", 2, 5,
        {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
         ptpn_test::seg(0, 0)},
        10, {"mutex_b", "mutex_a"}));

    // UpperBound alone is uncertified (cannot certify deadlock-freedom or exact L deadline).
    verify::AnalysisOptions ub_opts;
    ub_opts.reduction = verify::WorkflowReduction::UpperBound;
    const auto ub_wf = ptpn_test::run_workflow(g, ub_opts);
    ASSERT_TRUE(ub_wf.report.has_value());
    EXPECT_FALSE(ub_wf.report->deadlock_analysis_certified);
    EXPECT_EQ(ub_wf.report->schedulability, verify::Schedulability::Unknown);
    EXPECT_EQ(ptpn_test::find_task(*ub_wf.report, "L")->verdict, verify::DeadlineVerdict::Unknown);

    // Screen mode clears any Stage-1 uncertified deadlocks/errors and certifies exact Schedulable!
    verify::AnalysisOptions screen_opts;
    screen_opts.reduction = verify::WorkflowReduction::Screen;
    Diagnostics diags;
    const auto screen_res = verify::run_analysis_workflow(g, screen_opts, &diags);
    ASSERT_TRUE(screen_res.ok()) << screen_res.error();
    ASSERT_TRUE(screen_res.value().report.has_value());
    const auto &rep = *screen_res.value().report;
    EXPECT_TRUE(rep.deadlock_analysis_certified);
    EXPECT_TRUE(rep.deadlock_states.empty());
    EXPECT_TRUE(rep.schedulable);
    EXPECT_EQ(rep.schedulability, verify::Schedulability::Schedulable);
    EXPECT_EQ(ptpn_test::find_task(rep, "L")->wcrt.value, 11);
    EXPECT_EQ(ptpn_test::find_task(rep, "L")->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_FALSE(ptpn_test::has_diagnostic(diags, "R-ANA-001"));
    EXPECT_TRUE(diags.ok());
}

TEST(ReductionsCoreTest, PriorityProjectionRejectsArbitraryTiesAndAbortOverrun)
{
    // Issue #75: `project_priority_wcrt` rejects `TieMode::Arbitrary` and `OverrunPolicy::Abort`.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.platform.tie_mode = tdg::TdgTieMode::Arbitrary;
        g.start_bindings = {{"Focus", 1}, {"Other", 1}};
        g.add_task(ptpn_test::make_task("Focus", 0, 5, {ptpn_test::seg(2, 2)}, 10));
        g.add_task(ptpn_test::make_task("Other", 0, 5, {ptpn_test::seg(2, 2)}, 10));

        EXPECT_THROW(static_cast<void>(passes::project_priority_wcrt(g, "Focus")), UnsupportedClassError);
    }

    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"Focus", 1}, {"Hidden", 1}};
        g.add_task(ptpn_test::make_task("Focus", 0, 5, {ptpn_test::seg(2, 2)}, 10));
        auto hidden = ptpn_test::make_task("Hidden", 0, 1, {ptpn_test::seg(2, 2)}, 10);
        hidden.overrun_policy = tdg::OverrunPolicy::Abort;
        g.add_task(std::move(hidden));

        EXPECT_THROW(static_cast<void>(passes::project_priority_wcrt(g, "Focus")), UnsupportedClassError);
    }
}

} // namespace
