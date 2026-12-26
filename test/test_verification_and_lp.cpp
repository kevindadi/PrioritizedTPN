#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "engine/explorer.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "test_helpers.h"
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
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        const auto *low = ptpn_test::find_task(*wf.report, "Low");
        ASSERT_NE(low, nullptr);
        EXPECT_TRUE(low->suspension.evaluated);
        EXPECT_NEAR(low->suspension.max_continuous_ub, 4.0, 1e-6);
        EXPECT_EQ(low->suspension.verdict, verify::SuspensionVerdict::Violated);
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

} // namespace
