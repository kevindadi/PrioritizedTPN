// ============================================================================
// File: test/test_schedulers_and_locks.cpp
// Role: Formal unit & regression tests for dynamic job-clock schedulers
//       (EDF U=1.0 boundary, EDF/LLF FIFO point-tie stickiness, LLF local-event
//       core-independence, jittered EDF — #71), resource protocols (SRP
//       counting semaphore, cross-core/SMT guards, SRP self-suspension resume,
//       PCP 2nd blocking ceiling inheritance, local vs global lock scoping,
//       PIP overrun inheritance — #72), and heterogeneous + ISR overlays (#73).
// ============================================================================

#include <gtest/gtest.h>
#include <vector>

#include "common/diagnostics.h"
#include "common/result.h"
#include "engine/explorer.h"
#include "lower/lower.h"
#include "model/tdg/graph.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "test_helpers.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

// ============================================================================
// 1. Dynamic Job-Clock Policies (EDF, FIFO, LLF) & Rate/Branch Semantics
// ============================================================================

TEST(SchedulerSemanticsTest, EdfReleaseClocksAndDeadlinePreemption)
{
    // Core 0 EDF: T_long (D=12, C=5) starts at t=0; T_short (D=4, C=2) arrives at offset=2.
    // At t=2: T_short remaining deadline = 4 < T_long remaining deadline = 10 -> T_short preempts!
    // T_short finishes at t=4 (R=2); T_long resumes and finishes at t=7 (R=7).
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Edf;
    g.start_bindings = {{"T_long", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T_short", 50, /*offset=*/2));
    g.add_task(ptpn_test::make_task("T_long", 0, 1, {ptpn_test::seg(5, 5)}, /*deadline=*/12));
    g.add_task(ptpn_test::make_task("T_short", 0, 1, {ptpn_test::seg(2, 2)}, /*deadline=*/4));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T_short")->wcrt.value, 2);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T_long")->wcrt.value, 7);
}

TEST(SchedulerSemanticsTest, FifoArrivalOrderConstraintsAndNonPreemption)
{
    // Busy [10,10] runs from t=0..10 (non-preemptive).
    // A arrives at [1, 5] (offset=1, jitter=4), B arrives at exact t=4.
    // When t_A in [4, 5], B arrives earlier so B runs [10,15] and A runs [15,16] -> R_A = 16 - 4 = 12.
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fifo;
    g.start_bindings = {{"Busy", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("A", 50, /*offset=*/1, /*jitter=*/4));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("B", 50, /*offset=*/4, /*jitter=*/0));
    g.add_task(ptpn_test::make_task("Busy", 0, 1, {ptpn_test::seg(10, 10)}, 50));
    g.add_task(ptpn_test::make_task("A", 0, 1, {ptpn_test::seg(1, 1)}, 50));
    g.add_task(ptpn_test::make_task("B", 0, 1, {ptpn_test::seg(5, 5)}, 50));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const auto *a = ptpn_test::find_task(*wf.report, "A");
    ASSERT_NE(a, nullptr);
    EXPECT_TRUE(a->wcrt_exact);
    EXPECT_EQ(a->wcrt.value, 12);
    EXPECT_EQ(a->wcrt_lb.value, 12);
}

TEST(SchedulerSemanticsTest, LlfLaxityRateLawAndMaximumChiSelection)
{
    // Task A: C=4, D=5 -> initial chi = 4 - 5 = -1 (laxity = 1).
    // Task B: C=1, D=4 -> initial chi = 1 - 4 = -3 (laxity = 3).
    // EDF would pick B (D=4 < D=5), but LLF picks A (chi=-1 > chi=-3)!
    // Check both initial laxity clock values, rate law (executing A frozen, waiting B advances),
    // and final exact WCRTs (A=4, B=5).
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Llf;
    g.start_bindings = {{"A", 1}, {"B", 1}};
    g.add_task(ptpn_test::make_task("A", 0, 1, {ptpn_test::seg(4, 4)}, /*deadline=*/5));
    g.add_task(ptpn_test::make_task("B", 0, 1, {ptpn_test::seg(1, 1)}, /*deadline=*/4));

    const auto sys = lower::lower_tdg(g);
    auto explorer = ptpn_test::make_explorer(sys);
    const engine::StateClass s0 = explorer.compute_initial_class();

    const std::size_t a_ord = sys.trace.task_by_name.at("A").index();
    const std::size_t b_ord = sys.trace.task_by_name.at("B").index();
    const std::size_t la = static_cast<std::size_t>(s0.laxity_index(a_ord));
    const std::size_t lb = static_cast<std::size_t>(s0.laxity_index(b_ord));
    EXPECT_EQ(s0.zone.get_constraint(la, 0), -1);
    EXPECT_EQ(s0.zone.get_constraint(0, la), 1);
    EXPECT_EQ(s0.zone.get_constraint(lb, 0), -3);
    EXPECT_EQ(s0.zone.get_constraint(0, lb), 3);

    // During time_elapse while A executes for 4 ticks: chi(A) stays frozen at -1, chi(B) advances to -3 + 4 = +1.
    const engine::StateClass e0 = explorer.time_elapse(s0);
    EXPECT_EQ(e0.zone.get_constraint(la, 0), -1);
    EXPECT_EQ(e0.zone.get_constraint(0, la), 1);
    EXPECT_EQ(e0.zone.get_constraint(lb, 0), 1);

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "A")->wcrt.value, 4);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "B")->wcrt.value, 5);
}

TEST(SchedulerSemanticsTest, EdfExactUnitUtilizationBoundarySucceeds)
{
    // Issue #71: EDF at exact U = 1.0 (T1: C=2, P=D=4; T2: C=2, P=D=4) attains R_i == T_i == 4.
    // Synchronous boundary ordering allows completion at t=4^- before next release at t=4^+.
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Edf;
    g.start_bindings = {{"T1", 1}, {"T2", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T1", 4));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T2", 4));
    g.add_task(ptpn_test::make_task("T1", 0, 1, {ptpn_test::seg(2, 2)}, 4));
    g.add_task(ptpn_test::make_task("T2", 0, 1, {ptpn_test::seg(2, 2)}, 4));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(wf.report->schedulability, verify::Schedulability::Schedulable);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T2")->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_LE(ptpn_test::find_task(*wf.report, "T1")->wcrt.value, 4);
    EXPECT_LE(ptpn_test::find_task(*wf.report, "T2")->wcrt.value, 4);
    EXPECT_EQ(std::max(ptpn_test::find_task(*wf.report, "T1")->wcrt.value,
                       ptpn_test::find_task(*wf.report, "T2")->wcrt.value),
              4);
}

TEST(SchedulerSemanticsTest, EdfAndLlfFifoPointTieStickiness)
{
    // Issue #71: Under TieMode::Fifo, an exact point tie on remaining deadline (EDF) or
    // laxity chi (LLF) MUST keep the currently running task without spurious preemption.
    // EDF: A (C=4, D=10) starts at t=0; B (C=2, D=8) arrives at t=2 (remaining D_A == 8 == D_B).
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Edf;
        g.platform.tie_mode = tdg::TdgTieMode::Fifo;
        g.start_bindings = {{"A", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("B", 50, /*offset=*/2));
        g.add_task(ptpn_test::make_task("A", 0, 1, {ptpn_test::seg(4, 4)}, 10));
        g.add_task(ptpn_test::make_task("B", 0, 1, {ptpn_test::seg(2, 2)}, 8));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "A")->wcrt.value, 4);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "A")->max_preemptions, 0);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "B")->wcrt.value, 4);
    }

    // LLF: A (C=4, D=7, chi=-3) starts at t=0; B (C=2, D=5, chi=-3) arrives at t=2.
    // Since A's chi stayed frozen at -3 while running, chi_A == -3 == chi_B (point tie!).
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Llf;
        g.platform.tie_mode = tdg::TdgTieMode::Fifo;
        g.start_bindings = {{"A", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("B", 50, /*offset=*/2));
        g.add_task(ptpn_test::make_task("A", 0, 1, {ptpn_test::seg(4, 4)}, 7));
        g.add_task(ptpn_test::make_task("B", 0, 1, {ptpn_test::seg(2, 2)}, 5));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "A")->wcrt.value, 4);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "A")->max_preemptions, 0);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "B")->wcrt.value, 4);
    }
}

TEST(SchedulerSemanticsTest, LlfLocalEventCoreIndependence)
{
    // Issue #71: Discrete LLF on Core 0 MUST NOT be perturbed by unrelated firings on Core 1.
    // Core 0: A (C=4, D=6, chi=-2) starts over B (C=3, D=6, chi=-3). At t=2, chi_B becomes -1 > -2,
    // so an unrelated Core 1 firing at t=2 would cause a spurious switch if LLF lacked local-event gating!
    auto build = [](bool with_remote_core1) {
        tdg::Graph g;
        g.platform.num_cpus = with_remote_core1 ? 2 : 1;
        g.policy = tdg::SchedulePolicy::Llf;
        g.start_bindings = {{"A", 1}, {"B", 1}};
        g.add_task(ptpn_test::make_task("A", 0, 1, {ptpn_test::seg(4, 4)}, 6));
        g.add_task(ptpn_test::make_task("B", 0, 1, {ptpn_test::seg(3, 3)}, 7));
        if (with_remote_core1)
        {
            g.start_bindings.push_back({"Remote", 1});
            g.add_task(ptpn_test::make_task("Remote", 1, 1, {ptpn_test::seg(2, 2)}, 10));
        }
        return g;
    };

    const auto wf_solo = ptpn_test::run_workflow(build(false));
    const auto wf_dual = ptpn_test::run_workflow(build(true));
    ASSERT_TRUE(wf_solo.report.has_value());
    ASSERT_TRUE(wf_dual.report.has_value());

    for (const char *name : {"A", "B"})
    {
        const auto *s = ptpn_test::find_task(*wf_solo.report, name);
        const auto *d = ptpn_test::find_task(*wf_dual.report, name);
        ASSERT_NE(s, nullptr);
        ASSERT_NE(d, nullptr);
        EXPECT_EQ(d->wcrt.value, s->wcrt.value) << name;
        EXPECT_EQ(d->bcrt.value, s->bcrt.value) << name;
        EXPECT_EQ(d->verdict, s->verdict) << name;
    }
}

TEST(SchedulerSemanticsTest, JitteredEdfReleaseWithoutFalseOverlap)
{
    // Issue #71: Periodic EDF with release jitter 0 < J < P completes without false job-overlap error.
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Edf;
    g.start_bindings = {{"T1", 1}, {"T2", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T1", 10, /*offset=*/0, /*jitter=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T2", 10, /*offset=*/0, /*jitter=*/0));
    g.add_task(ptpn_test::make_task("T1", 0, 1, {ptpn_test::seg(3, 3)}, 10));
    g.add_task(ptpn_test::make_task("T2", 0, 1, {ptpn_test::seg(2, 2)}, 10));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T2")->verdict, verify::DeadlineVerdict::Meets);
}

// ============================================================================
// 2. Resource Protocols (PIP, PCP, SRP, Spinlocks)
// ============================================================================

TEST(LockProtocolSemanticsTest, PipDirectInheritanceAndLowerSegmentPriorityOverride)
{
    // Regression test for PipRule::effective_priority when holder's CS segment has
    // a per-segment priority override LOWER than task.base_priority:
    // Holder L has base_priority=10, but CS segment priority=2; holds mutex_m.
    // Waiter W (prio 5) blocks on mutex_m. Medium task M (prio 3) is ready on Core 0.
    // L MUST inherit W's priority 5 (beating M=3) and finish its CS before M runs!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Pip;
    g.shared_locks = {"mutex_m"};
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("W", 100, /*offset=*/1));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("M", 100, /*offset=*/1));

    g.add_task(ptpn_test::make_task(
        "L", 0, /*base_priority=*/10,
        {ptpn_test::seg(0, 0), ptpn_test::seg(4, 4, true, /*seg_prio=*/2), ptpn_test::seg(0, 0)}, 30, {"mutex_m"}));
    g.add_task(ptpn_test::make_task(
        "W", 0, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 30, {"mutex_m"}));
    g.add_task(ptpn_test::make_task("M", 0, 3, {ptpn_test::seg(6, 6)}, 30));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    // L starts at t=0, acquires mutex_m, runs 1 tick [0,1]. At t=1 W and M arrive.
    // W tries to acquire mutex_m and blocks -> L inherits prio 5 > M(3) -> L finishes at t=4 -> W finishes at t=5 (R_W=4).
    // (Without the inherited-priority fix, M would preempt L for 6 ticks, making R_W=10!)
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "W")->wcrt.value, 4);
}

TEST(LockProtocolSemanticsTest, PcpPreventsCrossedLockDeadlockAndSrpIsolatesUnrelatedCores)
{
    // PCP prevents AB/BA crossed-lock deadlock on Core 0.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Pcp;
        g.shared_locks = {"mutex_a", "mutex_b"};
        g.start_bindings = {{"L", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 100, /*offset=*/1));
        g.add_task(ptpn_test::make_task(
            "L", 0, 1,
            {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
             ptpn_test::seg(0, 0)},
            30, {"mutex_a", "mutex_b"}));
        g.add_task(ptpn_test::make_task(
            "H", 0, 10,
            {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
             ptpn_test::seg(0, 0)},
            30, {"mutex_b", "mutex_a"}));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.report->deadlock_states.empty());
        EXPECT_TRUE(wf.report->schedulable);
    }

    // SRP isolates a 0-lock task on Core 1 from a mutex ceiling held on Core 0.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Srp;
        g.shared_locks = {"mutex_L"};
        g.start_bindings = {{"Holder0", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("High0", 30, /*offset=*/10));
        g.periodic_bindings.push_back(ptpn_test::make_periodic("Other1", 30, /*offset=*/1));
        g.add_task(ptpn_test::make_task(
            "Holder0", 0, 1, {ptpn_test::seg(0, 0), ptpn_test::seg(5, 5), ptpn_test::seg(0, 0)}, 20, {"mutex_L"}));
        g.add_task(ptpn_test::make_task(
            "High0", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_L"}));
        g.add_task(ptpn_test::make_task("Other1", 1, 5, {ptpn_test::seg(2, 2)}, 3));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "Other1")->wcrt.value, 2);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "Other1")->verdict, verify::DeadlineVerdict::Meets);
    }
}

TEST(LockProtocolSemanticsTest, SpinLockBusyOccupancyBlocksLocalLowPriority)
{
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.resources.push_back(ptpn_test::make_resource("s1", tdg::LockKind::Spin));
    g.start_bindings = {{"SpinH", 1}, {"LocalL", 1}, {"OtherH", 1}};
    g.add_task(ptpn_test::make_task(
        "SpinH", 0, 10, {ptpn_test::seg(1, 1), ptpn_test::seg(3, 3), ptpn_test::seg(1, 1)}, 30, {"s1"}));
    g.add_task(ptpn_test::make_task("LocalL", 0, 1, {ptpn_test::seg(2, 2)}, 30));
    g.add_task(ptpn_test::make_task(
        "OtherH", 1, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(5, 5), ptpn_test::seg(1, 1)}, 30, {"s1"}));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->deadlock_states.empty());
    // OtherH holds s1 for [0,5]; SpinH runs [0,1] then busy-spins [1,5], holds s1 [5,8], post [8,9] -> LocalL finishes at 11.
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "LocalL")->wcrt.value, 11);
}

TEST(LockProtocolSemanticsTest, SrpCountingSemaphoreBlocksMediumWhenExhausted)
{
    // Issue #72: Baker's SRP for counting semaphore `sem_r` (capacity=2, ceiling=10 via H_ceil):
    //   - When only 1 unit is held (marking[sem_r] == 1 >= 1), ceiling does NOT rise -> M (prio 5) preempts L1!
    //   - When BOTH units are held (marking[sem_r] == 0 < 1), ceiling rises to 10 -> M (prio 5) is BLOCKED!
    auto build_case = [](bool exhaust_both_units) {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Srp;
        g.resources.push_back(ptpn_test::make_resource("sem_r", tdg::LockKind::Semaphore, /*capacity=*/2, /*init=*/2));
        g.start_bindings = {{"L1", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("H_ceil", 100, /*offset=*/50));
        g.periodic_bindings.push_back(ptpn_test::make_periodic("M", 100, /*offset=*/2));

        // L1 (prio 1) acquires unit 1 of sem_r at t=0, then self-suspends [1, 7] while holding unit 1.
        tdg::TaskSpec l1;
        l1.id = "L1";
        l1.core = 0;
        l1.has_core = true;
        l1.priority = 1;
        l1.has_priority = true;
        l1.deadline = 30;
        l1.has_deadline = true;
        l1.segments = {
            tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "sem_r", false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Suspend, "suspend", 6, 6, std::nullopt, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "sem_r", false},
        };
        g.add_task(std::move(l1));

        if (exhaust_both_units)
        {
            // L2 (prio 2) arrives at t=1 (while L1 is suspended holding 1 unit) and acquires unit 2
            // for CS [1, 6], making marking[sem_r] == 0 when M arrives at t=2!
            g.periodic_bindings.push_back(ptpn_test::make_periodic("L2", 100, /*offset=*/1));
            g.add_task(ptpn_test::make_task(
                "L2", 0, 2, {ptpn_test::seg(0, 0), ptpn_test::seg(5, 5), ptpn_test::seg(0, 0)}, 30, {"sem_r"}));
        }

        g.add_task(ptpn_test::make_task("M", 0, 5, {ptpn_test::seg(2, 2)}, 30));
        g.add_task(ptpn_test::make_task(
            "H_ceil", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 30, {"sem_r"}));
        return g;
    };

    // 1 unit held -> M unblocked at t=2, finishes at t=4 (WCRT=2).
    const auto wf_one = ptpn_test::run_workflow(build_case(false));
    ASSERT_TRUE(wf_one.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf_one.report, "M")->wcrt.value, 2);

    // Both units held (marking[sem_r] == 0) -> M blocked until L2 releases at t=6, finishes at t=8 (WCRT=6!).
    const auto wf_both = ptpn_test::run_workflow(build_case(true));
    ASSERT_TRUE(wf_both.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf_both.report, "M")->wcrt.value, 6);
}

TEST(LockProtocolSemanticsTest, SrpRejectsCrossCoreMutexAndSmtButAllowsPartitionedPerCoreMutexes)
{
    // Issue #72: SRP rejects cross-core shared mutex with UnsupportedClassError / E-UNS-001.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Srp;
        g.shared_locks = {"mutex_g"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(0, 0)}, 20, {"mutex_g"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(0, 0)}, 20, {"mutex_g"}));

        const auto sys = lower::lower_tdg(g);
        EXPECT_THROW(static_cast<void>(passes::ext::make_scheduler_rule(sys.trace.policy, sys.net, &sys.trace)),
                     UnsupportedClassError);

        Diagnostics diags;
        const auto res = verify::run_analysis_workflow(g, {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-UNS-001", "lock:mutex_g"));
    }

    // SRP rejects cores_per_cpu > 1 with UnsupportedClassError / E-UNS-001.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.platform.cores_per_cpu = 2;
        g.policy = tdg::SchedulePolicy::Srp;
        g.shared_locks = {"mutex_a"};
        g.start_bindings = {{"T0", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(0, 0)}, 20, {"mutex_a"}));

        Diagnostics diags;
        const auto res = verify::run_analysis_workflow(g, {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-UNS-001", "config:cores_per_cpu"));
    }

    // Partitioned per-core mutexes (mutex_0 on Core 0, mutex_1 on Core 1) are accepted under SRP!
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Srp;
        g.shared_locks = {"mutex_0", "mutex_1"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(0, 0)}, 10, {"mutex_0"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(3, 3), ptpn_test::seg(0, 0)}, 10, {"mutex_1"}));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_TRUE(wf.report->schedulable);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T0")->wcrt.value, 2);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->wcrt.value, 3);
    }
}

TEST(LockProtocolSemanticsTest, SrpSelfSuspensionGatesCpuResumeNotOffCpuSuspend)
{
    // Issue #72: Under SRP, M (prio 5: Compute[1,1] -> Suspend[2,2] -> Compute[1,1]) starts at t=0.
    // At t=1 M enters off-CPU Suspend[2,2], letting L (prio 1) acquire `mutex_m` (ceil=10) for CS [1,7].
    // M's off-CPU Suspend MUST run unblocked [1,3] (finishing at t=3), AND M's post-suspension CPU
    // resume MUST be gated by SRP ceiling 10 >= 5 until L releases `mutex_m` at t=7 -> WCRT(M) == 8!
    // (If resume were unblocked: WCRT=4; if off-CPU suspend were wrongly blocked: WCRT=10.)
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Srp;
    g.shared_locks = {"mutex_m"};
    g.start_bindings = {{"M", 1}, {"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H_ceil", 100, /*offset=*/50));

    tdg::TaskSpec m;
    m.id = "M";
    m.core = 0;
    m.has_core = true;
    m.priority = 5;
    m.has_priority = true;
    m.deadline = 20;
    m.has_deadline = true;
    m.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Suspend, "suspend", 2, 2, std::nullopt, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
    };
    g.add_task(std::move(m));

    tdg::TaskSpec l;
    l.id = "L";
    l.core = 0;
    l.has_core = true;
    l.priority = 1;
    l.has_priority = true;
    l.deadline = 20;
    l.has_deadline = true;
    l.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_m", false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 6, 6, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_m", false},
    };
    g.add_task(std::move(l));

    g.add_task(ptpn_test::make_task(
        "H_ceil", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_m"}));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L")->wcrt.value, 7);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "M")->wcrt.value, 8);
}

TEST(LockProtocolSemanticsTest, PcpSecondBlockingCeilingPriorityInheritance)
{
    // Issue #72: Under PCP, EVERY lock holder whose held ceiling >= waiter_prio MUST inherit
    // waiter's priority (not only the single highest-ceiling holder).
    // - L2 (prio 2, start=1) acquires `mutex_2` (ceil=15) at t=0 for CS [0,5] (no post-CS tail).
    // - L1 (prio 16 > 15, offset=1) acquires `mutex_1` (ceil=20) at t=1 and self-suspends [1,9].
    // - At t=2, W (prio 10) tries to acquire free `mutex_3` (blocked by BOTH mutex_1=20 and mutex_2=15)
    //   and M (prio 5, 0-lock [6,6]) becomes ready.
    // L2 holds the 2nd-highest blocking ceiling (15 >= 10), so L2 MUST inherit W's prio 10 > M(5)
    // and finish its remaining 3 ticks [2,5] BEFORE M -> WCRT(L2) == 5 (NOT >= 12)!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Pcp;
    g.shared_locks = {"mutex_1", "mutex_2", "mutex_3"};
    g.start_bindings = {{"L2", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("L1", 100, /*offset=*/1));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("W", 100, /*offset=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("M", 100, /*offset=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H_top", 100, /*offset=*/50));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H_mid", 100, /*offset=*/50));

    tdg::TaskSpec l2;
    l2.id = "L2";
    l2.core = 0;
    l2.has_core = true;
    l2.priority = 2;
    l2.has_priority = true;
    l2.deadline = 30;
    l2.has_deadline = true;
    l2.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_2", false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 5, 5, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_2", false},
    };
    g.add_task(std::move(l2));

    tdg::TaskSpec l1;
    l1.id = "L1";
    l1.core = 0;
    l1.has_core = true;
    l1.priority = 16;
    l1.has_priority = true;
    l1.deadline = 30;
    l1.has_deadline = true;
    l1.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
        tdg::TaskSegment{tdg::SegmentKind::Suspend, "suspend", 8, 8, std::nullopt, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
    };
    g.add_task(std::move(l1));

    g.add_task(ptpn_test::make_task(
        "W", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 30, {"mutex_3"}));
    g.add_task(ptpn_test::make_task("M", 0, 5, {ptpn_test::seg(6, 6)}, 30));
    g.add_task(ptpn_test::make_task(
        "H_top", 0, 20, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 30, {"mutex_1"}));
    g.add_task(ptpn_test::make_task(
        "H_mid", 0, 15, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 30, {"mutex_2"}));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L2")->wcrt.value, 5);
}

TEST(LockProtocolSemanticsTest, MultiCoreLocalVsGlobalLockScoping)
{
    // Issue #72: Core 0 and Core 1 share cross-core global lock `mutex_g`, while `mutex_l0` is
    // strictly local to Core 0 and `mutex_l1` is strictly local to Core 1.
    // Under PCP, L0 holding high-ceiling `mutex_l0` (ceil=20) on Core 0 MUST NOT ceiling-block
    // T1 (prio 5) acquiring `mutex_l1` on Core 1 -> WCRT(T1) == 2 (NOT 6!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Pcp;
    g.shared_locks = {"mutex_g", "mutex_l0", "mutex_l1"};
    g.start_bindings = {{"L0", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T1", 100, /*offset=*/1));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H0", 100, /*offset=*/50));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("G0", 100, /*offset=*/50));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("G1", 100, /*offset=*/50));

    g.add_task(ptpn_test::make_task(
        "L0", 0, 1, {ptpn_test::seg(0, 0), ptpn_test::seg(5, 5), ptpn_test::seg(0, 0)}, 20, {"mutex_l0"}));
    g.add_task(ptpn_test::make_task(
        "H0", 0, 20, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_l0"}));
    g.add_task(ptpn_test::make_task(
        "G0", 0, 1, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_g"}));
    g.add_task(ptpn_test::make_task(
        "G1", 1, 1, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_g"}));
    g.add_task(ptpn_test::make_task(
        "T1", 1, 5, {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(0, 0)}, 20, {"mutex_l1"}));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T1")->wcrt.value, 2);
}

TEST(LockProtocolSemanticsTest, PipPreservesInheritanceDuringMultiSegmentJobOverrun)
{
    // Issue #72: Multi-segment task L (unit capacity Drop, prio 1, pre [1,1] + `mutex_m` CS [4,4],
    // period=3) experiences a Job-2 arrival in `L_ready` at t=3 while Job 1 is still in CS holding
    // `mutex_m` (`L_ready == 1` AND `L_hold == 1` simultaneously!).
    // W (prio 10, offset=2) blocks on `mutex_m`; M (prio 5, offset=3) arrives right at L's overrun.
    // PIP MUST keep inheriting W's priority 10 onto L's active Job 1 despite the overrun token in
    // `L_ready` -> L finishes CS at t=5, W finishes at t=6 (WCRT(W) == 4, NOT preempted by M!).
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Pip;
    g.shared_locks = {"mutex_m"};
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("L", 3));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("W", 100, /*offset=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("M", 100, /*offset=*/3));

    tdg::TaskSpec l;
    l.id = "L";
    l.core = 0;
    l.has_core = true;
    l.priority = 1;
    l.has_priority = true;
    l.deadline = 20;
    l.has_deadline = true;
    l.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_m", false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 4, 4, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_m", false},
    };
    g.add_task(std::move(l));
    g.add_task(ptpn_test::make_task(
        "W", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"mutex_m"}));
    g.add_task(ptpn_test::make_task("M", 0, 5, {ptpn_test::seg(6, 6)}, 20));

    verify::AnalysisOptions opts;
    opts.time_horizon = 15;
    opts.build_scg_graph = true;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_TRUE(wf.graph.has_value());

    // Confirm an overrun state (L_ready > 0 while L holds mutex_m) was genuinely reached.
    const auto *lt = wf.system.trace.find_task("L");
    ASSERT_NE(lt, nullptr);
    ASSERT_EQ(lt->lock_spans.size(), 1u);
    bool saw_overrun_while_holding = false;
    for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
    {
        const auto &m = wf.graph->discrete(v).marking;
        if (m[lt->entry_place.index()] > 0)
        {
            for (const PlaceId hp : lt->lock_spans[0].hold_places)
            {
                if (m[hp.index()] > 0)
                {
                    saw_overrun_while_holding = true;
                }
            }
        }
    }
    EXPECT_TRUE(saw_overrun_while_holding);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "W")->wcrt.value, 4);
}

// ============================================================================
// 3. Heterogeneous Cores & Hardware Interrupts (ISRs, disable_irq, NMI)
// ============================================================================

TEST(HeteroAndInterruptsTest, HeterogeneousCorePoliciesAndSpeedScaling)
{
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::FixedResume;
    tdg::CoreSpec big;
    big.id = 0;
    big.type = "big";
    big.speed = 2.0;
    big.policy = tdg::SchedulePolicy::FixedResume;
    tdg::CoreSpec little;
    little.id = 1;
    little.type = "little";
    little.speed = 1.0;
    little.policy = tdg::SchedulePolicy::FixedRestart;
    g.platform.cores = {big, little};
    g.start_bindings = {{"L0", 1}, {"L1", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H0", 50, /*offset=*/1));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H1", 50, /*offset=*/2));

    // Core 0 (speed 2.0, Resume): L0 [6,6]->[3,3], H0 [2,2]->[1,1] at t=1 -> L0 WCRT = 3 + 1 = 4.
    // Core 1 (speed 1.0, Restart): L1 [5,5], H1 [2,2] at t=2 -> restarts after 2 -> L1 WCRT = 2 + 2 + 5 = 9.
    g.add_task(ptpn_test::make_task("L0", 0, 1, {ptpn_test::seg(6, 6)}, 20));
    g.add_task(ptpn_test::make_task("H0", 0, 10, {ptpn_test::seg(2, 2)}, 20));
    g.add_task(ptpn_test::make_task("L1", 1, 1, {ptpn_test::seg(5, 5)}, 20));
    g.add_task(ptpn_test::make_task("H1", 1, 10, {ptpn_test::seg(2, 2)}, 20));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L0")->wcrt.value, 4);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L1")->wcrt.value, 9);
}

TEST(HeteroAndInterruptsTest, DisableIrqMasksMaskableIsrButNotNmiAndPreservesContext)
{
    // Task T (non-preemptive, disable_irq=true, [5, 5]) runs at t=0.
    // Maskable IRQ ([2, 2]) arrives at t=1 -> masked by T's disable_irq!
    // NMI (maskable=false, [2, 2]) arrives at t=2 -> preempts T for [2, 4]!
    // At t=4 NMI finishes -> T resumes from frozen h_T=2 (preserving disable_irq context!)
    // and finishes its remaining 3 ticks [4, 7] BEFORE maskable IRQ runs [7, 9]!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"T", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("IRQ", 100, /*offset=*/1));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("NMI", 100, /*offset=*/2));

    g.add_task(ptpn_test::make_task("T", 0, 1, {ptpn_test::seg(5, 5, false, std::nullopt, /*disable_irq=*/true)}, 20));
    g.add_task(ptpn_test::make_isr("IRQ", 0, 5, {ptpn_test::seg(2, 2)}, /*maskable=*/true, /*nested=*/false, 20));
    g.add_task(ptpn_test::make_isr("NMI", 0, 20, {ptpn_test::seg(2, 2)}, /*maskable=*/false, /*nested=*/false, 20));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "NMI")->wcrt.value, 2);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "T")->wcrt.value, 7);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "IRQ")->wcrt.value, 8); // arrived at 1, finished at 9 -> 8
}

TEST(HeteroAndInterruptsTest, HeterogeneousEdfPlusFixedCap2PlusIsr)
{
    // Issue #73: Core 0 runs EDF (cap=1) while Core 1 runs Fixed (cap=2) + hardware ISR.
    // Per-core job-clock scoping keeps EDF clocks isolated to Core 0 without corrupting Core 1
    // Fixed priority order or allocating unbounded job clocks for Fixed tasks / ISRs.
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    tdg::CoreSpec c0;
    c0.id = 0;
    c0.type = "edf_core";
    c0.capacity = 1;
    c0.policy = tdg::SchedulePolicy::Edf;
    tdg::CoreSpec c1;
    c1.id = 1;
    c1.type = "fixed_smt2";
    c1.capacity = 2;
    c1.policy = tdg::SchedulePolicy::Fixed;
    g.platform.cores = {c0, c1};

    g.start_bindings = {{"E1", 1}, {"E2", 1}, {"F_hi", 1}, {"F_mid", 1}, {"F_lo", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("E1", 10));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("E2", 10));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("IRQ1", 20, /*offset=*/1));

    // Core 0 EDF: E1 (D=5, C=2) runs before E2 (D=10, C=3) -> WCRT(E1)=2, WCRT(E2)=5.
    g.add_task(ptpn_test::make_task("E1", 0, 1, {ptpn_test::seg(2, 2)}, 5));
    g.add_task(ptpn_test::make_task("E2", 0, 1, {ptpn_test::seg(3, 3)}, 10));
    // Core 1 Fixed (cap=2): F_hi (prio 10, [3,3]) & F_mid (prio 5, [3,3]) share 2 slots;
    // IRQ1 (offset=1, [1,1]) takes 1 slot at [1,2] preempting F_mid -> F_hi=3, F_mid=4, F_lo waits until t=3 -> 5!
    g.add_task(ptpn_test::make_task("F_hi", 1, 10, {ptpn_test::seg(3, 3)}, 10));
    g.add_task(ptpn_test::make_task("F_mid", 1, 5, {ptpn_test::seg(3, 3)}, 10));
    g.add_task(ptpn_test::make_task("F_lo", 1, 1, {ptpn_test::seg(2, 2)}, 10));
    g.add_task(ptpn_test::make_isr("IRQ1", 1, 20, {ptpn_test::seg(1, 1)}, true, false, 10));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "E1")->wcrt.value, 2);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "E2")->wcrt.value, 5);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "IRQ1")->wcrt.value, 1);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "F_hi")->wcrt.value, 3);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "F_mid")->wcrt.value, 4);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "F_lo")->wcrt.value, 5);
}

TEST(HeteroAndInterruptsTest, Cap2CoreWithIsrAndSpinlockDoesNotDoubleCountSlots)
{
    // Issue #73: On a cap=2 core with an ISR overlay and a spinning task, Tier 3 MUST NOT
    // double-count the spinning task's busy slot.
    // Core 1 holds `spin_s` for [0, 3]. On Core 0 (cap=2), SpinTask spins on slot 1 during [0, 3],
    // while NormalTask (prio 5, [4, 4]) MUST run concurrently on slot 2 during [0, 4] -> WCRT == 4
    // (NOT 7 from double-counting SpinTask's spin slot across Tier 2 + Tier 3!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    tdg::CoreSpec c0;
    c0.id = 0;
    c0.capacity = 2;
    tdg::CoreSpec c1;
    c1.id = 1;
    c1.capacity = 1;
    g.platform.cores = {c0, c1};
    g.resources.push_back(ptpn_test::make_resource("spin_s", tdg::LockKind::Spin));
    g.start_bindings = {{"Holder1", 1}, {"Spin0", 1}, {"Normal0", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("IRQ0", 100, /*offset=*/50));

    g.add_task(ptpn_test::make_task(
        "Holder1", 1, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(3, 3), ptpn_test::seg(0, 0)}, 20, {"spin_s"}));
    g.add_task(ptpn_test::make_task(
        "Spin0", 0, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0)}, 20, {"spin_s"}));
    g.add_task(ptpn_test::make_task("Normal0", 0, 5, {ptpn_test::seg(4, 4)}, 20));
    g.add_task(ptpn_test::make_isr("IRQ0", 0, 20, {ptpn_test::seg(1, 1)}, true, false, 20));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "Normal0")->wcrt.value, 4);
}

TEST(HeteroAndInterruptsTest, NonNestedIsrOverrunIsolation)
{
    // Issue #73: Non-nested multi-segment ISR with Queue overrun (`isr_admitted_places_` tracks
    // only admitted places consumed by each transition, NOT entry place `IRQ_ready`).
    // On a cap=2 core, Job 1 of IRQ is in segment 2 when Job 2 arrives in `IRQ_ready` at t=4;
    // Job 2 MUST NOT run concurrently with Job 1, nor steal a second core slot from NormalTask!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.platform.cores_per_cpu = 2;
    g.start_bindings = {{"IRQ", 1}, {"Normal", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("IRQ", 4));

    tdg::TaskSpec isr;
    isr.id = "IRQ";
    isr.core = 0;
    isr.has_core = true;
    isr.priority = 20;
    isr.has_priority = true;
    isr.is_isr = true;
    isr.irq_priority = 20;
    isr.has_irq_priority = true;
    isr.maskable = true;
    isr.nested = false;
    isr.overrun_policy = tdg::OverrunPolicy::Queue;
    isr.queue_depth = 2;
    isr.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 3, 3, false, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 3, 3, false, std::nullopt, {}, false},
    };
    g.add_task(std::move(isr));
    g.add_task(ptpn_test::make_task("Normal", 0, 5, {ptpn_test::seg(5, 5)}, 10));

    verify::AnalysisOptions opts;
    opts.time_horizon = 12;
    opts.build_scg_graph = true;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_TRUE(wf.graph.has_value());

    // Normal runs uninterrupted on slot 2 for [0, 5] even while IRQ Job 1 (in seg 2 at t=4)
    // and queued IRQ Job 2 (at IRQ_ready at t=4) coexist!
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "Normal")->wcrt.value, 5);

    // At no state may two transitions of IRQ be simultaneously active in priority_enabled.
    const auto *it = wf.system.trace.find_task("IRQ");
    ASSERT_NE(it, nullptr);
    for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
    {
        int active_irq = 0;
        for (const TransitionId tid : it->exec_transitions)
        {
            if (engine::contains(wf.graph->discrete(v).priority_enabled, tid.index()))
            {
                ++active_irq;
            }
        }
        EXPECT_LE(active_irq, 1);
    }
}

} // namespace
