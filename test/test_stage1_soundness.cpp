#include <algorithm>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "engine/explorer.h"
#include "io/json_writers.h"
#include "io/tdg_json_reader.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "tdg_test_helpers.h"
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

verify::AnalysisWorkflowResult run_json_string(const std::string &json_text, const verify::AnalysisOptions &opts = {})
{
    const std::string path = ptpn_test::write_temp_file("stage1_soundness_", ".json", json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_TRUE(graph_res.ok()) << graph_res.error();
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    EXPECT_TRUE(res.ok()) << res.error();
    return std::move(res.value());
}

engine::StateClass make_exact_state(std::size_t id, const petri::Net &net, const petri::Marking &marking,
                                    const std::vector<std::size_t> &active,
                                    const std::vector<std::pair<std::size_t, int>> &clocks)
{
    engine::StateClass sc;
    sc.id = id;
    sc.marking = marking;
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        if (net.is_enabled(marking, TransitionId{t}))
        {
            sc.struct_enabled.push_back(t);
        }
    }
    sc.priority_enabled = active;
    std::sort(sc.priority_enabled.begin(), sc.priority_enabled.end());
    for (std::size_t t : sc.struct_enabled)
    {
        if (!engine::contains(sc.priority_enabled, t) && net.transition(TransitionId{t}).suspendable)
        {
            sc.suspended.push_back(t);
        }
    }
    sc.clock_vars.push_back({engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK});
    sc.exec_clock_of_transition.assign(net.num_transitions(), -1);
    for (const auto &[t, _] : clocks)
    {
        const int idx = static_cast<int>(sc.clock_vars.size());
        sc.clock_vars.push_back({engine::ClockKind::Execution, t, engine::NO_TASK});
        sc.exec_clock_of_transition[t] = idx;
    }
    sc.zone = engine::DBM(sc.clock_vars.size());
    for (std::size_t i = 0; i < clocks.size(); ++i)
    {
        const std::size_t ci = i + 1;
        sc.zone.set_constraint(0, ci, -clocks[i].second);
        sc.zone.set_constraint(ci, 0, clocks[i].second);
    }
    sc.zone.minimize();
    return sc;
}

TEST(Stage1SoundnessTest, HwJitterCancelExact11AndNoExactFallback)
{
    const std::string path = "benchmarks/hw_comparison/cases/hw_jitter_cancel.json";
    auto graph_res = io::read_tdg_json_file(path);
    ASSERT_TRUE(graph_res.ok()) << graph_res.error();

    verify::AnalysisOptions exact_opts;
    const auto exact_wf = verify::run_analysis_workflow(graph_res.value(), exact_opts);
    ASSERT_TRUE(exact_wf.ok()) << exact_wf.error();
    ASSERT_TRUE(exact_wf.value().report.has_value());
    const auto *l_exact = find_task(*exact_wf.value().report, "L");
    ASSERT_NE(l_exact, nullptr);
    EXPECT_EQ(l_exact->wcrt.value, 11);
    EXPECT_EQ(l_exact->wcrt_lb.value, 11);
    EXPECT_TRUE(l_exact->has_completed_wcrt_lb);
    EXPECT_EQ(l_exact->completed_wcrt_lb.value, 11);
    EXPECT_TRUE(l_exact->has_completed_wcrt_ub);
    EXPECT_EQ(l_exact->completed_wcrt_ub.value, 11);
    EXPECT_TRUE(l_exact->wcrt_exact);
    EXPECT_EQ(l_exact->wcrt_evidence, "exact_lp");
    EXPECT_TRUE(l_exact->undecided_reason.empty());
    EXPECT_EQ(l_exact->verdict, verify::DeadlineVerdict::Meets);

    verify::AnalysisOptions dbm_opts;
    dbm_opts.completion_observation = false;
    const auto dbm_wf = verify::run_analysis_workflow(graph_res.value(), dbm_opts);
    ASSERT_TRUE(dbm_wf.ok()) << dbm_wf.error();
    ASSERT_TRUE(dbm_wf.value().report.has_value());
    const auto *l_dbm = find_task(*dbm_wf.value().report, "L");
    ASSERT_NE(l_dbm, nullptr);
    EXPECT_FALSE(l_dbm->wcrt_exact);
    EXPECT_EQ(l_dbm->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(l_dbm->wcrt_evidence, "bounded_interval");
    EXPECT_EQ(l_dbm->undecided_reason, "dbm_overapproximation");
}

TEST(Stage1SoundnessTest, PeriodicStarvationPositiveCertifiesAndReplaysForTaskAndChain)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["H", "L"],
      "periodic": [{"task": "H", "period": 2}]
    },
    "nodes": [
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 2, "time": [[2, 2]]},
      {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 5, "time": [[1, 1]]},
      {"id": "M", "type": "task", "core": 1, "priority": 5, "time": [[1, 1]]}
    ],
    "edges": [{"source": "L", "target": "M"}],
    "chains": [{"id": "c_lm", "tasks": ["L", "M"], "deadline": 10}]
  })";

    verify::AnalysisOptions opts;
    opts.build_scg_graph = true;
    const auto wf = run_json_string(json, opts);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_TRUE(wf.graph.has_value());

    const auto *l = find_task(*wf.report, "L");
    const auto *c = find_chain(*wf.report, "c_lm");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(c, nullptr);

    for (const auto &[certified, wcrt_inf, verdict, evidence, cert] :
         {std::tuple{l->non_completion_certified, l->wcrt.infinite, l->verdict, l->wcrt_evidence,
                     l->non_completion_certificate},
          std::tuple{c->non_completion_certified, c->wcrt.infinite, c->verdict, c->wcrt_evidence,
                     c->non_completion_certificate}})
    {
        EXPECT_TRUE(certified);
        EXPECT_TRUE(wcrt_inf);
        EXPECT_EQ(verdict, verify::DeadlineVerdict::Misses);
        EXPECT_EQ(evidence, "non_completion_certificate");
        ASSERT_TRUE(cert.has_value());
        EXPECT_NEAR(cert->cycle_duration, 2.0, 1e-6);

        std::size_t cur = cert->initial_state;
        std::vector<verify::ScgPathStep> prefix_steps;
        std::vector<double> prefix_durations;
        for (const auto &st : cert->prefix)
        {
            std::size_t next = cur;
            bool found = false;
            for (const auto &edge : wf.graph->out_edges(static_cast<engine::SCVertex>(cur)))
            {
                if (static_cast<std::size_t>(edge.weight.transition_id) == st.transition_id)
                {
                    next = wf.graph->compact_vertex(edge.target).id;
                    found = true;
                    break;
                }
            }
            ASSERT_TRUE(found);
            prefix_steps.push_back({cur, next, st.transition_id});
            prefix_durations.push_back(st.delay);
            cur = next;
        }

        std::vector<verify::ScgPathStep> cycle_steps;
        std::vector<double> cycle_durations;
        for (const auto &st : cert->cycle)
        {
            std::size_t next = cur;
            bool found = false;
            for (const auto &edge : wf.graph->out_edges(static_cast<engine::SCVertex>(cur)))
            {
                if (static_cast<std::size_t>(edge.weight.transition_id) == st.transition_id)
                {
                    next = wf.graph->compact_vertex(edge.target).id;
                    found = true;
                    break;
                }
            }
            ASSERT_TRUE(found);
            cycle_steps.push_back({cur, next, st.transition_id});
            cycle_durations.push_back(st.delay);
            cur = next;
        }
        EXPECT_TRUE(verify::verify_periodic_cycle_replay(wf.system.net, *wf.graph, &wf.system.trace,
                                                         cert->initial_state, prefix_steps, prefix_durations,
                                                         cycle_steps, cycle_durations, 3));
    }
}

TEST(Stage1SoundnessTest, DriftingCycleFeasibleTwiceExitsThirdDoesNotFalseCertify)
{
    // Build a net where loop (H_exec [2,2], H_fire [0,0]) is feasible twice while
    // concurrent W_exec [5,5] advances on Core 1 (2 + 2 = 4 <= 5), but a 3rd unroll
    // hits 6 > 5 and must exit via W_exec, disabling H and letting L and chain [L, M] finish.
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId gate = net.add_place("gate", 1);
    const PlaceId h_per = net.add_place("H_per", 1, true);
    const PlaceId h_ready = net.add_place("H_ready", 1);
    const PlaceId w_ready = net.add_place("W_ready", 1);
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId m_ready = net.add_place("M_ready", 1);

    net.set_initial_marking(gate, 1);
    net.set_initial_marking(h_per, 0);
    net.set_initial_marking(h_ready, 1);
    net.set_initial_marking(w_ready, 1);
    net.set_initial_marking(l_ready, 1);

    const TransitionId h_exec = net.add_transition("H_exec", petri::TimeInterval(2, 5), 10, 0, false);
    const TransitionId h_fire = net.add_transition("H_fire", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId w_exec = net.add_transition("W_exec", petri::TimeInterval(5, 5), 5, 1, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(1, 1), 1, 0, true);
    const TransitionId m_exec = net.add_transition("M_exec", petri::TimeInterval(1, 1), 5, 1, false);

    net.set_pre_arc(h_ready, h_exec, 1);
    net.set_pre_arc(gate, h_exec, 1);
    net.set_post_arc(h_exec, gate, 1);
    net.set_post_arc(h_exec, h_per, 1);

    net.set_pre_arc(h_per, h_fire, 1);
    net.set_post_arc(h_fire, h_ready, 1);

    net.set_pre_arc(w_ready, w_exec, 1);
    net.set_pre_arc(gate, w_exec, 1);

    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_post_arc(l_exec, m_ready, 1);
    net.set_pre_arc(m_ready, m_exec, 1);

    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    lower::TaskTrace h;
    h.name = "H";
    h.core = 0;
    h.priority = 10;
    h.deadline = 10;
    h.entry_place = h_ready;
    h.all_places = {h_ready};
    h.in_flight_places = {h_ready};
    h.admitted_places = {h_ready};
    h.all_transitions = {h_exec};
    h.exec_transitions = {h_exec};
    h.completion_transitions = {h_exec};

    lower::TaskTrace w;
    w.name = "W";
    w.core = 1;
    w.priority = 5;
    w.deadline = 10;
    w.entry_place = w_ready;
    w.all_places = {w_ready};
    w.in_flight_places = {w_ready};
    w.admitted_places = {w_ready};
    w.all_transitions = {w_exec};
    w.exec_transitions = {w_exec};
    w.completion_transitions = {w_exec};

    lower::TaskTrace l;
    l.name = "L";
    l.core = 0;
    l.priority = 1;
    l.deadline = 20;
    l.entry_place = l_ready;
    l.all_places = {l_ready};
    l.in_flight_places = {l_ready};
    l.admitted_places = {l_ready};
    l.all_transitions = {l_exec};
    l.exec_transitions = {l_exec};
    l.completion_transitions = {l_exec};

    lower::TaskTrace m;
    m.name = "M";
    m.core = 1;
    m.priority = 5;
    m.deadline = 20;
    m.entry_place = m_ready;
    m.all_places = {m_ready};
    m.in_flight_places = {m_ready};
    m.admitted_places = {m_ready};
    m.all_transitions = {m_exec};
    m.exec_transitions = {m_exec};
    m.completion_transitions = {m_exec};

    sys.trace.tasks = {h, w, l, m};
    sys.trace.chains.push_back({"c_lm", {"L", "M"}, 20, true});
    sys.trace.rebuild_index();

    // Construct symbolic SCG with the drifting cycle v0 -> v1 -> v0 (where the old
    // 2-unroll check saw lp1=2, lp2=4 and falsely certified infinite WCRT).
    engine::ZoneGraph graph;
    const petri::Marking m0 = net.initial_marking();
    const petri::Marking m1 = {1, 1, 0, 1, 1, 0}; // after H_exec
    const petri::Marking m2 = {0, 0, 1, 0, 1, 0}; // after W_exec
    const petri::Marking m3 = {0, 0, 1, 0, 0, 1}; // after L_exec
    const petri::Marking m4 = {0, 0, 1, 0, 0, 0}; // after M_exec

    const auto v0 = graph.add_vertex(make_exact_state(0, net, m0, {h_exec.index(), w_exec.index()},
                                                      {{h_exec.index(), 0}, {w_exec.index(), 0}, {l_exec.index(), 0}}));
    auto s1 = make_exact_state(1, net, m1, {h_fire.index(), w_exec.index()},
                               {{h_fire.index(), 0}, {w_exec.index(), 2}, {l_exec.index(), 0}});
    // Relax v1 like DBM abstraction of a drifting loop.
    s1.zone.set_constraint(2, 0, 5);
    s1.zone.set_constraint(0, 2, 0);
    const auto v1 = graph.add_vertex(s1);
    const auto v2 = graph.add_vertex(make_exact_state(2, net, m2, {l_exec.index()}, {{l_exec.index(), 0}}));
    const auto v3 = graph.add_vertex(make_exact_state(3, net, m3, {m_exec.index()}, {{m_exec.index(), 0}}));
    const auto v4 = graph.add_vertex(make_exact_state(4, net, m4, {}, {}));

    graph.add_edge(v0, v1, engine::FiringEdge(static_cast<int>(h_exec.index()), 2, 2));
    graph.add_edge(v1, v0, engine::FiringEdge(static_cast<int>(h_fire.index()), 0, 0));
    graph.add_edge(v0, v2, engine::FiringEdge(static_cast<int>(w_exec.index()), 5, 5));
    graph.add_edge(v2, v3, engine::FiringEdge(static_cast<int>(l_exec.index()), 1, 1));
    graph.add_edge(v3, v4, engine::FiringEdge(static_cast<int>(m_exec.index()), 1, 1));

    // Sanity check: 2-unroll window LP is indeed feasible with positive durations (2+2=4).
    const std::vector<verify::ScgPathStep> two_unrolls = {
        {0, 1, h_exec.index()}, {1, 0, h_fire.index()}, {0, 1, h_exec.index()}, {1, 0, h_fire.index()}};
    const auto lp2 = verify::solve_scg_window_lp(net, graph, &sys.trace, 0, two_unrolls, 0, {}, false, true);
    ASSERT_TRUE(lp2.feasible);
    ASSERT_GT(lp2.max_response, 3.5);

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true,
                                     /*wcrt_lb_valid=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    const auto *l_res = find_task(report, "L");
    const auto *c_res = find_chain(report, "c_lm");
    ASSERT_NE(l_res, nullptr);
    ASSERT_NE(c_res, nullptr);

    EXPECT_FALSE(l_res->non_completion_certified);
    EXPECT_EQ(l_res->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(l_res->undecided_reason, "unverified_cycle");
    EXPECT_FALSE(l_res->wcrt_exact);
    EXPECT_TRUE(l_res->has_completed_wcrt_lb);
    EXPECT_EQ(l_res->completed_wcrt_lb.value, 6);

    EXPECT_FALSE(c_res->non_completion_certified);
    EXPECT_EQ(c_res->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(c_res->undecided_reason, "unverified_cycle");
    EXPECT_FALSE(c_res->wcrt_exact);
    EXPECT_TRUE(c_res->has_completed_wcrt_lb);
    EXPECT_EQ(c_res->completed_wcrt_lb.value, 7);
}

TEST(Stage1SoundnessTest, SpuriousPrefixDoesNotProduceFalseMissForTaskOrChain)
{
    // Real execution: A [4,4] (core 1) and H [5,5] (core 0, prio 10) start at t=0.
    // When A finishes at t=4, H only has 1 tick left, so L [2,2] (core 0, deadline 5)
    // finishes at t=7 (R_L = 3 <= 5) and chain [L, M] (M [1,1] core 1, deadline 5) finishes
    // at t=8 (R_chain = 4 <= 5). However, v1's DBM zone is relaxed to allow H_exec in [0, 5],
    // yielding a spurious window bound of 7 (> 5) for L and 8 (> 5) for [L, M].
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId a_ready = net.add_place("A_ready", 1);
    const PlaceId h_ready = net.add_place("H_ready", 1);
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId m_ready = net.add_place("M_ready", 1);

    net.set_initial_marking(a_ready, 1);
    net.set_initial_marking(h_ready, 1);

    const TransitionId a_exec = net.add_transition("A_exec", petri::TimeInterval(4, 4), 5, 1, false);
    const TransitionId h_exec = net.add_transition("H_exec", petri::TimeInterval(5, 5), 10, 0, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(2, 2), 1, 0, true);
    const TransitionId m_exec = net.add_transition("M_exec", petri::TimeInterval(1, 1), 5, 1, false);

    net.set_pre_arc(a_ready, a_exec, 1);
    net.set_post_arc(a_exec, l_ready, 1);
    net.set_pre_arc(h_ready, h_exec, 1);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_post_arc(l_exec, m_ready, 1);
    net.set_pre_arc(m_ready, m_exec, 1);

    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    auto make_task = [&](const std::string &name, int core, int prio, int deadline, PlaceId ready, TransitionId exec) {
        lower::TaskTrace tr;
        tr.name = name;
        tr.core = core;
        tr.priority = prio;
        tr.deadline = deadline;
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
        make_task("A", 1, 5, 10, a_ready, a_exec),
        make_task("H", 0, 10, 10, h_ready, h_exec),
        make_task("L", 0, 1, 5, l_ready, l_exec),
        make_task("M", 1, 5, 10, m_ready, m_exec),
    };
    sys.trace.chains.push_back({"c_lm", {"L", "M"}, 5, true});
    sys.trace.rebuild_index();

    engine::ZoneGraph graph;
    const petri::Marking m0 = {1, 1, 0, 0};
    const petri::Marking m1 = {0, 1, 1, 0};
    const petri::Marking m2 = {0, 0, 1, 0};
    const petri::Marking m3 = {0, 0, 0, 1};
    const petri::Marking m4 = {0, 0, 0, 0};

    const auto v0 = graph.add_vertex(
        make_exact_state(0, net, m0, {a_exec.index(), h_exec.index()}, {{a_exec.index(), 0}, {h_exec.index(), 0}}));
    // Deliberately over-approximated DBM at release state v1: H_exec in [0, 5], L_exec = 0.
    auto s1 = make_exact_state(1, net, m1, {h_exec.index()}, {{h_exec.index(), 4}, {l_exec.index(), 0}});
    s1.zone.set_constraint(0, 1, 0);
    s1.zone.set_constraint(1, 0, 5);
    s1.zone.set_constraint(1, 2, 5);
    s1.zone.set_constraint(2, 1, 0);
    s1.zone.minimize();
    const auto v1 = graph.add_vertex(s1);
    const auto v2 = graph.add_vertex(make_exact_state(2, net, m2, {l_exec.index()}, {{l_exec.index(), 0}}));
    const auto v3 = graph.add_vertex(make_exact_state(3, net, m3, {m_exec.index()}, {{m_exec.index(), 0}}));
    const auto v4 = graph.add_vertex(make_exact_state(4, net, m4, {}, {}));

    graph.add_edge(v0, v1, engine::FiringEdge(static_cast<int>(a_exec.index()), 4, 4));
    graph.add_edge(v1, v2, engine::FiringEdge(static_cast<int>(h_exec.index()), 1, 5));
    graph.add_edge(v2, v3, engine::FiringEdge(static_cast<int>(l_exec.index()), 2, 2));
    graph.add_edge(v3, v4, engine::FiringEdge(static_cast<int>(m_exec.index()), 1, 1));

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true,
                                     /*wcrt_lb_valid=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    const auto *l = find_task(report, "L");
    const auto *c = find_chain(report, "c_lm");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(c, nullptr);

    EXPECT_EQ(l->wcrt.value, 7);
    EXPECT_EQ(l->wcrt_lb.value, 3);
    EXPECT_TRUE(l->has_completed_wcrt_lb);
    EXPECT_EQ(l->completed_wcrt_lb.value, 3);
    EXPECT_FALSE(l->wcrt_exact);
    EXPECT_EQ(l->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(l->undecided_reason, "prefix_unverified");

    EXPECT_EQ(c->wcrt.value, 8);
    EXPECT_EQ(c->wcrt_lb.value, 4);
    EXPECT_TRUE(c->has_completed_wcrt_lb);
    EXPECT_EQ(c->completed_wcrt_lb.value, 4);
    EXPECT_FALSE(c->wcrt_exact);
    EXPECT_EQ(c->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(c->undecided_reason, "prefix_unverified");
}

TEST(Stage1SoundnessTest, ZeroDurationCycleDoesNotFalseCertifyOrBreakExactness)
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId l_wait = net.add_place("L_wait", 1);
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId m_ready = net.add_place("M_ready", 1);
    const PlaceId z_place = net.add_place("Z_p", 1);
    net.set_initial_marking(l_wait, 1);
    net.set_initial_marking(z_place, 1);

    const TransitionId z_tick = net.add_transition("Z_tick", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId z_go = net.add_transition("Z_go", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(2, 2), 1, 0, true);
    const TransitionId m_exec = net.add_transition("M_exec", petri::TimeInterval(1, 1), 5, 1, false);

    net.set_pre_arc(z_place, z_tick, 1);
    net.set_post_arc(z_tick, z_place, 1);
    net.set_pre_arc(z_place, z_go, 1);
    net.set_pre_arc(l_wait, z_go, 1);
    net.set_post_arc(z_go, l_ready, 1);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_post_arc(l_exec, m_ready, 1);
    net.set_pre_arc(m_ready, m_exec, 1);

    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    lower::TaskTrace l;
    l.name = "L";
    l.core = 0;
    l.priority = 1;
    l.deadline = 5;
    l.entry_place = l_wait;
    l.all_places = {l_wait, l_ready};
    l.in_flight_places = {l_wait, l_ready};
    l.admitted_places = {l_ready};
    l.all_transitions = {z_go, l_exec};
    l.exec_transitions = {l_exec};
    l.completion_transitions = {l_exec};

    lower::TaskTrace m;
    m.name = "M";
    m.core = 1;
    m.priority = 5;
    m.deadline = 5;
    m.entry_place = m_ready;
    m.all_places = {m_ready};
    m.in_flight_places = {m_ready};
    m.admitted_places = {m_ready};
    m.all_transitions = {m_exec};
    m.exec_transitions = {m_exec};
    m.completion_transitions = {m_exec};

    sys.trace.tasks = {l, m};
    sys.trace.chains.push_back({"c_lm", {"L", "M"}, 5, true});
    sys.trace.rebuild_index();

    engine::ZoneGraph graph;
    const petri::Marking m0 = {1, 0, 0, 1};
    const petri::Marking m1 = {0, 1, 0, 0};
    const petri::Marking m2 = {0, 0, 1, 0};
    const petri::Marking m3 = {0, 0, 0, 0};
    const auto v0 = graph.add_vertex(
        make_exact_state(0, net, m0, {z_tick.index(), z_go.index()}, {{z_tick.index(), 0}, {z_go.index(), 0}}));
    const auto v1 = graph.add_vertex(make_exact_state(1, net, m1, {l_exec.index()}, {{l_exec.index(), 0}}));
    const auto v2 = graph.add_vertex(make_exact_state(2, net, m2, {m_exec.index()}, {{m_exec.index(), 0}}));
    const auto v3 = graph.add_vertex(make_exact_state(3, net, m3, {}, {}));

    // Add a zero-duration cycle v0 -> v0 inside the in-flight subgraph alongside completion edges.
    graph.add_edge(v0, v0, engine::FiringEdge(static_cast<int>(z_tick.index()), 0, 0));
    graph.add_edge(v0, v1, engine::FiringEdge(static_cast<int>(z_go.index()), 0, 0));
    graph.add_edge(v1, v2, engine::FiringEdge(static_cast<int>(l_exec.index()), 2, 2));
    graph.add_edge(v2, v3, engine::FiringEdge(static_cast<int>(m_exec.index()), 1, 1));

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true,
                                     /*wcrt_lb_valid=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    const auto *l_res = find_task(report, "L");
    const auto *c_res = find_chain(report, "c_lm");
    ASSERT_NE(l_res, nullptr);
    ASSERT_NE(c_res, nullptr);

    EXPECT_FALSE(l_res->non_completion_certified);
    EXPECT_TRUE(l_res->wcrt_exact);
    EXPECT_EQ(l_res->wcrt.value, 2);
    EXPECT_EQ(l_res->verdict, verify::DeadlineVerdict::Meets);

    EXPECT_FALSE(c_res->non_completion_certified);
    EXPECT_TRUE(c_res->wcrt_exact);
    EXPECT_EQ(c_res->wcrt.value, 3);
    EXPECT_EQ(c_res->verdict, verify::DeadlineVerdict::Meets);
}

TEST(Stage1SoundnessTest, SmallLpBudgetRetainsBoundsAndReportsUndecidedForTaskAndChain)
{
    // Two alternative preemption branches with identical symbolic upper bound (rem_ub=6):
    // branch 1 (H1) yields LP bound 3 while branch 2 has leaf_ub=6 > 3, forcing a second
    // LP query that hits lp_query_budget=1 and retains the observed bound 3 (4 for [L, M]).
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId l_ready = net.add_place("L_ready", 1);
    const PlaceId h1_ready = net.add_place("H1_ready", 1);
    const PlaceId h2_ready = net.add_place("H2_ready", 1);
    const PlaceId m_ready = net.add_place("M_ready", 1);

    net.set_initial_marking(l_ready, 1);
    net.set_initial_marking(h1_ready, 1);
    net.set_initial_marking(h2_ready, 1);

    const TransitionId h1_exec = net.add_transition("H1_exec", petri::TimeInterval(1, 1), 10, 0, false);
    const TransitionId h2_exec = net.add_transition("H2_exec", petri::TimeInterval(1, 1), 10, 0, false);
    const TransitionId l_exec = net.add_transition("L_exec", petri::TimeInterval(2, 2), 1, 0, true);
    const TransitionId m_exec = net.add_transition("M_exec", petri::TimeInterval(1, 1), 5, 1, false);

    net.set_pre_arc(h1_ready, h1_exec, 1);
    net.set_pre_arc(h2_ready, h2_exec, 1);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_post_arc(l_exec, m_ready, 1);
    net.set_pre_arc(m_ready, m_exec, 1);
    net.set_core_parallelism(0, 1);
    net.set_core_parallelism(1, 1);

    auto make_task = [&](const std::string &name, int core, int prio, int deadline, PlaceId ready, TransitionId exec) {
        lower::TaskTrace tr;
        tr.name = name;
        tr.core = core;
        tr.priority = prio;
        tr.deadline = deadline;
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
        make_task("H1", 0, 10, 10, h1_ready, h1_exec),
        make_task("H2", 0, 10, 10, h2_ready, h2_exec),
        make_task("L", 0, 1, 10, l_ready, l_exec),
        make_task("M", 1, 5, 10, m_ready, m_exec),
    };
    sys.trace.chains.push_back({"c_lm", {"L", "M"}, 10, true});
    sys.trace.rebuild_index();

    engine::ZoneGraph graph;
    const petri::Marking m0 = {1, 1, 1, 0};
    const petri::Marking m1 = {1, 0, 1, 0};
    const petri::Marking m2 = {1, 0, 0, 0};
    const petri::Marking m3 = {0, 0, 0, 1};
    const petri::Marking m4 = {0, 0, 0, 0};

    const auto v0 = graph.add_vertex(make_exact_state(
        0, net, m0, {h1_exec.index()}, {{h1_exec.index(), 0}, {h2_exec.index(), 0}, {l_exec.index(), 0}}));
    const auto v1a =
        graph.add_vertex(make_exact_state(1, net, m1, {h2_exec.index()}, {{h2_exec.index(), 0}, {l_exec.index(), 0}}));
    const auto v1b =
        graph.add_vertex(make_exact_state(2, net, m1, {h2_exec.index()}, {{h2_exec.index(), 0}, {l_exec.index(), 0}}));
    const auto v2 = graph.add_vertex(make_exact_state(3, net, m2, {l_exec.index()}, {{l_exec.index(), 0}}));
    const auto v3 = graph.add_vertex(make_exact_state(4, net, m3, {m_exec.index()}, {{m_exec.index(), 0}}));
    const auto v4 = graph.add_vertex(make_exact_state(5, net, m4, {}, {}));

    // Two branches with inflated symbolic dwell_max=3 on both v0->v1a and v0->v1b while LP stays
    // 1+1+2=4. Branch 1 (v1a) evaluates first (setting verified_lb=4) and v1b (leaf_ub=6 > 4)
    // hits lp_query_budget=1.
    auto make_edge = [](TransitionId tid, int fmin, int fmax, int dmin, int dmax) {
        engine::FiringEdge e(static_cast<int>(tid.index()), fmin, fmax);
        e.dwell_min = dmin;
        e.dwell_max = dmax;
        return e;
    };
    graph.add_edge(v0, v1a, make_edge(h1_exec, 1, 3, 1, 3));
    graph.add_edge(v0, v1b, make_edge(h1_exec, 1, 3, 1, 3));
    graph.add_edge(v1a, v2, make_edge(h2_exec, 1, 1, 1, 1));
    graph.add_edge(v1b, v2, make_edge(h2_exec, 1, 1, 1, 1));
    graph.add_edge(v2, v3, make_edge(l_exec, 2, 2, 2, 2));
    graph.add_edge(v3, v4, make_edge(m_exec, 1, 1, 1, 1));

    verify::MetricsAnalyzer analyzer(graph, net, v0, &sys.trace, /*exact=*/true,
                                     /*wcrt_lb_valid=*/true);
    analyzer.set_lp_query_budget(1);
    const verify::MetricsReport report = analyzer.analyze();

    const auto *l = find_task(report, "L");
    const auto *c = find_chain(report, "c_lm");
    ASSERT_NE(l, nullptr);
    ASSERT_NE(c, nullptr);

    EXPECT_FALSE(l->wcrt_exact);
    EXPECT_TRUE(l->wcrt.infinite);
    EXPECT_TRUE(l->has_completed_wcrt_lb);
    EXPECT_EQ(l->completed_wcrt_lb.value, 4);
    EXPECT_EQ(l->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(l->wcrt_evidence, "undecided");
    EXPECT_EQ(l->undecided_reason, "budget_exhausted");

    EXPECT_FALSE(c->wcrt_exact);
    EXPECT_TRUE(c->wcrt.infinite);
    EXPECT_TRUE(c->has_completed_wcrt_lb);
    EXPECT_EQ(c->completed_wcrt_lb.value, 5);
    EXPECT_EQ(c->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(c->wcrt_evidence, "undecided");
    EXPECT_EQ(c->undecided_reason, "budget_exhausted");
}

TEST(Stage1SoundnessTest, SeparatedCompletedLbVsNonCompletionCertificate)
{
    // Task A [1,1] completes first and releases L via XOR branch onto either a finite
    // completion path (L finishes in 2 ticks -> completed_wcrt_lb=2) or a starvation path
    // where periodic H [2,2], period 2 keeps L pending forever (non_completion_certified=true).
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "start": ["A"],
      "periodic": [{"task": "H", "period": 2, "offset": 5, "jitter": 0}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "B_ok", "type": "task", "core": 0, "priority": 5, "time": [[1, 1]]},
      {"id": "B_bad", "type": "task", "core": 0, "priority": 5, "time": [[3, 3]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 2, "time": [[2, 2]]},
      {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 5, "time": [[2, 2]]}
    ],
    "edges": [
      {"source": "A", "target": "B_ok", "kind": "branch"},
      {"source": "A", "target": "B_bad", "kind": "branch"},
      {"source": "B_ok", "target": "L"},
      {"source": "B_bad", "target": "L"}
    ]
  })";

    const auto wf = run_json_string(json);
    ASSERT_TRUE(wf.report.has_value());
    const auto *l = find_task(*wf.report, "L");
    ASSERT_NE(l, nullptr);
    EXPECT_TRUE(l->non_completion_certified);
    EXPECT_TRUE(l->wcrt.infinite);
    EXPECT_FALSE(l->has_completed_wcrt_ub);
    EXPECT_EQ(l->verdict, verify::DeadlineVerdict::Misses);
    EXPECT_EQ(l->wcrt_evidence, "non_completion_certificate");
    ASSERT_TRUE(l->non_completion_certificate.has_value());
    EXPECT_NEAR(l->non_completion_certificate->cycle_duration, 2.0, 1e-6);
    EXPECT_TRUE(l->has_completed_wcrt_lb);
    EXPECT_EQ(l->completed_wcrt_lb.value, 2);

    const std::string metrics_json_str = io::format_metrics_json(*wf.report);
    const nlohmann::json metrics_json = nlohmann::json::parse(metrics_json_str);
    bool found_l = false;
    for (const auto &t : metrics_json.at("tasks"))
    {
        if (t.at("name") == "L")
        {
            found_l = true;
            EXPECT_TRUE(t.at("wcrt").is_null());
            EXPECT_EQ(t.at("completed_wcrt_lb"), 2);
            EXPECT_TRUE(t.at("completed_wcrt_ub").is_null());
            EXPECT_TRUE(t.at("non_completion_certified").get<bool>());
            EXPECT_EQ(t.at("wcrt_evidence"), "non_completion_certificate");
            EXPECT_TRUE(t.contains("non_completion_certificate"));
        }
    }
    EXPECT_TRUE(found_l);
}

} // namespace
