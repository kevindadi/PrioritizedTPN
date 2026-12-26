// ============================================================================
// File: test/test_firing_and_clock_semantics.cpp
// Role: Formal unit & regression tests for P-TPN firing urgency, intermediate
//       marking clock persistence, TieMode::Fifo mixed-zone admission &
//       monotonicity, CRPD mixed-zone splitting, T_NS eviction clock reset,
//       ZoneGraph canonicalization, and open-interval rejection (#67).
// ============================================================================

#include <algorithm>
#include <gtest/gtest.h>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

#include "common/diagnostics.h"
#include "engine/dbm/clock_state.h"
#include "engine/explorer.h"
#include "engine/semantics.h"
#include "engine/state_class.h"
#include "model/ptpn/net.h"
#include "test_helpers.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

// ============================================================================
// 1. Firing Semantics under Time Intervals (Urgency, Guards, Exact Dwell Bounds)
// ============================================================================

TEST(FiringSemanticsTest, UrgencyCapsDwellAndBlocksUnreachableIntervals)
{
    // t_fast [1, 3] and t_slow [5, 8] both start enabled concurrently on control core.
    // Strong time semantics caps time elapse at t=3, so t_slow cannot fire before t_fast.
    petri::Net net;
    const PlaceId p_fast = net.add_place("p_fast", 1);
    const PlaceId p_slow = net.add_place("p_slow", 1);
    const PlaceId p_done = net.add_place("p_done", 2);
    net.set_initial_marking(p_fast, 1);
    net.set_initial_marking(p_slow, 1);

    const TransitionId t_fast = net.add_transition("t_fast", petri::TimeInterval(1, 3), 0, kControlCore);
    const TransitionId t_slow = net.add_transition("t_slow", petri::TimeInterval(5, 8), 0, kControlCore);
    net.set_pre_arc(p_fast, t_fast, 1);
    net.set_post_arc(t_fast, p_done, 1);
    net.set_pre_arc(p_slow, t_slow, 1);
    net.set_post_arc(t_slow, p_done, 1);

    engine::StateClassExplorer explorer(net);
    const engine::StateClass initial = explorer.compute_initial_class();
    const engine::StateClass elapsed = explorer.time_elapse(initial);

    EXPECT_TRUE(explorer.is_firable(elapsed, t_fast.index()));
    EXPECT_FALSE(explorer.is_firable(elapsed, t_slow.index()));

    // After t_fast fires at [1, 3], t_slow keeps h(t_slow) in [1, 3] and then fires at [5, 8].
    engine::StateClass after_fast;
    ASSERT_TRUE(explorer.fire(elapsed, t_fast.index(), after_fast));
    const std::size_t slow_idx = static_cast<std::size_t>(after_fast.exec_index(t_slow.index()));
    EXPECT_EQ(after_fast.zone.get_constraint(0, slow_idx), -1);
    EXPECT_EQ(after_fast.zone.get_constraint(slow_idx, 0), 3);

    const engine::StateClass after_fast_elapsed = explorer.time_elapse(after_fast);
    EXPECT_TRUE(explorer.is_firable(after_fast_elapsed, t_slow.index()));
    EXPECT_EQ(after_fast_elapsed.zone.get_constraint(slow_idx, 0), 8);
}

TEST(FiringSemanticsTest, IsFirableRejectsEmptyAndHandlesNonCanonicalZones)
{
    petri::Net net;
    const PlaceId p = net.add_place("p", 1);
    net.set_initial_marking(p, 1);
    const TransitionId t = net.add_transition("t", petri::TimeInterval(2, 5), 0, kControlCore);
    net.set_pre_arc(p, t, 1);

    engine::StateClassExplorer explorer(net);
    engine::StateClass st = explorer.compute_initial_class();
    // Corrupt into an empty zone (x1 >= 6 and x1 <= 2).
    st.zone.set_constraint(0, 1, -6);
    st.zone.set_constraint(1, 0, 2);
    EXPECT_FALSE(explorer.is_firable(st, t.index()));

    // Non-canonical consistent zone where direct entry looks >= 2 but canonical upper bound is 1.
    engine::StateClass st2 = explorer.compute_initial_class();
    st2.zone = engine::DBM(3);
    st2.zone.set_constraint(1, 2, 1);
    st2.zone.set_constraint(2, 0, 0);
    st2.zone.set_constraint(1, 0, 10); // loose before minimization; canonical x1 <= 1 < 2
    EXPECT_FALSE(explorer.is_firable(st2, t.index()));
}

TEST(FiringSemanticsTest, ExactDwellMaxClampedByConcurrentActiveTransitions)
{
    // Regression test for exact dwell_max on FiringEdge:
    // t_l (core 0, prio 1, [1, 10]) runs for [0, 3] while t_h_trigger (ctrl, [0, 3]) fires
    // and releases t_h (core 0, prio 10, [1, 1]) + t_c1 (core 1, prio 1, [2, 2]).
    // When t_h finishes after 1 tick, t_l resumes on core 0 with h_l in [0, 3] while t_c1
    // already has h_c1 == 1 (only 1 tick remaining before latest=2).
    // Therefore the maximum dwell before t_l can fire in that state is at most 1 (NOT 4).
    petri::Net net;
    const PlaceId pl = net.add_place("pl", 1);
    const PlaceId ptrig = net.add_place("ptrig", 1);
    const PlaceId ph = net.add_place("ph", 1);
    const PlaceId pc1 = net.add_place("pc1", 1);
    net.set_initial_marking(pl, 1);
    net.set_initial_marking(ptrig, 1);

    const TransitionId tl = net.add_transition("tl", petri::TimeInterval(1, 10), 1, 0, true);
    const TransitionId trig = net.add_transition("trig", petri::TimeInterval(0, 3), 0, kControlCore, false);
    const TransitionId th = net.add_transition("th", petri::TimeInterval(1, 1), 10, 0, false);
    const TransitionId tc1 = net.add_transition("tc1", petri::TimeInterval(2, 2), 1, 1, false);

    net.set_pre_arc(pl, tl, 1);
    net.set_pre_arc(ptrig, trig, 1);
    net.set_post_arc(trig, ph, 1);
    net.set_post_arc(trig, pc1, 1);
    net.set_pre_arc(ph, th, 1);
    net.set_pre_arc(pc1, tc1, 1);
    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    engine::StateClassExplorer explorer(net);
    explorer.build(128);

    bool checked_resumed_state = false;
    const auto &g = explorer.graph();
    for (engine::SCVertex v = 0; v < g.num_vertices(); ++v)
    {
        const engine::StateClass sc = g.vertex(v);
        if (sc.priority_enabled == (engine::TransitionSet{tl.index(), tc1.index()}))
        {
            const std::size_t c1_idx = static_cast<std::size_t>(sc.exec_index(tc1.index()));
            if (sc.zone.get_constraint(0, c1_idx) == -1 && sc.zone.get_constraint(c1_idx, 0) == 1)
            {
                checked_resumed_state = true;
                for (const auto &rec : g.out_edges(v))
                {
                    if (rec.weight.transition_id == static_cast<int>(tl.index()))
                    {
                        EXPECT_LE(rec.weight.dwell_max, 1);
                    }
                }
            }
        }
    }
    EXPECT_TRUE(checked_resumed_state);
}

TEST(FiringSemanticsTest, ZeroDurationLowPriorityCannotPreemptHighPriority)
{
    // Regression test for force_completed_transitions on [0, 0] transitions:
    // H (core 0, prio 10, [5, 5]) runs from t=0. At t=1, A (core 1, [1, 1]) releases
    // low-priority L (core 0, prio 1, [0, 0], suspendable=true).
    // L has NOT been scheduled yet and must wait until H finishes at t=5 (WCRT(L) = 4, NOT 0!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"H", 1}, {"A", 1}};
    g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(5, 5)}));
    g.add_task(ptpn_test::make_task("A", 1, 5, {ptpn_test::seg(1, 1)}));
    g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(0, 0)}, 10, {}, true));
    g.edges.push_back(ptpn_test::make_edge("A", "L"));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const auto *l = ptpn_test::find_task(*wf.report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->wcrt_exact);
    EXPECT_EQ(l->bcrt.value, 4);
    EXPECT_EQ(l->wcrt.value, 4);
}

TEST(FiringSemanticsTest, CompletedPositiveTransitionFinishesBeforeSimultaneousArrivalPreempts)
{
    // L (core 0, prio 1, [5, 5]) finishes exact 5 ticks at t=5 when H (core 0, prio 10, [2, 2])
    // arrives at exact offset=5. Even when H_offset_fire orders ahead of L at t=5,
    // force_completed_transitions completes L at delta=0 (WCRT(L) = 5, no spurious preemption to 7).
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 50, /*offset=*/5));
    g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(5, 5)}, 10, {}, true));
    g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 10));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const auto *l = ptpn_test::find_task(*wf.report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->wcrt_exact);
    EXPECT_EQ(l->wcrt.value, 5);
    EXPECT_EQ(l->bcrt.value, 5);
}

// ============================================================================
// 2. Next-State Update Semantics (Intermediate Marking, Saturation, Priority, Ties)
// ============================================================================

TEST(NextStateSemanticsTest, IntermediateMarkingResetsConflictingClockButPreservesMultiToken)
{
    // Standard Berthomieu-Diaz intermediate-marking test:
    // Shared place p feeds both t_self [2, 2] (Pre=1, Post=1) and t_other [5, 5] (Pre=1, Post=done).
    // Case A: M0(p) = 1 -> firing t_self leaves M_int(p) = 0, disabling t_other before re-enabling it.
    //         t_other is NEWLY enabled and MUST reset h(t_other) = 0 (can never reach 5!).
    // Case B: M0(p) = 2 -> firing t_self leaves M_int(p) = 1 >= 1, keeping t_other persistently enabled.
    //         t_other MUST preserve h(t_other) = 2 and fire at t=5.
    auto build_conflict_net = [](int initial_tokens) {
        petri::Net net;
        const PlaceId p = net.add_place("p", 2);
        const PlaceId done = net.add_place("done", 2);
        net.set_initial_marking(p, initial_tokens);
        const TransitionId t_self = net.add_transition("t_self", petri::TimeInterval(2, 2), 0, kControlCore);
        const TransitionId t_other = net.add_transition("t_other", petri::TimeInterval(5, 5), 0, kControlCore);
        net.set_pre_arc(p, t_self, 1);
        net.set_post_arc(t_self, p, 1);
        net.set_pre_arc(p, t_other, 1);
        net.set_post_arc(t_other, done, 1);
        return std::tuple{net, p, done, t_self, t_other};
    };

    {
        const auto [net, p, done, t_self, t_other] = build_conflict_net(1);
        EXPECT_FALSE(net.is_persistently_enabled(net.initial_marking(), t_self, t_other));
        EXPECT_FALSE(net.is_persistently_enabled(net.initial_marking(), t_self, t_self));

        engine::StateClassExplorer explorer(net);
        const engine::StateClass s0 = explorer.compute_initial_class();
        const engine::StateClass e0 = explorer.time_elapse(s0);
        engine::StateClass s1;
        ASSERT_TRUE(explorer.fire(e0, t_self.index(), s1));

        // Newly enabled: both t_self and t_other reset to 0.
        const std::size_t idx_other = static_cast<std::size_t>(s1.exec_index(t_other.index()));
        EXPECT_EQ(s1.zone.get_constraint(0, idx_other), 0);
        EXPECT_EQ(s1.zone.get_constraint(idx_other, 0), 0);

        // Full reachability: done is NEVER reached because t_self resets t_other every 2 ticks.
        explorer.build(64);
        for (engine::SCVertex v = 0; v < explorer.graph().num_vertices(); ++v)
        {
            EXPECT_EQ(explorer.graph().discrete(v).marking[done.index()], 0);
        }
    }

    {
        const auto [net, p, done, t_self, t_other] = build_conflict_net(2);
        EXPECT_TRUE(net.is_persistently_enabled(net.initial_marking(), t_self, t_other));

        engine::StateClassExplorer explorer(net);
        const engine::StateClass s0 = explorer.compute_initial_class();
        const engine::StateClass e0 = explorer.time_elapse(s0);
        engine::StateClass s1;
        ASSERT_TRUE(explorer.fire(e0, t_self.index(), s1));

        // Persistently enabled: t_other preserves h(t_other) == 2 while t_self resets to 0.
        const std::size_t idx_self = static_cast<std::size_t>(s1.exec_index(t_self.index()));
        const std::size_t idx_other = static_cast<std::size_t>(s1.exec_index(t_other.index()));
        EXPECT_EQ(s1.zone.get_constraint(0, idx_self), 0);
        EXPECT_EQ(s1.zone.get_constraint(idx_self, 0), 0);
        EXPECT_EQ(s1.zone.get_constraint(0, idx_other), -2);
        EXPECT_EQ(s1.zone.get_constraint(idx_other, 0), 2);

        // Full reachability: done IS reached once t_other accumulates 5 ticks.
        explorer.build(64);
        bool reached_done = false;
        for (engine::SCVertex v = 0; v < explorer.graph().num_vertices(); ++v)
        {
            if (explorer.graph().discrete(v).marking[done.index()] > 0)
            {
                reached_done = true;
                break;
            }
        }
        EXPECT_TRUE(reached_done);
    }
}

TEST(NextStateSemanticsTest, SaturationClampsAndRecordsNonSaturatingOverflows)
{
    auto make_prod = [](bool saturate) {
        petri::Net net;
        const PlaceId src = net.add_place("src", 2);
        const PlaceId dst = net.add_place("dst", 1, saturate);
        const TransitionId t = net.add_transition("t", petri::TimeInterval(0, 0));
        net.set_pre_arc(src, t, 1);
        net.set_post_arc(t, dst, 1);
        net.set_initial_marking(src, 2);
        net.set_initial_marking(dst, 1);
        return net;
    };

    {
        const petri::Net net = make_prod(/*saturate=*/false);
        std::vector<PlaceId> overflows;
        const petri::Marking next = net.fire(net.initial_marking(), TransitionId{0}, &overflows);
        EXPECT_EQ(next[0], 1);
        EXPECT_EQ(next[1], 1);
        EXPECT_EQ(overflows, (std::vector<PlaceId>{PlaceId{1}}));
    }
    {
        const petri::Net net = make_prod(/*saturate=*/true);
        std::vector<PlaceId> overflows;
        const petri::Marking next = net.fire(net.initial_marking(), TransitionId{0}, &overflows);
        EXPECT_EQ(next[0], 1);
        EXPECT_EQ(next[1], 1);
        EXPECT_TRUE(overflows.empty());
    }
}

TEST(NextStateSemanticsTest, PriorityParallelismTieModesAndCoreLockLaw)
{
    // Real-core parallelism = 1 enumerates ties; parallelism = 2 runs both concurrently.
    petri::Net tie_net;
    const PlaceId a_in = tie_net.add_place("a_in", 1);
    const PlaceId b_in = tie_net.add_place("b_in", 1);
    const PlaceId c_in = tie_net.add_place("c_in", 1);
    tie_net.set_initial_marking(a_in, 1);
    tie_net.set_initial_marking(b_in, 1);
    tie_net.set_initial_marking(c_in, 1);
    const TransitionId ta = tie_net.add_transition("ta", petri::TimeInterval(2, 2), 5, 0, true);
    const TransitionId tb = tie_net.add_transition("tb", petri::TimeInterval(2, 2), 5, 0, true);
    const TransitionId tc = tie_net.add_transition("tc", petri::TimeInterval(2, 2), 5, 0, true);
    tie_net.set_pre_arc(a_in, ta, 1);
    tie_net.set_pre_arc(b_in, tb, 1);
    tie_net.set_pre_arc(c_in, tc, 1);
    tie_net.set_core_parallelism(0, 1);

    engine::StateClassExplorer cap1(tie_net);
    const auto initials1 = cap1.compute_initial_classes();
    ASSERT_EQ(initials1.size(), 3u);
    EXPECT_THROW(static_cast<void>(cap1.compute_initial_class()), std::runtime_error);

    // Multi-core FIFO tie stickiness keeps already-running pair {ta, tb} ahead of waiting tc.
    tie_net.set_core_parallelism(0, 2);
    engine::StateClass st;
    st.marking = {1, 1, 1};
    const engine::TransitionSet running = {ta.index(), tb.index()};
    engine::DefaultPtpnRule fifo_rule;
    fifo_rule.set_tie_mode(petri::TieMode::Fifo);
    const auto fifo_branches =
        engine::priority_branches({ta.index(), tb.index(), tc.index()}, tie_net, fifo_rule, {tie_net, &st, &running});
    ASSERT_EQ(fifo_branches.size(), 1u);
    EXPECT_EQ(fifo_branches[0], (engine::TransitionSet{ta.index(), tb.index()}));

    // Arbitrary tie mode enumerates all C(3, 2) = 3 subsets.
    engine::DefaultPtpnRule arb_rule;
    arb_rule.set_tie_mode(petri::TieMode::Arbitrary);
    const auto arb_branches =
        engine::priority_branches({ta.index(), tb.index(), tc.index()}, tie_net, arb_rule, {tie_net, &st, &running});
    EXPECT_EQ(arb_branches.size(), 3u);

    // Non-suspendable Core-Lock Law (T_NS): running non-preemptible L blocks higher-priority H,
    // whereas simultaneously released ready T_NS L cannot preempt higher-priority H.
    tdg::Graph core_lock;
    core_lock.platform.num_cpus = 1;
    core_lock.policy = tdg::SchedulePolicy::Fixed;
    core_lock.start_bindings = {{"L", 1}};
    core_lock.periodic_bindings.push_back(ptpn_test::make_periodic("H", 50, /*offset=*/2));
    core_lock.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(5, 5)}, 10, {}, /*preemptible=*/false));
    core_lock.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 10));

    const auto wf = ptpn_test::run_workflow(core_lock);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L")->wcrt.value, 5);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "H")->wcrt.value, 5);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "H")->worst_blocking.value, 3);
}

TEST(NextStateSemanticsTest, FifoTieMixedZoneAdmissionStatusAndMonotonicity)
{
    // Three equal-priority tasks T1, T2, T3 on Core 0 (cap=1) plus a control trigger `trig`
    // that fires while T1/T2 stay persistently enabled. Verify all 3 AdmissionStatus values
    // and strict monotonicity of 4-bucket TieMode::Fifo cutoff branching under zone inclusion.
    petri::Net net;
    const PlaceId p1 = net.add_place("p1", 1);
    const PlaceId p1_mid = net.add_place("p1_mid", 1);
    const PlaceId p2 = net.add_place("p2", 1);
    const PlaceId p3 = net.add_place("p3", 1);
    const PlaceId ptrig = net.add_place("ptrig", 1);
    net.set_initial_marking(p1, 1);
    net.set_initial_marking(p2, 1);
    net.set_initial_marking(p3, 1);
    net.set_initial_marking(ptrig, 1);

    const TransitionId t1 = net.add_transition("t1", petri::TimeInterval(4, 4), 5, 0, true);
    const TransitionId t2 = net.add_transition("t2", petri::TimeInterval(4, 4), 5, 0, true);
    const TransitionId t3 = net.add_transition("t3", petri::TimeInterval(4, 4), 5, 0, true);
    const TransitionId trig = net.add_transition("trig", petri::TimeInterval(0, 2), 0, kControlCore, false);
    net.set_pre_arc(p1, t1, 1);
    net.set_pre_arc(p2, t2, 1);
    net.set_pre_arc(p3, t3, 1);
    net.set_pre_arc(ptrig, trig, 1);
    net.set_core_parallelism(0, 1);

    auto make_probe = [](std::string name, PlaceId entry, TransitionId tr, std::vector<PlaceId> admitted = {}) {
        engine::JobClockProbe probe;
        probe.name = std::move(name);
        probe.core = 0;
        probe.entry_place = entry;
        probe.entry_places = {entry};
        probe.admitted_places = std::move(admitted);
        probe.in_flight_places = {entry};
        probe.probe_transitions = {tr};
        probe.exec_transitions = {tr};
        return probe;
    };
    const std::vector<engine::JobClockProbe> probes = {
        make_probe("T1", p1, t1, {p1_mid}),
        make_probe("T2", p2, t2),
        make_probe("T3", p3, t3),
    };

    auto build_source = [&](std::pair<int, int> h1, std::pair<int, int> h2, std::pair<int, int> h3) {
        engine::StateClass src;
        src.marking = {1, 0, 1, 1, 1};
        src.clock_vars = {
            {engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK},
            {engine::ClockKind::Execution, t1.index(), engine::NO_TASK},
            {engine::ClockKind::Execution, t2.index(), engine::NO_TASK},
            {engine::ClockKind::Execution, t3.index(), engine::NO_TASK},
        };
        src.exec_clock_of_transition.assign(net.num_transitions(), -1);
        src.exec_clock_of_transition[t1.index()] = 1;
        src.exec_clock_of_transition[t2.index()] = 2;
        src.exec_clock_of_transition[t3.index()] = 3;
        src.zone = engine::DBM(4);
        src.zone.set_constraint(0, 1, -h1.first);
        src.zone.set_constraint(1, 0, h1.second);
        src.zone.set_constraint(0, 2, -h2.first);
        src.zone.set_constraint(2, 0, h2.second);
        src.zone.set_constraint(0, 3, -h3.first);
        src.zone.set_constraint(3, 0, h3.second);
        EXPECT_TRUE(src.zone.minimize_and_check());
        return src;
    };

    engine::StateClass post;
    post.marking = {1, 0, 1, 1, 0};

    engine::DefaultPtpnRule rule;
    rule.set_tie_mode(petri::TieMode::Fifo);
    const engine::TransitionSet enabled = {t1.index(), t2.index(), t3.index()};
    const engine::TransitionSet none_running;

    // 1. Direct AdmissionStatus classification: DefinitelyAdmitted (h1 in [1,2]),
    //    PossiblyAdmitted (h2 in [0,2]), NotAdmitted (h3 in [0,0]).
    const engine::StateClass src_mixed = build_source({1, 2}, {0, 2}, {0, 0});
    const engine::PolicyContext ctx_mixed{net, &post, &none_running, probes, &src_mixed, trig.index()};
    EXPECT_EQ(rule.job_admission_status(ctx_mixed, t1.index()), engine::AdmissionStatus::DefinitelyAdmitted);
    EXPECT_EQ(rule.job_admission_status(ctx_mixed, t2.index()), engine::AdmissionStatus::PossiblyAdmitted);
    EXPECT_EQ(rule.job_admission_status(ctx_mixed, t3.index()), engine::AdmissionStatus::NotAdmitted);

    // Token in admitted_places always yields DefinitelyAdmitted even without source_state.
    engine::StateClass post_admitted = post;
    post_admitted.marking[p1_mid.index()] = 1;
    const engine::PolicyContext ctx_admitted{net, &post_admitted, &none_running, probes, nullptr, engine::NO_TRANSITION};
    EXPECT_EQ(rule.job_admission_status(ctx_admitted, t1.index()), engine::AdmissionStatus::DefinitelyAdmitted);

    // 2. 4-bucket cutoff branching & monotonicity under zone inclusion (Z_sub <= Z_mixed):
    //    With T1 DefinitelyAdmitted, T2 PossiblyAdmitted, T3 NotAdmitted (cap=1):
    //    - Concrete sub-zone (h1=1, h2=0, h3=0) -> {{t1}}
    //    - Concrete sub-zone (h1=1, h2=2, h3=0) -> {{t1}, {t2}}
    //    - Mixed superset zone (h1 in [1,2], h2 in [0,2], h3=0) -> {{t1}, {t2}} (excludes t3, covers both sub-zones!)
    const engine::StateClass src_sub_zero = build_source({1, 1}, {0, 0}, {0, 0});
    const engine::StateClass src_sub_pos = build_source({1, 1}, {2, 2}, {0, 0});
    ASSERT_TRUE(src_sub_zero.zone.included_in(src_mixed.zone));
    ASSERT_TRUE(src_sub_pos.zone.included_in(src_mixed.zone));

    const auto b_mixed = engine::priority_branches(enabled, net, rule, ctx_mixed);
    const auto b_sub_zero = engine::priority_branches(
        enabled, net, rule, {net, &post, &none_running, probes, &src_sub_zero, trig.index()});
    const auto b_sub_pos = engine::priority_branches(
        enabled, net, rule, {net, &post, &none_running, probes, &src_sub_pos, trig.index()});

    EXPECT_EQ(b_sub_zero, (std::vector<engine::TransitionSet>{{t1.index()}}));
    EXPECT_EQ(b_sub_pos, (std::vector<engine::TransitionSet>{{t1.index()}, {t2.index()}}));
    EXPECT_EQ(b_mixed, (std::vector<engine::TransitionSet>{{t1.index()}, {t2.index()}}));
    for (const auto &br : b_sub_zero)
    {
        EXPECT_NE(std::find(b_mixed.begin(), b_mixed.end(), br), b_mixed.end());
    }
    for (const auto &br : b_sub_pos)
    {
        EXPECT_NE(std::find(b_mixed.begin(), b_mixed.end(), br), b_mixed.end());
    }
}

TEST(FiringSemanticsTest, OpenIntervalNetFailsClosedWithUnsupportedClassError)
{
    petri::Net net;
    const PlaceId p = net.add_place("p", 1);
    net.set_initial_marking(p, 1);
    const TransitionId t = net.add_transition("t_open", petri::TimeInterval(1, 5, /*left_open=*/true, false), 1, 0);
    net.set_pre_arc(p, t, 1);
    net.set_core_parallelism(0, 1);
    ASSERT_TRUE(net.has_open_intervals());

    Diagnostics diags;
    const auto res = verify::run_net_workflow(net, nullptr, {}, &diags);
    EXPECT_FALSE(res.ok());
    EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-UNS-001", "net:open_interval"));
}

// ============================================================================
// 3. Clock Valuation & Assignment Semantics (Freeze/Resume, Restart, Suspension, Recovery)
// ============================================================================

TEST(ClockAssignmentTest, ResumeFreezesExecutionAndRunsSuspensionClock)
{
    petri::Net net;
    const PlaceId low_in = net.add_place("low_in", 1);
    const PlaceId high_in = net.add_place("high_in", 1);
    const PlaceId low_done = net.add_place("low_done", 1);
    const PlaceId high_done = net.add_place("high_done", 1);
    net.set_initial_marking(low_in, 1);
    net.set_initial_marking(high_in, 1);

    const TransitionId low = net.add_transition("low", petri::TimeInterval(4, 8), 1, 0, /*suspendable=*/true);
    const TransitionId high = net.add_transition("high", petri::TimeInterval(3, 3), 9, 0, false);
    net.set_pre_arc(low_in, low, 1);
    net.set_post_arc(low, low_done, 1);
    net.set_pre_arc(high_in, high, 1);
    net.set_post_arc(high, high_done, 1);
    net.set_core_parallelism(0, 1);

    engine::StateClassExplorer explorer(net);
    explorer.set_suspension_clock_projection(false);

    const engine::StateClass s0 = explorer.compute_initial_class();
    ASSERT_EQ(s0.priority_enabled, (engine::TransitionSet{high.index()}));
    ASSERT_EQ(s0.suspended, (engine::TransitionSet{low.index()}));
    ASSERT_TRUE(s0.has_exec_clock(low.index()));
    ASSERT_TRUE(s0.has_susp_clock(low.index()));
    ASSERT_TRUE(s0.has_exec_clock(high.index()));

    // Initial class pins every clock to 0.
    for (std::size_t c = 1; c < s0.clock_vars.size(); ++c)
    {
        EXPECT_EQ(s0.zone.get_constraint(0, c), 0);
        EXPECT_EQ(s0.zone.get_constraint(c, 0), 0);
    }

    // Time elapse advances high_exec and low_susp to 3 while freezing low_exec at 0.
    const engine::StateClass e0 = explorer.time_elapse(s0);
    const std::size_t le = static_cast<std::size_t>(e0.exec_index(low.index()));
    const std::size_t ls = static_cast<std::size_t>(e0.susp_index(low.index()));
    const std::size_t he = static_cast<std::size_t>(e0.exec_index(high.index()));
    EXPECT_EQ(e0.zone.get_constraint(le, 0), 0);
    EXPECT_EQ(e0.zone.get_constraint(he, 0), 3);
    EXPECT_EQ(e0.zone.get_constraint(ls, 0), 3);

    // Firing high resumes low, dropping low's suspension clock while keeping its execution clock.
    engine::StateClass s1;
    ASSERT_TRUE(explorer.fire(e0, high.index(), s1));
    EXPECT_EQ(s1.priority_enabled, (engine::TransitionSet{low.index()}));
    EXPECT_TRUE(s1.suspended.empty());
    EXPECT_TRUE(s1.has_exec_clock(low.index()));
    EXPECT_FALSE(s1.has_susp_clock(low.index()));
}

TEST(ClockAssignmentTest, ResumeVsRestartPreemptionClockAssignment)
{
    auto build_case = [](tdg::SchedulePolicy policy) {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = policy;
        g.start_bindings = {{"L", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 100, /*offset=*/2));
        g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(5, 5)}, 20, {}, true));
        g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 20));
        return g;
    };

    // Resume: L does 2 ticks [0,2], freezes during H [2,4], finishes remaining 3 ticks [4,7] -> WCRT = 7.
    const auto resume_wf = ptpn_test::run_workflow(build_case(tdg::SchedulePolicy::FixedResume));
    ASSERT_TRUE(resume_wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*resume_wf.report, "L")->wcrt.value, 7);

    // Restart: L does 2 ticks [0,2], resets h_L := 0 on preemption by H [2,4], restarts full 5 ticks [4,9] -> WCRT = 9.
    const auto restart_wf = ptpn_test::run_workflow(build_case(tdg::SchedulePolicy::FixedRestart));
    ASSERT_TRUE(restart_wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*restart_wf.report, "L")->wcrt.value, 9);
}

TEST(ClockAssignmentTest, RecoveryCostTransitionDelaysResumptionAndCausesBoundaryPreemption)
{
    // L@0 [8,8], H1@2 [2,2], H2@11 [2,2] on Core 0.
    // delta=0: L finishes at t=10 before H2 arrives -> WCRT = 10.
    // delta=2: L pays 2 ticks recovery after H1 (resumes at t=6 with 6 ticks left -> would finish at t=12),
    //          so H2 preempts L again at t=11 and triggers a 2nd recovery -> WCRT = 16!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H1", 100, /*offset=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H2", 100, /*offset=*/11));
    g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(8, 8)}, 30, {}, true));
    g.add_task(ptpn_test::make_task("H1", 0, 2, {ptpn_test::seg(2, 2)}, 30, {}, true));
    g.add_task(ptpn_test::make_task("H2", 0, 3, {ptpn_test::seg(2, 2)}, 30, {}, true));

    verify::AnalysisOptions opts0;
    opts0.recovery_cost = 0;
    const auto wf0 = ptpn_test::run_workflow(g, opts0);
    ASSERT_TRUE(wf0.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf0.report, "L")->wcrt.value, 10);

    verify::AnalysisOptions opts2;
    opts2.recovery_cost = 2;
    const auto wf2 = ptpn_test::run_workflow(g, opts2);
    ASSERT_TRUE(wf2.report.has_value());
    const auto *l2 = ptpn_test::find_task(*wf2.report, "L");
    ASSERT_NE(l2, nullptr);
    EXPECT_EQ(l2->wcrt.value, 16);
    EXPECT_EQ(l2->wcrt_decomposition.recovery_firings, 2);
    EXPECT_NEAR(l2->wcrt_decomposition.recovery_time, 4.0, 1e-6);
    EXPECT_NEAR(l2->wcrt_decomposition.identity_residual, 0.0, 1e-6);
}

TEST(ClockAssignmentTest, MixedZoneCrpdRecoverySplitsZeroAndPositiveProgress)
{
    // Direct firing-level check: L [4,4] (core 0, prio 1, suspendable, recovery delta=2) starts at t=0;
    // control trigger `trig` [0,1] releases H [2,2] (core 0, prio 10).
    // When `trig` fires in mixed zone h_L in [0, 1], `fire_all` MUST split into:
    //   1) zero-progress branch: h_L == 0 and L NOT in `recovery_pending` (no false CRPD),
    //   2) positive-progress branch: L IN `recovery_pending` (no lost CRPD).
    {
        petri::Net net;
        const PlaceId pl = net.add_place("pl", 1);
        const PlaceId ptrig = net.add_place("ptrig", 1);
        const PlaceId ph = net.add_place("ph", 1);
        net.set_initial_marking(pl, 1);
        net.set_initial_marking(ptrig, 1);

        const TransitionId tl = net.add_transition("tl", petri::TimeInterval(4, 4), 1, 0, true);
        const TransitionId trig = net.add_transition("trig", petri::TimeInterval(0, 1), 0, kControlCore, false);
        const TransitionId th = net.add_transition("th", petri::TimeInterval(2, 2), 10, 0, false);
        (void)net.add_recovery_transition("tl_recover", tl.index(), 2, 1, 0);
        net.set_pre_arc(pl, tl, 1);
        net.set_pre_arc(ptrig, trig, 1);
        net.set_post_arc(trig, ph, 1);
        net.set_pre_arc(ph, th, 1);
        net.set_core_parallelism(0, 1);

        engine::StateClassExplorer explorer(net);
        const engine::StateClass s0 = explorer.compute_initial_class();
        const engine::StateClass e0 = explorer.time_elapse(s0);
        const auto succs = explorer.fire_all(e0, trig.index());
        ASSERT_EQ(succs.size(), 2u);

        bool saw_zero_progress = false;
        bool saw_positive_progress = false;
        for (const engine::StateClass &sc : succs)
        {
            const std::size_t l_idx = static_cast<std::size_t>(sc.exec_index(tl.index()));
            if (sc.recovery_pending.empty())
            {
                saw_zero_progress = true;
                EXPECT_EQ(sc.zone.get_constraint(0, l_idx), 0);
                EXPECT_EQ(sc.zone.get_constraint(l_idx, 0), 0);
            }
            else
            {
                saw_positive_progress = true;
                EXPECT_EQ(sc.recovery_pending, (engine::TransitionSet{tl.index()}));
                EXPECT_EQ(sc.zone.get_constraint(l_idx, 0), 1);
            }
        }
        EXPECT_TRUE(saw_zero_progress);
        EXPECT_TRUE(saw_positive_progress);
    }

    // End-to-end TDG verification: H released at [0, 1] via delayed edge from Trig [0, 0].
    //   - At t=0: L has 0 progress -> no recovery -> BCRT(L) = 2 + 4 = 6.
    //   - At t=1: L has 1 tick progress -> pays recovery 2 -> WCRT(L) = 1 + 2 + 2 + 3 = 8.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"L", 1}, {"Trig", 1}};
        g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(4, 4)}, 20, {}, true));
        g.add_task(ptpn_test::make_task("Trig", 1, 5, {ptpn_test::seg(0, 0)}, 20));
        g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 20));
        g.edges.push_back(ptpn_test::make_edge("Trig", "H", tdg::EdgeKind::Precedence, 0, 1));

        verify::AnalysisOptions opts;
        opts.recovery_cost = 2;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        const auto *l = ptpn_test::find_task(*wf.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->bcrt.value, 6);
        EXPECT_EQ(l->wcrt.value, 8);
    }
}

TEST(ClockAssignmentTest, EvictedNonSuspendableTransitionResetsClock)
{
    // A non-suspendable (T_NS) control-core transition `t_ns` [5, 5] (prio 1) runs for 2 ticks
    // alongside `t_trig` [2, 2] (prio 1) on kControlCore. When `t_trig` fires and enables
    // higher-priority `t_hi` [1, 1] (prio 10) on kControlCore, `t_ns` is evicted from
    // `priority_enabled` and MUST reset its execution clock h(t_ns) := 0 (never freeze at 2).
    petri::Net net;
    const PlaceId p_ns = net.add_place("p_ns", 1);
    const PlaceId p_trig = net.add_place("p_trig", 1);
    const PlaceId p_hi = net.add_place("p_hi", 1);
    net.set_initial_marking(p_ns, 1);
    net.set_initial_marking(p_trig, 1);

    const TransitionId t_ns = net.add_transition("t_ns", petri::TimeInterval(5, 5), 1, kControlCore, /*suspendable=*/false);
    const TransitionId t_trig = net.add_transition("t_trig", petri::TimeInterval(2, 2), 1, kControlCore, false);
    const TransitionId t_hi = net.add_transition("t_hi", petri::TimeInterval(1, 1), 10, kControlCore, false);
    net.set_pre_arc(p_ns, t_ns, 1);
    net.set_pre_arc(p_trig, t_trig, 1);
    net.set_post_arc(t_trig, p_hi, 1);
    net.set_pre_arc(p_hi, t_hi, 1);

    engine::StateClassExplorer explorer(net);
    const engine::StateClass s0 = explorer.compute_initial_class();
    const engine::StateClass e0 = explorer.time_elapse(s0);
    ASSERT_TRUE(explorer.is_firable(e0, t_trig.index()));

    engine::StateClass s1;
    ASSERT_TRUE(explorer.fire(e0, t_trig.index(), s1));
    EXPECT_EQ(s1.priority_enabled, (engine::TransitionSet{t_hi.index()}));
    EXPECT_FALSE(engine::contains(s1.suspended, t_ns.index()));
    // If `t_ns` has an execution clock slot, it must be pinned at 0 (not frozen at 2);
    // and once `t_hi` finishes at t=3, `t_ns` resumes with clock 0 (takes full 5 ticks to finish).
    if (s1.has_exec_clock(t_ns.index()))
    {
        const std::size_t idx = static_cast<std::size_t>(s1.exec_index(t_ns.index()));
        EXPECT_EQ(s1.zone.get_constraint(0, idx), 0);
        EXPECT_EQ(s1.zone.get_constraint(idx, 0), 0);
    }

    const engine::StateClass e1 = explorer.time_elapse(s1);
    engine::StateClass s2;
    ASSERT_TRUE(explorer.fire(e1, t_hi.index(), s2));
    ASSERT_TRUE(s2.has_exec_clock(t_ns.index()));
    const std::size_t ns_idx = static_cast<std::size_t>(s2.exec_index(t_ns.index()));
    EXPECT_EQ(s2.zone.get_constraint(0, ns_idx), 0);
    EXPECT_EQ(s2.zone.get_constraint(ns_idx, 0), 0);
}

TEST(ClockAssignmentTest, ZoneGraphAddCompactVertexCanonicalizesNonCanonicalDbm)
{
    engine::StateClass sc;
    sc.id = 0;
    sc.marking = {1};
    sc.clock_vars = {
        {engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK},
        {engine::ClockKind::Execution, 0, engine::NO_TASK},
        {engine::ClockKind::Execution, 1, engine::NO_TASK},
    };
    sc.exec_clock_of_transition = {1, 2};

    // Build a consistent, NON-canonical DBM: x1 <= 10 (loose), x1 - x2 <= 2, x2 <= 3 => canonical x1 <= 5.
    engine::DBM non_canonical(3);
    non_canonical.set_constraint(1, 0, 10);
    non_canonical.set_constraint(1, 2, 2);
    non_canonical.set_constraint(2, 0, 3);
    non_canonical.freeze_clock(2);
    ASSERT_FALSE(non_canonical.is_canonical());

    engine::ZoneGraph zg;
    const std::uint32_t lid = zg.layouts().intern(sc);
    const engine::SCVertex v = zg.add_compact_vertex(0, lid, non_canonical);

    const engine::StateClass reconstructed = zg.vertex(v);
    EXPECT_TRUE(reconstructed.zone.is_canonical());
    EXPECT_FALSE(reconstructed.zone.is_empty());
    EXPECT_EQ(reconstructed.zone.get_constraint(1, 0), 5);
    EXPECT_EQ(reconstructed.zone.frozen_clocks(), (std::vector<std::size_t>{2}));

    engine::DBM check = reconstructed.zone;
    ASSERT_TRUE(check.minimize_and_check());
    EXPECT_EQ(check.raw_matrix(), reconstructed.zone.raw_matrix());
}

TEST(ClockAssignmentTest, StateClassGraphInvariantsAndDeterminism)
{
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A", 1}, {"F", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("A", 20));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("F", 20));
    g.add_task(ptpn_test::make_task("A", 0, 99, {ptpn_test::seg(1, 2)}, 20));
    g.add_task(ptpn_test::make_task("B", 1, 98, {ptpn_test::seg(2, 3)}, 20));
    g.add_task(ptpn_test::make_task("F", 1, 96, {ptpn_test::seg(4, 10)}, 20));
    g.edges.push_back(ptpn_test::make_edge("A", "B", tdg::EdgeKind::Precedence, 1, 1));

    const auto sys = lower::lower_tdg(g);
    auto exp1 = ptpn_test::make_explorer(sys);
    auto exp2 = ptpn_test::make_explorer(sys);
    exp1.build(2000);
    exp2.build(2000);

    EXPECT_EQ(exp1.statistics().total_states, exp2.statistics().total_states);
    EXPECT_EQ(exp1.statistics().total_transitions, exp2.statistics().total_transitions);

    const auto &scg = exp1.graph();
    for (engine::SCVertex v = 0; v < scg.num_vertices(); ++v)
    {
        const engine::StateClass sc = scg.vertex(v);
        EXPECT_TRUE(std::includes(sc.struct_enabled.begin(), sc.struct_enabled.end(), sc.priority_enabled.begin(),
                                  sc.priority_enabled.end()));
        EXPECT_TRUE(
            std::includes(sc.struct_enabled.begin(), sc.struct_enabled.end(), sc.suspended.begin(), sc.suspended.end()));
        for (std::size_t t : sc.priority_enabled)
        {
            EXPECT_FALSE(engine::contains(sc.suspended, t));
        }
        EXPECT_EQ(sc.clock_vars.size(), sc.zone.size());
        EXPECT_FALSE(sc.zone.is_empty());
        engine::DBM check = sc.zone;
        ASSERT_TRUE(check.minimize_and_check());
        EXPECT_EQ(check.raw_matrix(), sc.zone.raw_matrix());

        for (const auto &rec : scg.out_edges(v))
        {
            EXPECT_TRUE(engine::contains(sc.priority_enabled, static_cast<std::size_t>(rec.weight.transition_id)));
            EXPECT_LE(rec.weight.dwell_min, rec.weight.dwell_max);
        }
    }
}

} // namespace
