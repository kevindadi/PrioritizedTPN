#include <gtest/gtest.h>
#include <vector>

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

} // namespace
