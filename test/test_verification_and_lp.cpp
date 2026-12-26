// ============================================================================
// File: test/test_verification_and_lp.cpp
// Role: Formal unit & regression tests for Path-LP verification, periodic
//       starvation replay (task + chain), continuous suspension verification
//       with R-ANA-006 diagnostics, DBM-spurious cycle & certified deadlock /
//       channel overflow consistency (#76), raw-DBM unreachable chain,
//       Precedence causal handoff, multi-segment lock hold duration, and
//       multi-slot allocation invariants (#77).
// ============================================================================

#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "common/diagnostics.h"
#include "engine/explorer.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "test_helpers.h"
#include "verify/allocation.h"
#include "verify/metrics.h"
#include "verify/path_witness_lp.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

TEST(VerificationAndLpTest, JitterCancelExactPolyhedralPathLpVsRawDbmOverapprox)
{
    // Classic non-DBM linear invariant (hw_jitter_cancel):
    // H1@1+[0,2] [2,2] (prio 99), H2@6 [3,3] (prio 98), L@0 [6,6] (prio 96, deadline 11).
    // Exact polyhedral WCRT(L) == BCRT(L) == 11 (meets deadline 11), while raw DBM loses d0 + d2 == 4.
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H1", 20, /*offset=*/1, /*jitter=*/2));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H2", 20, /*offset=*/6, /*jitter=*/0));
    g.add_task(ptpn_test::make_task("H1", 0, 99, {ptpn_test::seg(2, 2)}, 20));
    g.add_task(ptpn_test::make_task("H2", 0, 98, {ptpn_test::seg(3, 3)}, 20));
    g.add_task(ptpn_test::make_task("L", 0, 96, {ptpn_test::seg(6, 6)}, /*deadline=*/11));

    const auto exact_wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(exact_wf.report.has_value());
    const auto *l_exact = ptpn_test::find_task(*exact_wf.report, "L");
    ASSERT_NE(l_exact, nullptr);
    EXPECT_TRUE(l_exact->wcrt_exact);
    EXPECT_EQ(l_exact->bcrt.value, 11);
    EXPECT_EQ(l_exact->wcrt.value, 11);
    EXPECT_EQ(l_exact->wcrt_lb.value, 11);
    EXPECT_EQ(l_exact->verdict, verify::DeadlineVerdict::Meets);

    verify::AnalysisOptions dbm_only;
    dbm_only.completion_observation = false;
    const auto dbm_wf = ptpn_test::run_workflow(g, dbm_only);
    ASSERT_TRUE(dbm_wf.report.has_value());
    const auto *l_dbm = ptpn_test::find_task(*dbm_wf.report, "L");
    ASSERT_NE(l_dbm, nullptr);
    EXPECT_FALSE(l_dbm->wcrt_exact);
    EXPECT_EQ(l_dbm->verdict, verify::DeadlineVerdict::Unknown);
}

TEST(VerificationAndLpTest, PathTimingLpHonorsIntermediateMarkingClockReset)
{
    // Shared place p has 1 token; t_self [2,2] (Pre=1, Post=1) and t_other [5,5] (Pre=1, Post=done).
    // Firing sequence [t_self, t_self, t_other] is INFEASIBLE because each firing of t_self
    // empties p in M_int and resets t_other's clock to 0, so t_other can NEVER reach 5 before t_self fires at 2!
    petri::Net net;
    const PlaceId p = net.add_place("p", 2);
    const PlaceId done = net.add_place("done", 1);
    net.set_initial_marking(p, 1);
    const TransitionId t_self = net.add_transition("t_self", petri::TimeInterval(2, 2), 0, kControlCore);
    const TransitionId t_other = net.add_transition("t_other", petri::TimeInterval(5, 5), 0, kControlCore);
    net.set_pre_arc(p, t_self, 1);
    net.set_post_arc(t_self, p, 1);
    net.set_pre_arc(p, t_other, 1);
    net.set_post_arc(t_other, done, 1);

    const auto lp_single = verify::verify_path_timing_lp(net, {t_self.index(), t_self.index(), t_other.index()});
    EXPECT_FALSE(lp_single.feasible);

    // With 2 tokens in p, M_int(p) == 1 keeps t_other persistent -> [t_self, t_self, t_other] fires at exact t=5!
    net.set_initial_marking(p, 2);
    const auto lp_multi = verify::verify_path_timing_lp(net, {t_self.index(), t_self.index(), t_other.index()});
    ASSERT_TRUE(lp_multi.feasible);
    EXPECT_NEAR(lp_multi.min_response, 5.0, 1e-6);
    EXPECT_NEAR(lp_multi.max_response, 5.0, 1e-6);
}

TEST(VerificationAndLpTest, PeriodicStarvationCertifiesAndReplaysAcrossThreeUnrolls)
{
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"H", 1}, {"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 2));
    g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 2));
    g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(1, 1)}, 5));
    g.add_task(ptpn_test::make_task("M", 1, 5, {ptpn_test::seg(1, 1)}));
    g.edges.push_back(ptpn_test::make_edge("L", "M"));
    g.chains.push_back(tdg::EndToEndChain{"c_lm", {"L", "M"}, 10, true, tdg::ChainSemantics::Precedence});

    verify::AnalysisOptions opts;
    opts.build_scg_graph = true;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_TRUE(wf.graph.has_value());

    const auto *l = ptpn_test::find_task(*wf.report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->non_completion_certified);
    EXPECT_TRUE(l->wcrt.infinite);
    EXPECT_EQ(l->verdict, verify::DeadlineVerdict::Misses);
    ASSERT_TRUE(l->non_completion_certificate.has_value());
    const auto &cert = *l->non_completion_certificate;
    EXPECT_NEAR(cert.cycle_duration, 2.0, 1e-6);

    auto collect_steps = [&](std::size_t &cur, const std::vector<verify::NonCompletionStep> &raw,
                             std::vector<verify::ScgPathStep> &steps_out, std::vector<double> &durs_out) {
        for (const auto &st : raw)
        {
            bool found = false;
            for (const auto &edge : wf.graph->out_edges(static_cast<engine::SCVertex>(cur)))
            {
                if (static_cast<std::size_t>(edge.weight.transition_id) == st.transition_id)
                {
                    const std::size_t next = wf.graph->compact_vertex(edge.target).id;
                    steps_out.push_back({cur, next, st.transition_id});
                    durs_out.push_back(st.delay);
                    cur = next;
                    found = true;
                    break;
                }
            }
            ASSERT_TRUE(found);
        }
    };
    std::size_t cur = cert.initial_state;
    std::vector<verify::ScgPathStep> pre_steps, cyc_steps;
    std::vector<double> pre_durs, cyc_durs;
    collect_steps(cur, cert.prefix, pre_steps, pre_durs);
    collect_steps(cur, cert.cycle, cyc_steps, cyc_durs);
    EXPECT_TRUE(verify::verify_periodic_cycle_replay(wf.system.net, *wf.graph, &wf.system.trace, cert.initial_state,
                                                     pre_steps, pre_durs, cyc_steps, cyc_durs, 3));

    // Also verify end-to-end chain `c_lm` (L -> M) genuinely certifies starvation and replays across 3 unrolls!
    const auto *c_lm = ptpn_test::find_chain(*wf.report, "c_lm");
    ASSERT_NE(c_lm, nullptr);
    EXPECT_TRUE(c_lm->observed);
    EXPECT_TRUE(c_lm->non_completion_certified);
    EXPECT_TRUE(c_lm->wcrt.infinite);
    EXPECT_EQ(c_lm->verdict, verify::DeadlineVerdict::Misses);
    ASSERT_TRUE(c_lm->non_completion_certificate.has_value());
    const auto &c_cert = *c_lm->non_completion_certificate;
    EXPECT_NEAR(c_cert.cycle_duration, 2.0, 1e-6);
    std::size_t c_cur = c_cert.initial_state;
    std::vector<verify::ScgPathStep> c_pre_steps, c_cyc_steps;
    std::vector<double> c_pre_durs, c_cyc_durs;
    collect_steps(c_cur, c_cert.prefix, c_pre_steps, c_pre_durs);
    collect_steps(c_cur, c_cert.cycle, c_cyc_steps, c_cyc_durs);
    EXPECT_TRUE(verify::verify_periodic_cycle_replay(wf.system.net, *wf.graph, &wf.system.trace, c_cert.initial_state,
                                                     c_pre_steps, c_pre_durs, c_cyc_steps, c_cyc_durs, 3));
}

TEST(VerificationAndLpTest, DriftingCycleAndSpuriousPrefixDoNotProduceUnsoundVerdicts)
{
    // Drifting cycle feasible twice (2+2=4 <= 5) while independent persistent watchdog W [5,5]
    // forces exit before the 3rd unroll (2+2+2=6 > 5) must NOT false-certify Misses.
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId h_per = net.add_place("H_per", 1, true);
    const PlaceId h_ready = net.add_place("H_ready", 1);
    const PlaceId w_ready = net.add_place("W_ready", 1);
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId l_go = net.add_place("L_go", 1);
    net.set_initial_marking(h_ready, 1);
    net.set_initial_marking(w_ready, 1);
    net.set_initial_marking(l_ready, 1);

    const TransitionId h_exec = net.add_transition("H_exec", petri::TimeInterval(2, 6), 10, 0, false);
    const TransitionId h_fire = net.add_transition("H_fire", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId w_exec = net.add_transition("W_exec", petri::TimeInterval(5, 5), 5, 1, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(1, 1), 1, 1, true);

    net.set_pre_arc(h_ready, h_exec, 1);
    net.set_post_arc(h_exec, h_per, 1);
    net.set_pre_arc(h_per, h_fire, 1);
    net.set_post_arc(h_fire, h_ready, 1);
    net.set_pre_arc(w_ready, w_exec, 1);
    net.set_post_arc(w_exec, l_go, 1);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_pre_arc(l_go, l_exec, 1);
    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    auto mk_trace = [&](std::string name, int core, int prio, int dl, PlaceId ready, TransitionId exec) {
        lower::TaskTrace tr;
        tr.name = std::move(name);
        tr.core = core;
        tr.priority = prio;
        tr.deadline = dl;
        tr.entry_place = ready;
        tr.all_places = {ready};
        tr.in_flight_places = {ready};
        tr.admitted_places = {ready};
        tr.all_transitions = {exec};
        tr.exec_transitions = {exec};
        tr.completion_transitions = {exec};
        return tr;
    };
    sys.trace.tasks = {
        mk_trace("H", 0, 10, 10, h_ready, h_exec),
        mk_trace("W", 1, 5, 10, w_ready, w_exec),
        mk_trace("L", 1, 1, 20, l_ready, l_exec),
    };
    sys.trace.rebuild_index();

    engine::ZoneGraph graph;
    const auto v0 = graph.add_vertex(ptpn_test::make_exact_state(
        0, net, {0, 1, 1, 1, 0}, {h_exec.index(), w_exec.index()}, {{h_exec.index(), 0}, {w_exec.index(), 0}}));
    auto s1 = ptpn_test::make_exact_state(1, net, {1, 0, 1, 1, 0}, {h_fire.index(), w_exec.index()},
                                          {{h_fire.index(), 0}, {w_exec.index(), 2}});
    s1.zone.set_constraint(2, 0, 5);
    s1.zone.set_constraint(0, 2, 0);
    const auto v1 = graph.add_vertex(s1);
    const auto v2 = graph.add_vertex(ptpn_test::make_exact_state(
        2, net, {0, 1, 0, 1, 1}, {h_exec.index(), l_exec.index()}, {{h_exec.index(), 5}, {l_exec.index(), 0}}));
    const auto v3 = graph.add_vertex(
        ptpn_test::make_exact_state(3, net, {0, 1, 0, 0, 0}, {h_exec.index()}, {{h_exec.index(), 6}}));

    graph.add_edge(v0, v1, engine::FiringEdge(static_cast<int>(h_exec.index()), 2, 2));
    graph.add_edge(v1, v0, engine::FiringEdge(static_cast<int>(h_fire.index()), 0, 0));
    graph.add_edge(v0, v2, engine::FiringEdge(static_cast<int>(w_exec.index()), 5, 5));
    graph.add_edge(v2, v3, engine::FiringEdge(static_cast<int>(l_exec.index()), 1, 1));

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true, /*wcrt_lb_valid=*/true);
    const auto report = analyzer.analyze();
    const auto *l = ptpn_test::find_task(report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_FALSE(l->non_completion_certified);
    EXPECT_EQ(l->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(l->undecided_reason, "unverified_cycle");
    EXPECT_TRUE(l->has_completed_wcrt_lb);
    EXPECT_EQ(l->completed_wcrt_lb.value, 6);
}

TEST(VerificationAndLpTest, MaxSuspensionRejectsZeroPriorServiceAndDetectsPostServiceViolation)
{
    // Gate [0,0] triggers LoopA <-> LoopB BEFORE Low gets any CPU service -> NOT permanent suspension!
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"Gate", 1}, {"Low", 1}};
        g.add_task(ptpn_test::make_task("Gate", 0, 10, {ptpn_test::seg(0, 0)}));
        g.add_task(ptpn_test::make_task("Low", 0, 1, {ptpn_test::seg(5, 5)}, 20, {}, true));
        g.add_task(ptpn_test::make_task("LoopA", 0, 10, {ptpn_test::seg(2, 2)}));
        g.add_task(ptpn_test::make_task("LoopB", 0, 10, {ptpn_test::seg(2, 2)}));
        g.edges.push_back(ptpn_test::make_edge("Gate", "LoopA"));
        g.edges.push_back(ptpn_test::make_edge("LoopA", "LoopB"));
        g.edges.push_back(ptpn_test::make_edge("LoopB", "LoopA"));

        verify::AnalysisOptions opts;
        opts.check_max_suspension = true;
        opts.max_suspension_threshold = 3.0;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        const auto *low = ptpn_test::find_task(*wf.report, "Low");
        ASSERT_NE(low, nullptr);
        EXPECT_FALSE(low->suspension.permanent_suspension_certified);
        EXPECT_EQ(low->suspension.verdict, verify::SuspensionVerdict::Safe);
    }

    // Low [4,4] runs 1 tick [0,1], then H [4,4] preempts for 4 ticks [1,5] > threshold 3.0 -> Violated!
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"Low", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 50, /*offset=*/1));
        g.add_task(ptpn_test::make_task("Low", 0, 1, {ptpn_test::seg(4, 4)}, 20, {}, true));
        g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(4, 4)}, 20));

        verify::AnalysisOptions opts;
        opts.check_max_suspension = true;
        opts.max_suspension_threshold = 3.0;
        opts.max_suspension_task = "Low";
        Diagnostics diags;
        const auto res = verify::run_analysis_workflow(g, opts, &diags);
        ASSERT_TRUE(res.ok()) << res.error();
        const auto &wf = res.value();
        ASSERT_TRUE(wf.report.has_value());
        EXPECT_FALSE(wf.report->schedulable);
        EXPECT_EQ(wf.report->schedulability, verify::Schedulability::Unschedulable);

        const auto *low = ptpn_test::find_task(*wf.report, "Low");
        ASSERT_NE(low, nullptr);
        EXPECT_TRUE(low->suspension.evaluated);
        EXPECT_NEAR(low->suspension.max_continuous_ub, 4.0, 1e-6);
        EXPECT_EQ(low->suspension.verdict, verify::SuspensionVerdict::Violated);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "R-ANA-006", "task:Low"));
        EXPECT_EQ(diags.exit_code(), 6);
    }
}

TEST(VerificationAndLpTest, EndToEndDataAgeAndReactionTimeChains)
{
    // Multi-rate register dataflow: Writer (P=10, C=2, core 0) -> Reader (P=5, C=1, core 1)
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"W", 1}, {"R", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("W", 10));
    g.periodic_bindings.push_back(ptpn_test::make_periodic("R", 5));
    g.add_task(ptpn_test::make_task("W", 0, 5, {ptpn_test::seg(2, 2)}, 10));
    g.add_task(ptpn_test::make_task("R", 1, 5, {ptpn_test::seg(1, 1)}, 5));
    g.edges.push_back(ptpn_test::make_edge("W", "R", tdg::EdgeKind::Dataflow, 0, 0));
    g.chains.push_back(tdg::EndToEndChain{"age", {"W", "R"}, 20, true, tdg::ChainSemantics::DataAge});
    g.chains.push_back(tdg::EndToEndChain{"react", {"W", "R"}, 20, true, tdg::ChainSemantics::ReactionTime});

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const auto *age = ptpn_test::find_chain(*wf.report, "age");
    const auto *react = ptpn_test::find_chain(*wf.report, "react");
    ASSERT_NE(age, nullptr);
    ASSERT_NE(react, nullptr);
    // W finishes at t=2; R reads at t=5 (finishes t=6) and again at t=10 (finishes t=11) before W overwrites at t=12.
    // DataAge = 11 - 0 = 11; ReactionTime (worst arrival right after t=0 -> next W at 10, R at 15..16) = 16!
    EXPECT_EQ(age->wcrt.value, 11);
    EXPECT_EQ(react->wcrt.value, 16);
}

TEST(VerificationAndLpTest, SpuriousDbmCycleNotFalselyMarkedAsLocalDeadlock)
{
    // Issue #76: A DBM-spurious cycle (drifting watchdog exits before the 3rd unroll) MUST NOT
    // be marked `local_deadlock == true` or `Schedulability::Unschedulable`, even with default
    // `periodic_certification == false`.
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId h_per = net.add_place("H_per", 1, true);
    const PlaceId h_ready = net.add_place("H_ready", 1);
    const PlaceId w_ready = net.add_place("W_ready", 1);
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId l_go = net.add_place("L_go", 1);
    net.set_initial_marking(h_ready, 1);
    net.set_initial_marking(w_ready, 1);
    net.set_initial_marking(l_ready, 1);

    const TransitionId h_exec = net.add_transition("H_exec", petri::TimeInterval(2, 6), 10, 0, false);
    const TransitionId h_fire = net.add_transition("H_fire", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId w_exec = net.add_transition("W_exec", petri::TimeInterval(5, 5), 5, 1, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(1, 1), 1, 1, true);

    net.set_pre_arc(h_ready, h_exec, 1);
    net.set_post_arc(h_exec, h_per, 1);
    net.set_pre_arc(h_per, h_fire, 1);
    net.set_post_arc(h_fire, h_ready, 1);
    net.set_pre_arc(w_ready, w_exec, 1);
    net.set_post_arc(w_exec, l_go, 1);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_pre_arc(l_go, l_exec, 1);
    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    auto mk_trace = [&](std::string name, int core, int prio, int dl, PlaceId ready, TransitionId exec) {
        lower::TaskTrace tr;
        tr.name = std::move(name);
        tr.core = core;
        tr.priority = prio;
        tr.deadline = dl;
        tr.entry_place = ready;
        tr.entry_places = {ready};
        tr.all_places = {ready};
        tr.in_flight_places = {ready};
        tr.admitted_places = {ready};
        tr.all_transitions = {exec};
        tr.exec_transitions = {exec};
        tr.completion_transitions = {exec};
        return tr;
    };
    sys.trace.tasks = {
        mk_trace("H", 0, 10, 10, h_ready, h_exec),
        mk_trace("W", 1, 5, 10, w_ready, w_exec),
        mk_trace("L", 1, 1, 20, l_ready, l_exec),
    };
    sys.trace.rebuild_index();

    engine::ZoneGraph graph;
    const auto v0 = graph.add_vertex(ptpn_test::make_exact_state(
        0, net, {0, 1, 1, 1, 0}, {h_exec.index(), w_exec.index()}, {{h_exec.index(), 0}, {w_exec.index(), 0}}));
    auto s1 = ptpn_test::make_exact_state(1, net, {1, 0, 1, 1, 0}, {h_fire.index(), w_exec.index()},
                                          {{h_fire.index(), 0}, {w_exec.index(), 2}});
    s1.zone.set_constraint(2, 0, 5);
    s1.zone.set_constraint(0, 2, 0);
    const auto v1 = graph.add_vertex(s1);
    const auto v2 = graph.add_vertex(ptpn_test::make_exact_state(
        2, net, {0, 0, 0, 1, 1}, {l_exec.index()}, {{l_exec.index(), 0}}));
    // Legitimate terminal state (all work finished, zero tokens remaining -> not a deadlock sink).
    const auto v3 = graph.add_vertex(ptpn_test::make_exact_state(3, net, {0, 0, 0, 0, 0}, {}, {}));

    graph.add_edge(v0, v1, engine::FiringEdge(static_cast<int>(h_exec.index()), 2, 2));
    graph.add_edge(v1, v0, engine::FiringEdge(static_cast<int>(h_fire.index()), 0, 0));
    graph.add_edge(v0, v2, engine::FiringEdge(static_cast<int>(w_exec.index()), 5, 5));
    graph.add_edge(v2, v3, engine::FiringEdge(static_cast<int>(l_exec.index()), 1, 1));

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true, /*wcrt_lb_valid=*/true);
    analyzer.set_periodic_certification(false);
    const auto report = analyzer.analyze();
    EXPECT_TRUE(report.deadlock_states.empty());
    const auto *l = ptpn_test::find_task(report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_FALSE(l->local_deadlock);
    EXPECT_GT(l->candidate_scc_count, 0u);
    EXPECT_EQ(report.schedulability, verify::Schedulability::Unknown);
}

TEST(VerificationAndLpTest, LpCertifiedDeadlockAndCertifiedChannelOverflowConsistency)
{
    // Issue #76 Part A: Real AB/BA mutex deadlock under Fixed policy is LP-certified,
    // yields Unschedulable, and emits R-ANA-001.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.shared_locks = {"mutex_a", "mutex_b"};
        g.start_bindings = {{"T0", 1}, {"T1", 1}};
        g.add_task(ptpn_test::make_task(
            "T0", 0, 5,
            {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
             ptpn_test::seg(0, 0)},
            20, {"mutex_a", "mutex_b"}));
        g.add_task(ptpn_test::make_task(
            "T1", 1, 5,
            {ptpn_test::seg(0, 0), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1), ptpn_test::seg(0, 0),
             ptpn_test::seg(0, 0)},
            20, {"mutex_b", "mutex_a"}));

        Diagnostics diags;
        const auto res = verify::run_analysis_workflow(g, {}, &diags);
        ASSERT_TRUE(res.ok()) << res.error();
        ASSERT_TRUE(res.value().report.has_value());
        const auto &rep = *res.value().report;
        EXPECT_TRUE(rep.deadlock_analysis_certified);
        EXPECT_FALSE(rep.deadlock_states.empty());
        EXPECT_EQ(rep.schedulability, verify::Schedulability::Unschedulable);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "R-ANA-001", "system:deadlock"));
    }

    // Issue #76 Part A2: Synthetic LP-infeasible deadlock sink (t_self [2,2] resets conflicting
    // t_other [5,5] via M_int(p)==0, so reaching sink via [t_self, t_other] is timing-infeasible)
    // MUST NOT be falsely certified in `deadlock_states`.
    {
        petri::Net net;
        const PlaceId p = net.add_place("p", 1);
        const PlaceId stuck = net.add_place("stuck", 1);
        net.set_initial_marking(p, 1);
        const TransitionId t_self = net.add_transition("t_self", petri::TimeInterval(2, 2), 0, kControlCore);
        const TransitionId t_other = net.add_transition("t_other", petri::TimeInterval(5, 5), 0, kControlCore);
        const TransitionId t_never = net.add_transition("t_never", petri::TimeInterval(1, 1), 0, kControlCore);
        net.set_pre_arc(p, t_self, 1);
        net.set_post_arc(t_self, p, 1);
        net.set_pre_arc(p, t_other, 1);
        net.set_post_arc(t_other, stuck, 1);
        net.set_pre_arc(stuck, t_never, 2); // requires 2 tokens -> deadlocked if `stuck == 1`

        engine::ZoneGraph zg;
        const auto v0 = zg.add_vertex(ptpn_test::make_exact_state(
            0, net, {1, 0}, {t_self.index(), t_other.index()}, {{t_self.index(), 0}, {t_other.index(), 0}}));
        const auto v_dead = zg.add_vertex(ptpn_test::make_exact_state(1, net, {0, 1}, {}, {}));
        zg.add_edge(v0, v0, engine::FiringEdge(static_cast<int>(t_self.index()), 2, 2));
        zg.add_edge(v0, v_dead, engine::FiringEdge(static_cast<int>(t_other.index()), 5, 5));

        verify::MetricsAnalyzer an(zg, net, v0, nullptr, /*exact=*/true, /*wcrt_lb_valid=*/true);
        const auto rep = an.analyze();
        EXPECT_TRUE(rep.deadlock_states.empty());
    }

    // Issue #76 Part B: Certified channel overflow consistency across exact vs UpperBound.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"P", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("P", 2));
        g.add_task(ptpn_test::make_task("P", 0, 10, {ptpn_test::seg(1, 1)}, 10));
        g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(5, 5)}, 20));
        auto ch = ptpn_test::make_edge("P", "C", tdg::EdgeKind::Channel);
        ch.buffer_size = 1;
        ch.overrun_policy = tdg::OverrunPolicy::Queue;
        g.edges.push_back(std::move(ch));

        Diagnostics exact_diags;
        const auto exact_res = verify::run_analysis_workflow(g, {}, &exact_diags);
        ASSERT_TRUE(exact_res.ok());
        ASSERT_TRUE(exact_res.value().report.has_value());
        ASSERT_EQ(exact_res.value().report->channels.size(), 1u);
        EXPECT_TRUE(exact_res.value().report->channels[0].overflow);
        EXPECT_TRUE(exact_res.value().report->channels[0].overflow_certified);
        EXPECT_EQ(exact_res.value().report->schedulability, verify::Schedulability::Unschedulable);
        EXPECT_TRUE(ptpn_test::has_diagnostic(exact_diags, "R-ANA-007", "channel:P->C"));

        // Over-approximated UpperBound graph MUST NOT claim overflow_certified == true or emit R-ANA-007.
        verify::AnalysisOptions ub_opts;
        ub_opts.reduction = verify::WorkflowReduction::UpperBound;
        Diagnostics ub_diags;
        const auto ub_res = verify::run_analysis_workflow(g, ub_opts, &ub_diags);
        ASSERT_TRUE(ub_res.ok());
        ASSERT_TRUE(ub_res.value().report.has_value());
        ASSERT_EQ(ub_res.value().report->channels.size(), 1u);
        EXPECT_TRUE(ub_res.value().report->channels[0].overflow);
        EXPECT_FALSE(ub_res.value().report->channels[0].overflow_certified);
        EXPECT_FALSE(ptpn_test::has_diagnostic(ub_diags, "R-ANA-007"));
        EXPECT_NE(ub_res.value().report->schedulability, verify::Schedulability::Schedulable);
    }
}

TEST(VerificationAndLpTest, RawDbmUnreachableChainReportsUnknownNotZeroMeets)
{
    // Issue #77: Chain `c_ab` (A -> B, deadline=10) where A runs but B is NEVER triggered.
    // Under raw-DBM fallback (`completion_observation = false`), `c_ab` MUST report
    // `wcrt.infinite == true`, `verdict == Unknown`, and `undecided_reason == "unreachable_completion"`
    // (NEVER synthetic `WCRT = 0, Meets`!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A", 1}};
    g.add_task(ptpn_test::make_task("A", 0, 5, {ptpn_test::seg(2, 2)}, 10));
    g.add_task(ptpn_test::make_task("B", 1, 5, {ptpn_test::seg(2, 2)}, 10));
    g.chains.push_back(tdg::EndToEndChain{"c_ab", {"A", "B"}, 10, true, tdg::ChainSemantics::Precedence});

    verify::AnalysisOptions opts;
    opts.completion_observation = false;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.report.has_value());
    const auto *c = ptpn_test::find_chain(*wf.report, "c_ab");
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(c->observed);
    EXPECT_TRUE(c->wcrt.infinite);
    EXPECT_EQ(c->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(c->undecided_reason, "unreachable_completion");
}

TEST(VerificationAndLpTest, PrecedenceChainCausalHandoffPreventsSpuriousEarlierCompletion)
{
    // Issue #77: Precedence chain `c_ab`: A ([2,2], core 0) --delay[3,3]--> B ([1,1], core 1).
    // An UNRELATED earlier startup job of B also exists at t=0 and finishes at t=1!
    // Causal handoff MUST wait for A (t=2) + edge delay (t=5) + causal B (t=6) -> BCRT == WCRT == 6
    // (NOT 1 from the unrelated earlier job of B!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A", 1}, {"B", 1}};
    g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(2, 2)}, 20));
    g.add_task(ptpn_test::make_task("B", 1, 5, {ptpn_test::seg(1, 1)}, 20));
    g.edges.push_back(ptpn_test::make_edge("A", "B", tdg::EdgeKind::Precedence, 3, 3));
    g.chains.push_back(tdg::EndToEndChain{"c_ab", {"A", "B"}, 10, true, tdg::ChainSemantics::Precedence});

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const auto *c = ptpn_test::find_chain(*wf.report, "c_ab");
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(c->observed);
    EXPECT_TRUE(c->wcrt_exact);
    EXPECT_EQ(c->bcrt.value, 6);
    EXPECT_EQ(c->wcrt.value, 6);
    EXPECT_EQ(c->verdict, verify::DeadlineVerdict::Meets);
}

TEST(VerificationAndLpTest, ComputeLocksContinuousHoldDurationAcrossMultiSegmentCsAndPreemption)
{
    // Issue #77: `compute_locks` measures continuous hold duration via SCC + DAG longest-path DP
    // across split multi-segment critical sections AND preemptions while held.
    // L acquires `mutex_m` at t=0, executes Compute[2,2] + Compute[3,3] while holding `mutex_m`,
    // and is preempted mid-CS by H (offset=1, [2,2]) -> continuous hold = 2 + 3 + 2 = 7!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.shared_locks = {"mutex_m"};
    g.start_bindings = {{"L", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("H", 50, /*offset=*/1));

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
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 3, 3, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_m", false},
    };
    g.add_task(std::move(l));
    g.add_task(ptpn_test::make_task("H", 0, 10, {ptpn_test::seg(2, 2)}, 20));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_EQ(wf.report->locks.size(), 1u);
    EXPECT_EQ(wf.report->locks[0].name, "mutex_m");
    EXPECT_FALSE(wf.report->locks[0].worst_hold.infinite);
    EXPECT_EQ(wf.report->locks[0].worst_hold.value, 7);
    EXPECT_GE(wf.report->locks[0].total_hold.value, 7);
}

TEST(VerificationAndLpTest, AllocationExactFlagNormalizedMultiSlotUtilAndInvalidArgHandling)
{
    // Issue #77 Part A: `cores_per_cpu = 2` normalizes `max_utilization` per parallel slot
    // (`(0.5 + 0.5) / 2 == 0.5`) and sets `analysis_exact == true` on complete exact runs.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.platform.cores_per_cpu = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T1", 1}, {"T2", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("T1", 10));
        g.periodic_bindings.push_back(ptpn_test::make_periodic("T2", 10));
        auto t1 = ptpn_test::make_task("T1", 0, 10, {ptpn_test::seg(5, 5)}, 10);
        t1.allowed_cores = {0};
        t1.has_allowed_cores = true;
        auto t2 = ptpn_test::make_task("T2", 0, 5, {ptpn_test::seg(5, 5)}, 10);
        t2.allowed_cores = {0};
        t2.has_allowed_cores = true;
        g.add_task(std::move(t1));
        g.add_task(std::move(t2));

        verify::AllocationOptions opts;
        opts.objective = verify::AllocationObjective::MaxUtilization;
        const auto rep = verify::search_allocations(g, opts);
        ASSERT_TRUE(rep.best.has_value());
        EXPECT_TRUE(rep.best->feasible);
        EXPECT_TRUE(rep.best->analysis_exact);
        EXPECT_NEAR(rep.best->max_utilization, 0.5, 1e-6);

        // Truncated candidate exploration MUST NOT claim feasible or analysis_exact.
        opts.candidate_max_states = 1;
        const auto trunc_rep = verify::search_allocations(g, opts);
        EXPECT_EQ(trunc_rep.feasible_count, 0u);
        EXPECT_FALSE(trunc_rep.best.has_value());
    }

    // Issue #77 Part B: `search_allocations` catches `std::invalid_argument` on an invalid
    // candidate core (e.g. malformed `time_by_core[1]` throwing inside `TimeInterval`) without
    // aborting search, still discovering the feasible allocation on Core 0!
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T", 1}};
        auto t = ptpn_test::make_task("T", 0, 5, {ptpn_test::seg(2, 2)}, 10);
        t.allowed_cores = {0, 1};
        t.has_allowed_cores = true;
        t.time_by_core[0] = {ptpn_test::seg(2, 2)};
        t.time_by_core[1] = {ptpn_test::seg(5, 2)}; // invalid min > max triggers std::invalid_argument
        g.add_task(std::move(t));

        const auto rep = verify::search_allocations(g);
        EXPECT_EQ(rep.evaluated, 2u);
        EXPECT_EQ(rep.feasible_count, 1u);
        ASSERT_TRUE(rep.best.has_value());
        EXPECT_TRUE(rep.best->feasible);
        EXPECT_TRUE(rep.best->analysis_exact);
        ASSERT_EQ(rep.best->assignment.size(), 1u);
        EXPECT_EQ(rep.best->assignment[0].second, 0);
    }
}

} // namespace
