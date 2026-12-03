#include <fstream>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

#include "engine/explorer.h"
#include "io/json_writers.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;

lower::LoweredSystem make_periodic_task_net()
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId period = net.add_place("A_period", 1);
    const PlaceId entry = net.add_place("Aentry", 1);
    const PlaceId ready = net.add_place("Aready", 1);
    const PlaceId mid1 = net.add_place("Amid1", 1);
    const PlaceId mid2 = net.add_place("Amid2", 1);
    const PlaceId exit = net.add_place("Aexit", 1);
    net.set_initial_marking(period, 1);
    net.set_initial_marking(entry, 1);

    const TransitionId fire = net.add_transition("A_fire", petri::TimeInterval(50, 50), 0, kControlCore, false);
    net.set_pre_arc(period, fire, 1);
    net.set_post_arc(fire, period, 1);
    net.set_post_arc(fire, entry, 1);

    const TransitionId get_core = net.add_transition("Aget_core", petri::TimeInterval(0, 0), 1, 0, true);
    const TransitionId exec1 = net.add_transition("Aexec1", petri::TimeInterval(2, 3), 1, 0, true);
    const TransitionId exec2 = net.add_transition("Aexec2", petri::TimeInterval(4, 5), 1, 0, true);
    const TransitionId exec3 = net.add_transition("Aexec3", petri::TimeInterval(1, 2), 1, 0, true);
    const TransitionId consume = net.add_transition("Aconsume", petri::TimeInterval(0, 0), 0, kControlCore, false);

    net.set_pre_arc(entry, get_core, 1);
    net.set_post_arc(get_core, ready, 1);
    net.set_pre_arc(ready, exec1, 1);
    net.set_post_arc(exec1, mid1, 1);
    net.set_pre_arc(mid1, exec2, 1);
    net.set_post_arc(exec2, mid2, 1);
    net.set_pre_arc(mid2, exec3, 1);
    net.set_post_arc(exec3, exit, 1);
    net.set_pre_arc(exit, consume, 1);

    net.set_core_parallelism(0, 1);

    lower::TaskTrace task;
    task.name = "A";
    task.core = 0;
    task.priority = 1;
    task.wcet = 3 + 5 + 2;
    task.bcet = 2 + 4 + 1;
    task.period = 50;
    task.deadline = 50;
    task.entry_place = entry;
    task.exit_place = exit;
    task.periodic_transition = fire;
    task.period_place = period;
    task.all_places = {entry, ready, mid1, mid2, exit};
    task.in_flight_places = {entry, ready, mid1, mid2};
    task.admitted_places = {ready, mid1, mid2};
    task.all_transitions = {get_core, exec1, exec2, exec3};
    task.exec_transitions = {exec1, exec2, exec3};
    task.completion_transitions = {exec3};
    sys.trace.tasks.push_back(std::move(task));
    sys.trace.node_spans["A"] = {NetNodeRef::of(entry), NetNodeRef::of(exit)};
    sys.trace.rebuild_index();
    return sys;
}

verify::MetricsReport analyze(const engine::StateClassExplorer &graph, const lower::LoweredSystem &sys, bool exact)
{
    verify::MetricsAnalyzer analyzer(graph.graph(), sys.net, graph.initial_vertex(), &sys.trace, exact);
    return analyzer.analyze();
}

TEST(TimeHorizonTest, LargeHorizonReproducesExhaustiveWcrt)
{
    const auto sys = make_periodic_task_net();

    engine::StateClassExplorer exhaustive(sys.net);
    const std::size_t exhaustive_states = exhaustive.build(10000);
    const auto exhaustive_report = analyze(exhaustive, sys, /*exact=*/true);
    ASSERT_EQ(exhaustive_report.tasks.size(), 1u);
    ASSERT_FALSE(exhaustive.statistics().truncated);
    const auto &baseline = exhaustive_report.tasks.front();
    EXPECT_EQ(baseline.wcrt.value, 10);
    EXPECT_EQ(baseline.wcrt_lb.value, 10);
    EXPECT_FALSE(baseline.wcrt.infinite);

    engine::StateClassExplorer bounded(sys.net);
    bounded.set_time_horizon(1000);
    const std::size_t bounded_states = bounded.build(10000);
    const auto &stats = bounded.statistics();
    EXPECT_FALSE(stats.truncated);
    EXPECT_FALSE(stats.horizon_truncated);
    EXPECT_EQ(stats.horizon_pruned_states, 0u);
    EXPECT_EQ(bounded_states, exhaustive_states);
    EXPECT_EQ(stats.total_transitions, exhaustive.statistics().total_transitions);

    verify::MetricsAnalyzer analyzer(bounded.graph(), sys.net, bounded.initial_vertex(), &sys.trace,
                                     /*exact=*/true);
    verify::HorizonInfo info;
    info.enabled = true;
    info.bound = 1000;
    info.truncated = stats.horizon_truncated;
    info.pruned_states = stats.horizon_pruned_states;
    analyzer.set_horizon_info(info);
    const auto bounded_report = analyzer.analyze();
    ASSERT_EQ(bounded_report.tasks.size(), 1u);
    const auto &observed = bounded_report.tasks.front();
    EXPECT_TRUE(bounded_report.exact);
    EXPECT_TRUE(bounded_report.deadlock_analysis_certified);
    EXPECT_EQ(observed.wcrt.value, baseline.wcrt.value);
    EXPECT_EQ(observed.wcrt_lb.value, baseline.wcrt_lb.value);
    EXPECT_EQ(observed.bcrt.value, baseline.bcrt.value);
    EXPECT_EQ(observed.wcrt_interval_tight, baseline.wcrt_interval_tight);
}

TEST(TimeHorizonTest, SmallHorizonReportsTruncationInsteadOfExactness)
{
    const auto sys = make_periodic_task_net();

    engine::StateClassExplorer exhaustive(sys.net);
    exhaustive.build(10000);
    const auto exhaustive_report = analyze(exhaustive, sys, /*exact=*/true);
    const auto &baseline = exhaustive_report.tasks.front();
    ASSERT_EQ(baseline.wcrt.value, 10);

    engine::StateClassExplorer bounded(sys.net);
    bounded.set_time_horizon(5);
    const std::size_t bounded_states = bounded.build(10000);
    const auto &stats = bounded.statistics();
    EXPECT_FALSE(stats.truncated);
    EXPECT_TRUE(stats.horizon_truncated);
    EXPECT_GT(stats.horizon_pruned_states, 0u);
    EXPECT_LT(bounded_states, exhaustive.statistics().total_states);

    verify::MetricsAnalyzer analyzer(bounded.graph(), sys.net, bounded.initial_vertex(), &sys.trace,
                                     /*exact=*/false);
    verify::HorizonInfo info;
    info.enabled = true;
    info.bound = 5;
    info.truncated = stats.horizon_truncated;
    info.pruned_states = stats.horizon_pruned_states;
    analyzer.set_horizon_info(info);
    const auto report = analyzer.analyze();

    EXPECT_FALSE(report.exact);
    EXPECT_FALSE(report.deadlock_analysis_certified);
    EXPECT_TRUE(report.deadlock_states.empty());
    EXPECT_FALSE(report.schedulable);
    EXPECT_TRUE(report.horizon.enabled);
    EXPECT_TRUE(report.horizon.truncated);
    EXPECT_EQ(report.horizon.bound, 5);
    EXPECT_EQ(report.horizon.pruned_states, stats.horizon_pruned_states);
    ASSERT_EQ(report.tasks.size(), 1u);
    EXPECT_LT(report.tasks.front().wcrt.value, baseline.wcrt.value);
    EXPECT_FALSE(report.has_steady_cycle);
    EXPECT_EQ(report.recurrent_scc_size, 0u);

    const std::string path = testing::TempDir() + "ptpn_test_horizon.metrics.json";
    ASSERT_TRUE(io::write_metrics_json(report, path));
    std::ifstream in(path);
    ASSERT_TRUE(in.is_open());
    const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_NE(json.find("\"exact\": false"), std::string::npos);
    EXPECT_NE(json.find("\"schedulable\": null"), std::string::npos);
    EXPECT_NE(json.find("\"horizon\": {"), std::string::npos);
    EXPECT_NE(json.find("\"truncated\": true"), std::string::npos);
    EXPECT_NE(json.find("\"deadlock_analysis_certified\": false"), std::string::npos);
}

TEST(TimeHorizonTest, NegativeHorizonIsRejected)
{
    const auto sys = make_periodic_task_net();
    engine::StateClassExplorer graph(sys.net);
    EXPECT_THROW(graph.set_time_horizon(-1), std::invalid_argument);
    EXPECT_FALSE(graph.has_time_horizon());
}

} // namespace
