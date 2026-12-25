#include <gtest/gtest.h>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "engine/explorer.h"
#include "engine/state_class.h"
#include "io/dot_writers.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "passes/probes.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;

std::multiset<int> out_edge_transitions(const engine::ZoneGraph &graph, engine::SCVertex v)
{
    std::multiset<int> transitions;
    for (const auto &rec : graph.out_edges(v))
    {
        transitions.insert(rec.weight.transition_id);
    }
    return transitions;
}

petri::Net make_two_independent_transitions_net()
{
    petri::Net net;
    const PlaceId left_in = net.add_place("left_in", 1);
    const PlaceId right_in = net.add_place("right_in", 1);
    const PlaceId left_done = net.add_place("left_done", 1);
    const PlaceId right_done = net.add_place("right_done", 1);
    net.set_initial_marking(left_in, 1);
    net.set_initial_marking(right_in, 1);

    const TransitionId left = net.add_transition("left", petri::TimeInterval(0, 2), kInfTime, kControlCore);
    const TransitionId right = net.add_transition("right", petri::TimeInterval(0, 2), kInfTime, kControlCore);
    net.set_pre_arc(left_in, left, 1);
    net.set_post_arc(left, left_done, 1);
    net.set_pre_arc(right_in, right, 1);
    net.set_post_arc(right, right_done, 1);
    return net;
}

petri::Net make_same_core_priority_net()
{
    petri::Net net;
    const PlaceId input = net.add_place("input", 2);
    net.set_initial_marking(input, 1);

    const TransitionId low = net.add_transition("low", petri::TimeInterval(0, 5), 1, 0, true);
    const TransitionId high = net.add_transition("high", petri::TimeInterval(3, 3), 9, 0, false);
    net.set_pre_arc(input, low, 1);
    net.set_post_arc(low, input, 1);
    net.set_pre_arc(input, high, 1);
    net.set_post_arc(high, input, 1);
    return net;
}

petri::Net make_persistent_survivor_net()
{
    petri::Net net;
    const PlaceId trigger_in = net.add_place("trigger_in", 1);
    const PlaceId survivor_in = net.add_place("survivor_in", 1);
    const PlaceId trigger_done = net.add_place("trigger_done", 1);
    const PlaceId survivor_done = net.add_place("survivor_done", 1);
    net.set_initial_marking(trigger_in, 1);
    net.set_initial_marking(survivor_in, 1);

    const TransitionId trigger = net.add_transition("trigger", petri::TimeInterval(2, 2), kInfTime, kControlCore);
    const TransitionId survivor = net.add_transition("survivor", petri::TimeInterval(0, 5), kInfTime, kControlCore);
    net.set_pre_arc(trigger_in, trigger, 1);
    net.set_post_arc(trigger, trigger_done, 1);
    net.set_pre_arc(survivor_in, survivor, 1);
    net.set_post_arc(survivor, survivor_done, 1);
    return net;
}

petri::Net make_resume_net()
{
    petri::Net net;
    const PlaceId low_in = net.add_place("low_in", 1);
    const PlaceId high_in = net.add_place("high_in", 1);
    const PlaceId low_done = net.add_place("low_done", 1);
    const PlaceId high_done = net.add_place("high_done", 1);
    net.set_initial_marking(low_in, 1);
    net.set_initial_marking(high_in, 1);

    const TransitionId low = net.add_transition("low", petri::TimeInterval(0, 8), 1, 0, true);
    const TransitionId high = net.add_transition("high", petri::TimeInterval(0, 3), 9, 0, false);
    net.set_pre_arc(low_in, low, 1);
    net.set_post_arc(low, low_done, 1);
    net.set_pre_arc(high_in, high, 1);
    net.set_post_arc(high, high_done, 1);
    return net;
}

lower::LoweredSystem make_preemption_metrics_net()
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId low_entry = net.add_place("Lentry", 1);
    const PlaceId low_exit = net.add_place("Lexit", 1);
    const PlaceId low_done = net.add_place("Ldone", 1);
    const PlaceId high_entry = net.add_place("Hentry", 1);
    const PlaceId high_exit = net.add_place("Hexit", 1);
    const PlaceId high_done = net.add_place("Hdone", 1);
    net.set_initial_marking(low_entry, 1);
    net.set_initial_marking(high_entry, 1);

    const TransitionId low_exec = net.add_transition("Lexec", petri::TimeInterval(0, 8), 1, 0, true);
    const TransitionId high_exec = net.add_transition("Hexec", petri::TimeInterval(0, 3), 9, 0, false);
    const TransitionId low_consume = net.add_transition("Lconsume", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const TransitionId high_consume = net.add_transition("Hconsume", petri::TimeInterval(0, 0), 0, kControlCore, false);

    net.set_pre_arc(low_entry, low_exec, 1);
    net.set_post_arc(low_exec, low_exit, 1);
    net.set_pre_arc(low_exit, low_consume, 1);
    net.set_post_arc(low_consume, low_done, 1);
    net.set_pre_arc(high_entry, high_exec, 1);
    net.set_post_arc(high_exec, high_exit, 1);
    net.set_pre_arc(high_exit, high_consume, 1);
    net.set_post_arc(high_consume, high_done, 1);

    lower::TaskTrace h;
    h.name = "H";
    h.core = 0;
    h.priority = 9;
    h.wcet = 3;
    h.bcet = 0;
    h.entry_place = high_entry;
    h.exit_place = high_exit;
    h.all_places = {high_entry, high_exit};
    h.in_flight_places = {high_entry};
    h.all_transitions = {high_exec};
    h.exec_transitions = {high_exec};
    h.completion_transitions = {high_exec};

    lower::TaskTrace l;
    l.name = "L";
    l.core = 0;
    l.priority = 1;
    l.wcet = 8;
    l.bcet = 0;
    l.entry_place = low_entry;
    l.exit_place = low_exit;
    l.all_places = {low_entry, low_exit};
    l.in_flight_places = {low_entry};
    l.all_transitions = {low_exec};
    l.exec_transitions = {low_exec};
    l.completion_transitions = {low_exec};

    sys.trace.tasks = {h, l};
    sys.trace.node_spans["H"] = {NetNodeRef::of(high_entry), NetNodeRef::of(high_exit)};
    sys.trace.node_spans["L"] = {NetNodeRef::of(low_entry), NetNodeRef::of(low_exit)};
    sys.trace.rebuild_index();
    return sys;
}

petri::Net make_newly_enabled_siblings_net()
{
    petri::Net net;
    const PlaceId input = net.add_place("input", 1);
    const PlaceId shared = net.add_place("shared", 2);
    const PlaceId left_done = net.add_place("left_done", 1);
    const PlaceId right_done = net.add_place("right_done", 1);
    net.set_initial_marking(input, 1);

    const TransitionId trigger = net.add_transition("trigger", petri::TimeInterval(0, 0), kInfTime, kControlCore);
    const TransitionId left = net.add_transition("left", petri::TimeInterval(0, 4), kInfTime, kControlCore);
    const TransitionId right = net.add_transition("right", petri::TimeInterval(0, 6), kInfTime, kControlCore);
    net.set_pre_arc(input, trigger, 1);
    net.set_post_arc(trigger, shared, 2);
    net.set_pre_arc(shared, left, 1);
    net.set_post_arc(left, left_done, 1);
    net.set_pre_arc(shared, right, 1);
    net.set_post_arc(right, right_done, 1);
    return net;
}

petri::Net make_same_core_equal_priority_net()
{
    petri::Net net;
    const PlaceId a_in = net.add_place("a_in", 1);
    const PlaceId b_in = net.add_place("b_in", 1);
    const PlaceId a_done = net.add_place("a_done", 1);
    const PlaceId b_done = net.add_place("b_done", 1);
    net.set_initial_marking(a_in, 1);
    net.set_initial_marking(b_in, 1);

    const TransitionId a_exec = net.add_transition("a_exec", petri::TimeInterval(1, 2), 5, 0, true);
    const TransitionId b_exec = net.add_transition("b_exec", petri::TimeInterval(1, 2), 5, 0, true);
    net.set_pre_arc(a_in, a_exec, 1);
    net.set_post_arc(a_exec, a_done, 1);
    net.set_pre_arc(b_in, b_exec, 1);
    net.set_post_arc(b_exec, b_done, 1);
    return net;
}

void expect_time_value_equal(const verify::TimeValue &projected, const verify::TimeValue &kept,
                             const std::string &label)
{
    EXPECT_EQ(projected.infinite, kept.infinite) << label;
    if (!projected.infinite && !kept.infinite)
    {
        EXPECT_EQ(projected.value, kept.value) << label;
    }
}

} // namespace

TEST(DbmTest, FutureRemovesOnlyUnfrozenUpperBounds)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, -2);
    dbm.set_constraint(1, 0, 5);
    dbm.set_constraint(0, 2, -4);
    dbm.set_constraint(2, 0, 7);
    dbm.minimize();
    dbm.freeze_clock(2);

    engine::reset_dbm_instrumentation();
    dbm.future();

    EXPECT_EQ(dbm.get_constraint(1, 0), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(0, 1), -2);
    EXPECT_EQ(dbm.get_constraint(2, 0), 7);
    EXPECT_EQ(dbm.get_constraint(0, 2), -4);
    EXPECT_EQ(dbm.get_constraint(1, 2), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(2, 1), 5);
    EXPECT_EQ(engine::get_dbm_instrumentation().minimize_calls, 0u);

    engine::DBM minimized = dbm;
    minimized.minimize();
    EXPECT_EQ(dbm, minimized);
}

TEST(DbmTest, ConstrainUpperBoundTightensInfiniteAndFiniteBounds)
{
    engine::DBM dbm(2);
    EXPECT_EQ(dbm.get_constraint(1, 0), engine::INF_TIME);

    dbm.constrain_upper_bound(1, 9);
    EXPECT_EQ(dbm.get_constraint(1, 0), 9);
    dbm.constrain_upper_bound(1, 7);
    EXPECT_EQ(dbm.get_constraint(1, 0), 7);
    dbm.constrain_upper_bound(1, 8);
    EXPECT_EQ(dbm.get_constraint(1, 0), 7);
    dbm.constrain_upper_bound(1, engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(1, 0), 7);
}

TEST(DbmTest, SynchronizeClocksForcesPairwiseEquality)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, -2);
    dbm.set_constraint(1, 0, 5);
    dbm.set_constraint(0, 2, -4);
    dbm.set_constraint(2, 0, 7);

    dbm.synchronize_clocks({1, 2});

    EXPECT_EQ(dbm.get_constraint(1, 2), 0);
    EXPECT_EQ(dbm.get_constraint(2, 1), 0);
}

TEST(DbmTest, IncludedInDetectsZoneSubset)
{
    engine::DBM tight(2);
    tight.set_constraint(0, 1, -2);
    tight.set_constraint(1, 0, 4);
    tight.minimize();

    engine::DBM loose(2);
    loose.set_constraint(0, 1, -1);
    loose.set_constraint(1, 0, 6);
    loose.minimize();

    EXPECT_TRUE(tight.included_in(loose));
    EXPECT_FALSE(loose.included_in(tight));
}

TEST(PtpnAnalysisTest, InitialClassPinsEveryClockToZero)
{
    const petri::Net net = make_newly_enabled_siblings_net();
    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();

    ASSERT_TRUE(initial.has_exec_clock(0));
    const std::size_t idx = static_cast<std::size_t>(initial.exec_index(0));
    EXPECT_EQ(initial.zone.get_constraint(0, idx), 0);
    EXPECT_EQ(initial.zone.get_constraint(idx, 0), 0);
}

TEST(PtpnAnalysisTest, BranchesOverEveryFirableTransition)
{
    const petri::Net net = make_two_independent_transitions_net();
    engine::StateClassExplorer graph(net);
    graph.build(64);

    const auto transitions = out_edge_transitions(graph.graph(), graph.initial_vertex());
    EXPECT_EQ(transitions.count(0), 1u);
    EXPECT_EQ(transitions.count(1), 1u);
}

TEST(PtpnAnalysisTest, PriorityFilterFiresHighPriorityNotEarliest)
{
    const petri::Net net = make_same_core_priority_net();
    engine::StateClassExplorer graph(net);
    graph.build(64);

    const engine::StateClass initial = graph.graph().vertex(graph.initial_vertex());
    EXPECT_EQ(initial.priority_enabled, (engine::TransitionSet{1}));
    EXPECT_EQ(initial.suspended, (engine::TransitionSet{0}));

    const auto transitions = out_edge_transitions(graph.graph(), graph.initial_vertex());
    EXPECT_EQ(transitions.count(1), 1u);
    EXPECT_EQ(transitions.count(0), 0u);
}

TEST(PtpnAnalysisTest, ControlTransitionsAreAlsoPriorityFiltered)
{
    petri::Net net;
    const PlaceId low_in = net.add_place("low_in", 1);
    const PlaceId high_in = net.add_place("high_in", 1);
    const PlaceId low_done = net.add_place("low_done", 1);
    const PlaceId high_done = net.add_place("high_done", 1);
    net.set_initial_marking(low_in, 1);
    net.set_initial_marking(high_in, 1);

    const TransitionId low_ctrl = net.add_transition("low_ctrl", petri::TimeInterval(0, 0), 0, kControlCore);
    const TransitionId high_ctrl = net.add_transition("high_ctrl", petri::TimeInterval(0, 0), 1, kControlCore);
    net.set_pre_arc(low_in, low_ctrl, 1);
    net.set_post_arc(low_ctrl, low_done, 1);
    net.set_pre_arc(high_in, high_ctrl, 1);
    net.set_post_arc(high_ctrl, high_done, 1);

    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();
    EXPECT_EQ(initial.priority_enabled, (engine::TransitionSet{1}));
}

TEST(PtpnAnalysisTest, CoreCapacityOneEnumeratesEveryTieResolution)
{
    petri::Net net = make_same_core_equal_priority_net();
    net.set_core_parallelism(0, 1);

    engine::StateClassExplorer graph(net);
    const std::vector<engine::StateClass> initials = graph.compute_initial_classes();

    ASSERT_EQ(initials.size(), 2u);
    std::set<engine::TransitionSet> branches;
    for (const engine::StateClass &initial : initials)
    {
        branches.insert(initial.priority_enabled);
        EXPECT_EQ(initial.suspended.size(), 1u);
        EXPECT_EQ(initial.priority_enabled.size() + initial.suspended.size(), initial.struct_enabled.size());
    }
    EXPECT_EQ(branches.count(engine::TransitionSet{0}), 1u);
    EXPECT_EQ(branches.count(engine::TransitionSet{1}), 1u);

    EXPECT_THROW(static_cast<void>(graph.compute_initial_class()), std::runtime_error);
}

TEST(PtpnAnalysisTest, CoreCapacityTwoAllowsParallelExecution)
{
    petri::Net net = make_same_core_equal_priority_net();
    net.set_core_parallelism(0, 2);

    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();
    EXPECT_EQ(initial.priority_enabled, (engine::TransitionSet{0, 1}));
    EXPECT_TRUE(initial.suspended.empty());
}

TEST(PtpnAnalysisTest, CoreCapacityTwoFillsSecondSlotWithLowerPriority)
{
    petri::Net net = make_same_core_priority_net();
    net.set_core_parallelism(0, 2);

    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();
    EXPECT_EQ(initial.priority_enabled, (engine::TransitionSet{0, 1}));
    EXPECT_TRUE(initial.suspended.empty());
}

TEST(PtpnAnalysisTest, BuildKeepsEveryInitialTieResolution)
{
    petri::Net net = make_same_core_equal_priority_net();
    net.set_core_parallelism(0, 1);

    engine::StateClassExplorer graph(net);
    graph.build(256);
    EXPECT_GE(graph.statistics().total_states, 2u);
}

TEST(PtpnAnalysisTest, SuspendedTransitionFreezesExecAndRunsSuspensionClock)
{
    const petri::Net net = make_same_core_priority_net();
    engine::StateClassExplorer graph(net);
    graph.set_suspension_clock_projection(false);
    const engine::StateClass initial = graph.compute_initial_class();
    const engine::StateClass elapsed = graph.time_elapse(initial);

    ASSERT_TRUE(elapsed.has_exec_clock(0));
    ASSERT_TRUE(elapsed.has_susp_clock(0));
    ASSERT_TRUE(elapsed.has_exec_clock(1));

    const std::size_t low_exec = static_cast<std::size_t>(elapsed.exec_index(0));
    const std::size_t low_susp = static_cast<std::size_t>(elapsed.susp_index(0));
    const std::size_t high_exec = static_cast<std::size_t>(elapsed.exec_index(1));

    EXPECT_EQ(elapsed.zone.get_constraint(low_exec, 0), 0);
    EXPECT_EQ(elapsed.zone.get_constraint(high_exec, 0), 3);
    EXPECT_EQ(elapsed.zone.get_constraint(low_susp, 0), 3);
}

TEST(PtpnAnalysisTest, PersistentTransitionKeepsAccumulatedClock)
{
    const petri::Net net = make_persistent_survivor_net();
    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();
    const engine::StateClass elapsed = graph.time_elapse(initial);

    engine::StateClass successor;
    ASSERT_TRUE(graph.fire(elapsed, 0, successor));

    ASSERT_TRUE(engine::contains(successor.struct_enabled, 1));
    ASSERT_TRUE(successor.has_exec_clock(1));
    const std::size_t survivor = static_cast<std::size_t>(successor.exec_index(1));
    EXPECT_EQ(successor.zone.get_constraint(0, survivor), -2);
}

TEST(PtpnAnalysisTest, ResumedTransitionDropsSuspensionKeepsExec)
{
    const petri::Net net = make_resume_net();
    engine::StateClassExplorer graph(net);
    graph.set_suspension_clock_projection(false);
    const engine::StateClass initial = graph.compute_initial_class();

    ASSERT_EQ(initial.priority_enabled, (engine::TransitionSet{1}));
    ASSERT_EQ(initial.suspended, (engine::TransitionSet{0}));

    const engine::StateClass elapsed = graph.time_elapse(initial);
    engine::StateClass successor;
    ASSERT_TRUE(graph.fire(elapsed, 1, successor));

    EXPECT_EQ(successor.priority_enabled, (engine::TransitionSet{0}));
    EXPECT_TRUE(successor.suspended.empty());
    EXPECT_TRUE(successor.has_exec_clock(0));
    EXPECT_FALSE(successor.has_susp_clock(0));
}

TEST(PtpnAnalysisTest, SuspensionClockProjectionPreservesMetrics)
{
    const auto sys = make_preemption_metrics_net();

    engine::StateClassExplorer projected(sys.net);
    ASSERT_TRUE(projected.suspension_clock_projection());
    projected.build(1000);

    engine::StateClassExplorer kept(sys.net);
    kept.set_suspension_clock_projection(false);
    kept.build(1000);

    ASSERT_FALSE(projected.statistics().truncated);
    ASSERT_FALSE(kept.statistics().truncated);
    EXPECT_LE(projected.statistics().total_states, kept.statistics().total_states);

    const engine::StateClass projected_initial = projected.graph().vertex(projected.initial_vertex());
    const engine::StateClass kept_initial = kept.graph().vertex(kept.initial_vertex());
    EXPECT_EQ(projected_initial.suspended, (engine::TransitionSet{0}));
    EXPECT_EQ(kept_initial.suspended, (engine::TransitionSet{0}));
    EXPECT_FALSE(projected_initial.has_susp_clock(0));
    EXPECT_TRUE(kept_initial.has_susp_clock(0));
    for (const engine::ClockVar &var : projected_initial.clock_vars)
    {
        EXPECT_NE(var.kind, engine::ClockKind::Suspension);
    }

    verify::MetricsAnalyzer projected_analyzer(projected.graph(), sys.net, projected.initial_vertex(), &sys.trace,
                                               /*exact=*/true);
    const verify::MetricsReport p = projected_analyzer.analyze();
    verify::MetricsAnalyzer kept_analyzer(kept.graph(), sys.net, kept.initial_vertex(), &sys.trace,
                                          /*exact=*/true);
    const verify::MetricsReport k = kept_analyzer.analyze();

    EXPECT_LE(p.states, k.states);
    EXPECT_EQ(p.bounded, k.bounded);
    EXPECT_EQ(p.schedulable, k.schedulable);
    EXPECT_EQ(p.deadlock_states.size(), k.deadlock_states.size());
    ASSERT_EQ(p.tasks.size(), k.tasks.size());
    ASSERT_EQ(p.tasks.size(), 2u);

    for (std::size_t i = 0; i < p.tasks.size(); ++i)
    {
        const verify::TaskMetrics &a = p.tasks[i];
        const verify::TaskMetrics &b = k.tasks[i];
        SCOPED_TRACE(a.name);
        EXPECT_EQ(a.core, b.core);
        EXPECT_EQ(a.priority, b.priority);
        EXPECT_EQ(a.wcet, b.wcet);
        EXPECT_EQ(a.bcet, b.bcet);
        EXPECT_EQ(a.period, b.period);
        EXPECT_EQ(a.deadline, b.deadline);
        EXPECT_EQ(a.observed, b.observed);
        EXPECT_EQ(a.activations, b.activations);
        expect_time_value_equal(a.wcrt, b.wcrt, "wcrt");
        expect_time_value_equal(a.wcrt_lb, b.wcrt_lb, "wcrt_lb");
        EXPECT_EQ(a.wcrt_interval_tight, b.wcrt_interval_tight);
        expect_time_value_equal(a.bcrt, b.bcrt, "bcrt");
        expect_time_value_equal(a.jitter, b.jitter, "jitter");
        expect_time_value_equal(a.worst_interference, b.worst_interference, "worst_interference");
        expect_time_value_equal(a.worst_blocking, b.worst_blocking, "worst_blocking");
        expect_time_value_equal(a.worst_spin_wait, b.worst_spin_wait, "worst_spin_wait");
        expect_time_value_equal(a.slack, b.slack, "slack");
        EXPECT_EQ(a.deadline_missed, b.deadline_missed);
        EXPECT_EQ(a.local_deadlock, b.local_deadlock);
        EXPECT_EQ(a.local_deadlock_scc_size, b.local_deadlock_scc_size);
        EXPECT_EQ(a.max_preemptions, b.max_preemptions);
        EXPECT_EQ(a.max_in_flight, b.max_in_flight);
        EXPECT_EQ(a.jobs_per_hyperperiod, b.jobs_per_hyperperiod);
    }
}

TEST(PtpnAnalysisTest, FixedPriorityObservationClosesOnlyTheSelectedZone)
{
    const auto sys = make_preemption_metrics_net();
    engine::ExplorationConfig cfg;
    cfg.completion_observation = true;
    engine::StateClassExplorer graph(sys.net, cfg, std::make_unique<engine::DefaultPtpnRule>(),
                                     passes::build_job_probes(sys.net, sys.trace));
    ASSERT_TRUE(graph.observation_active());

    engine::reset_dbm_instrumentation();
    const engine::StateClass initial = graph.compute_initial_class();
    EXPECT_LE(engine::get_dbm_instrumentation().minimize_calls, 1u);
    ASSERT_GT(initial.release_index(0), 0);
    ASSERT_GT(initial.release_index(1), 0);

    const engine::StateClass elapsed = graph.time_elapse(initial);
    engine::reset_dbm_instrumentation();
    engine::StateClass successor;
    ASSERT_TRUE(graph.fire(elapsed, 1, successor));
    EXPECT_LE(engine::get_dbm_instrumentation().minimize_calls, 1u);
    EXPECT_LT(successor.release_index(0), 0);
    ASSERT_GT(successor.release_index(1), 0);
    EXPECT_EQ(successor.zone.get_constraint(static_cast<std::size_t>(successor.release_index(1)), 0), 3);
}

TEST(PtpnAnalysisTest, NewlyEnabledTransitionsResetToZero)
{
    const petri::Net net = make_newly_enabled_siblings_net();
    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();
    const engine::StateClass elapsed = graph.time_elapse(initial);

    engine::StateClass successor;
    ASSERT_TRUE(graph.fire(elapsed, 0, successor));

    ASSERT_TRUE(successor.has_exec_clock(1));
    ASSERT_TRUE(successor.has_exec_clock(2));
    const std::size_t left = static_cast<std::size_t>(successor.exec_index(1));
    const std::size_t right = static_cast<std::size_t>(successor.exec_index(2));
    EXPECT_EQ(successor.zone.get_constraint(0, left), 0);
    EXPECT_EQ(successor.zone.get_constraint(0, right), 0);
}

TEST(PtpnAnalysisTest, BuildTerminatesAndCountsStates)
{
    const petri::Net net = make_persistent_survivor_net();
    engine::StateClassExplorer graph(net);
    const std::size_t states = graph.build(64);

    EXPECT_GE(states, 1u);
    EXPECT_FALSE(graph.statistics().truncated);
    EXPECT_EQ(states, graph.statistics().total_states);
}

TEST(PtpnAnalysisTest, NamedDumpIncludesPlaceAndClockLabels)
{
    const petri::Net net = make_same_core_priority_net();
    engine::StateClassExplorer graph(net);
    const engine::StateClass initial = graph.compute_initial_class();

    const std::string dump = io::format_scg_state_dump(initial, net);
    EXPECT_NE(dump.find("input"), std::string::npos);
    EXPECT_NE(dump.find("E_pri"), std::string::npos);
    EXPECT_NE(dump.find("h(T1)"), std::string::npos);
}
