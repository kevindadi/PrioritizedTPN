#include <algorithm>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "engine/explorer.h"
#include "io/json_writers.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "passes/probes.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;

TEST(ResponseDominance, MatchesEachExecutionClockValuation)
{
    auto history = [](int offset, int progress_max) {
        engine::DBM zone(3);
        zone.set_constraint(2, 0, progress_max);
        zone.set_constraint(1, 2, offset);
        zone.set_constraint(2, 1, -offset);
        zone.minimize();
        return zone;
    };
    const auto younger = history(2, 4);
    const auto older = history(3, 4);
    EXPECT_FALSE(younger.included_in(older));
    EXPECT_TRUE(younger.included_in_downward_closure(older, 1));
    EXPECT_FALSE(older.included_in_downward_closure(younger, 1));
    EXPECT_FALSE(younger.included_in_downward_closure(history(10, 3), 1));
}

TEST(ResponseDominance, PreservesTargetResponseAcrossDifferentCompletionOrders)
{
    const auto input = ptpn_test::write_temp_file("dominance", ".json", R"({
    "graph":{"name":"Dominance"},
    "configuration":{"num_cpus":3,"cores_per_cpu":1,"policy":"fixed",
                     "start":[{"task":"H"},{"task":"B"},{"task":"C"},
                              {"task":"D"},{"task":"A"}]},
    "nodes":[
      {"id":"H","type":"task","core":2,"priority":1,"time":[[1,7]],"locks":[]},
      {"id":"B","type":"task","core":0,"priority":3,"time":[[4,9]],"locks":[]},
      {"id":"C","type":"task","core":0,"priority":2,"time":[[1,7]],"locks":[]},
      {"id":"D","type":"task","core":2,"priority":1,"time":[[5,10]],"locks":[]},
      {"id":"A","type":"task","core":1,"priority":2,"time":[[2,6]],
       "deadline":20,"locks":[]}], "edges":[]
  })");
    const auto full = ptpn_test::run_cli({"tdg", "-f", input, "--diagnostics", "json"});
    const auto focused = ptpn_test::run_cli({"tdg", "-f", input, "--diagnostics", "json", "--response-dominance", "A"});
    ASSERT_EQ(full.exit_code, 0) << full.stdout_text << full.stderr_text;
    ASSERT_EQ(focused.exit_code, 0) << focused.stdout_text << focused.stderr_text;
    const auto baseline = nlohmann::json::parse(full.stdout_text).at("result").at("analysis");
    const auto reduced = nlohmann::json::parse(focused.stdout_text).at("result").at("analysis");
    const auto &tasks = reduced.at("tasks");
    ASSERT_EQ(tasks.size(), 1u);
    ASSERT_EQ(tasks[0].at("task"), "A");
    EXPECT_EQ(tasks[0].at("wcrt"), 6);
    EXPECT_TRUE(tasks[0].at("wcrt_exact").get<bool>());
    EXPECT_EQ(tasks[0].at("verdict"), "meets");
    const auto &full_tasks = baseline.at("tasks");
    const auto original =
        std::find_if(full_tasks.begin(), full_tasks.end(), [](const auto &task) { return task.at("task") == "A"; });
    ASSERT_NE(original, full_tasks.end());
    EXPECT_EQ(original->at("wcrt_evidence"), "exact_lp");
    EXPECT_EQ(tasks[0].at("wcrt_evidence"), "exact_observation");
    nlohmann::json original_cmp = *original;
    nlohmann::json reduced_cmp = tasks[0];
    original_cmp.erase("wcrt_evidence");
    reduced_cmp.erase("wcrt_evidence");
    EXPECT_EQ(original_cmp, reduced_cmp);
    EXPECT_LT(reduced.at("states").get<std::size_t>(), baseline.at("states").get<std::size_t>());
    EXPECT_TRUE(reduced.at("deadlock").is_null());
}

TEST(ResponseDominance, DistinguishesPointFromVariableFrozenProgress)
{
    std::string model = R"({
    "graph":{"name":"VariablePreemption"},
    "configuration":{"num_cpus":2,"cores_per_cpu":1,"policy":"fixed",
                     "start":[{"task":"C"},{"task":"A"}]},
    "nodes":[
      {"id":"A","type":"task","core":0,"priority":1,"time":[[10,10]],"locks":[]},
      {"id":"H","type":"task","core":0,"priority":2,"time":[[1,1]],"locks":[]},
      {"id":"C","type":"task","core":1,"priority":1,"time":[[2,3]],"locks":[]}],
    "edges":[{"source":"C","target":"H","label":"0"}]
  })";
    const auto input = ptpn_test::write_temp_file("dominance", ".json", model);
    const auto run = ptpn_test::run_cli({"tdg", "-f", input, "--diagnostics", "json", "--response-dominance", "A"});
    ASSERT_EQ(run.exit_code, 4) << run.stdout_text << run.stderr_text;
    EXPECT_NE(run.stdout_text.find("non-point frozen clock"), std::string::npos);

    const auto duration = model.find("[[2,3]]");
    ASSERT_NE(duration, std::string::npos);
    model[duration + 4] = '2';
    const auto point_input = ptpn_test::write_temp_file("dominance", ".json", model);
    const auto point_run =
        ptpn_test::run_cli({"tdg", "-f", point_input, "--diagnostics", "json", "--response-dominance", "A"});
    ASSERT_EQ(point_run.exit_code, 0) << point_run.stdout_text << point_run.stderr_text;
    const auto report = nlohmann::json::parse(point_run.stdout_text).at("result").at("analysis");
    EXPECT_EQ(report.at("tasks").at(0).at("wcrt"), 11);
    EXPECT_TRUE(report.at("tasks").at(0).at("wcrt_exact").get<bool>());
}

std::set<std::vector<int>> reachable_markings(const engine::ZoneGraph &graph)
{
    std::set<std::vector<int>> markings;
    for (std::size_t v = 0; v < graph.num_vertices(); ++v)
    {
        markings.insert(graph.vertex(v).marking);
    }
    return markings;
}

lower::LoweredSystem make_merging_net()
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
    task.priority = 0;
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
    sys.trace.node_spans["T"] = {NetNodeRef::of(p_obs), NetNodeRef::of(done)};
    sys.trace.rebuild_index();
    return sys;
}

TEST(ResponseDominance, DropsLaterDiscoveredDominatedHistory)
{
    const auto sys = make_merging_net();
    engine::ExplorationConfig exact_cfg;
    exact_cfg.completion_observation = true;
    exact_cfg.saturate_observation = false;
    engine::StateClassExplorer exact(sys.net, exact_cfg, nullptr, passes::build_job_probes(sys.net, sys.trace));
    const std::size_t exact_states = exact.build(100);
    ASSERT_FALSE(exact.statistics().truncated);

    engine::ExplorationConfig focused_cfg;
    engine::StateClassExplorer focused(sys.net, focused_cfg, nullptr, passes::build_job_probes(sys.net, sys.trace));
    focused.set_response_dominance_by_name("T");
    EXPECT_LT(focused.build(100), exact_states);
    ASSERT_FALSE(focused.statistics().truncated);
    EXPECT_GT(focused.statistics().response_dominated, 0u);
}

verify::MetricsReport analyze(const engine::StateClassExplorer &graph, const lower::LoweredSystem &sys, bool exact,
                              bool wcrt_lb_valid)
{
    verify::MetricsAnalyzer analyzer(graph.graph(), sys.net, graph.initial_vertex(), &sys.trace, exact, wcrt_lb_valid);
    return analyzer.analyze();
}

bool time_at_most(const verify::TimeValue &lhs, const verify::TimeValue &rhs)
{
    if (rhs.infinite)
    {
        return true;
    }
    return !lhs.infinite && lhs.value <= rhs.value;
}

TEST(ZoneMergingTest, MergesIncludedZoneIntoExistingState)
{
    const auto sys = make_merging_net();

    engine::StateClassExplorer exact(sys.net);
    exact.set_reduction_mode(engine::ReductionMode::None);
    const std::size_t exact_states = exact.build(10000);
    ASSERT_FALSE(exact.statistics().truncated);

    engine::StateClassExplorer merged(sys.net);
    merged.set_reduction_mode(engine::ReductionMode::UpperBound);
    const std::size_t merged_states = merged.build(10000);
    ASSERT_FALSE(merged.statistics().truncated);

    EXPECT_LT(merged_states, exact_states);
    EXPECT_LE(merged.statistics().total_states, exact.statistics().total_states);
    EXPECT_GT(merged.statistics().zone_merges, 0u);
    EXPECT_GT(merged.statistics().merged_states, 0u);
    EXPECT_LE(merged.statistics().merged_states, merged.statistics().zone_merges);

    EXPECT_EQ(reachable_markings(merged.graph()), reachable_markings(exact.graph()));

    const auto exact_report = analyze(exact, sys, /*exact=*/true, /*wcrt_lb_valid=*/true);
    const auto merged_report = analyze(merged, sys, /*exact=*/false, /*wcrt_lb_valid=*/false);
    ASSERT_EQ(exact_report.tasks.size(), merged_report.tasks.size());
    ASSERT_EQ(merged_report.tasks.size(), 1u);
    EXPECT_FALSE(merged_report.exact);
    EXPECT_FALSE(merged_report.wcrt_lb_valid);
    const auto &exact_wcrt = exact_report.tasks.front().wcrt;
    const auto &merged_wcrt = merged_report.tasks.front().wcrt;
    EXPECT_TRUE(time_at_most(exact_wcrt, merged_wcrt))
        << "exact=" << exact_wcrt.to_string() << " merged=" << merged_wcrt.to_string();
}

TEST(ZoneMergingTest, MetricsJsonNullsTheUncertifiedLowerBound)
{
    const auto sys = make_merging_net();
    engine::StateClassExplorer merged(sys.net);
    merged.set_reduction_mode(engine::ReductionMode::UpperBound);
    merged.build(10000);
    const auto report = analyze(merged, sys, /*exact=*/false, /*wcrt_lb_valid=*/false);

    const std::string path = testing::TempDir() + "ptpn_zone_merging_metrics.json";
    ASSERT_TRUE(io::write_metrics_json(report, path));

    std::ifstream in(path);
    ASSERT_TRUE(in.is_open());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string json = buffer.str();

    EXPECT_NE(json.find("\"exact\": false"), std::string::npos);
    EXPECT_NE(json.find("\"wcrt_lb_valid\": false"), std::string::npos);
    EXPECT_NE(json.find("\"wcrt_lb\": null"), std::string::npos);
    EXPECT_NE(json.find("\"wcrt_interval_tight\": false"), std::string::npos);
}

TEST(ZoneMergingTest, NeverMergesAcrossDifferentActiveSets)
{
    petri::Net net;
    const PlaceId p0 = net.add_place("p0", 1);
    const PlaceId p1 = net.add_place("p1", 1);
    net.set_initial_marking(p0, 1);
    net.set_initial_marking(p1, 1);

    const TransitionId t0 = net.add_transition("t0", petri::TimeInterval(1, 2), 1, /*core=*/0);
    const TransitionId t1 = net.add_transition("t1", petri::TimeInterval(1, 2), 1, /*core=*/0);
    net.set_pre_arc(p0, t0, 1);
    net.set_post_arc(t0, p0, 1);
    net.set_pre_arc(p1, t1, 1);
    net.set_post_arc(t1, p1, 1);
    net.set_core_parallelism(0, 1);

    engine::StateClassExplorer merged(net);
    merged.set_reduction_mode(engine::ReductionMode::UpperBound);
    merged.build(64);

    const engine::ZoneGraph &graph = merged.graph();
    EXPECT_GE(graph.num_vertices(), 2u);
    std::set<engine::TransitionSet> active_sets;
    for (std::size_t v = 0; v < graph.num_vertices(); ++v)
    {
        const engine::StateClass state = graph.vertex(v);
        if (state.marking == net.initial_marking())
        {
            active_sets.insert(state.priority_enabled);
        }
    }
    EXPECT_GE(active_sets.size(), 2u);
}

TEST(ZoneMergingTest, InclusionRequiresSameActiveSet)
{
    engine::StateClass wide;
    wide.marking = {1};
    wide.clock_vars = {{engine::ClockKind::Zero, engine::NO_TRANSITION}, {engine::ClockKind::Execution, 0}};
    wide.exec_clock_of_transition = {1};
    wide.susp_clock_of_transition = {-1};
    wide.priority_enabled = {0};
    wide.zone = engine::DBM(2);
    wide.zone.set_constraint(1, 0, 10);
    wide.zone.minimize();

    engine::StateClass narrow = wide;
    narrow.zone.set_constraint(1, 0, 5);
    narrow.zone.minimize();

    ASSERT_TRUE(narrow.zone.included_in(wide.zone));

    engine::DiscreteLayoutTable layouts;
    const auto wide_id = layouts.intern(wide);
    EXPECT_EQ(layouts.intern(narrow), wide_id);

    narrow.priority_enabled = {1};
    EXPECT_NE(layouts.intern(narrow), wide_id);
}

} // namespace
