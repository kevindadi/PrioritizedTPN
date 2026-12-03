#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "engine/explorer.h"
#include "io/json_writers.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;

lower::LoweredSystem make_single_task_net(bool with_consume)
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId entry = net.add_place("Tentry", 1);
    const TransitionId get_core = net.add_transition("Tget_core", petri::TimeInterval(0, 0), 1, 0, false);
    const PlaceId ready = net.add_place("Tready", 1);
    const TransitionId exec = net.add_transition("Texec", petri::TimeInterval(3, 5), 1, 0, false);
    const PlaceId exit = net.add_place("Texit", 1);
    net.set_initial_marking(entry, 1);
    net.set_pre_arc(entry, get_core, 1);
    net.set_post_arc(get_core, ready, 1);
    net.set_pre_arc(ready, exec, 1);
    net.set_post_arc(exec, exit, 1);

    if (with_consume)
    {
        const PlaceId done = net.add_place("Tdone", 1);
        const TransitionId consume = net.add_transition("Tconsume", petri::TimeInterval(0, 0), 0, kControlCore, false);
        net.set_pre_arc(exit, consume, 1);
        net.set_post_arc(consume, done, 1);
    }

    lower::TaskTrace task;
    task.name = "T";
    task.core = 0;
    task.priority = 1;
    task.wcet = 5;
    task.bcet = 3;
    task.entry_place = entry;
    task.exit_place = exit;
    task.all_places = {entry, ready, exit};
    task.in_flight_places = {entry, ready};
    task.admitted_places = {ready};
    task.all_transitions = {get_core, exec};
    task.exec_transitions = {exec};
    task.completion_transitions = {exec};
    sys.trace.tasks.push_back(std::move(task));
    sys.trace.node_spans["T"] = {NetNodeRef::of(entry), NetNodeRef::of(exit)};
    sys.trace.rebuild_index();
    return sys;
}

verify::MetricsReport analyze(const lower::LoweredSystem &sys)
{
    engine::StateClassExplorer graph(sys.net);
    graph.build(200);
    verify::MetricsAnalyzer analyzer(graph.graph(), sys.net, graph.initial_vertex(), &sys.trace,
                                     /*exact=*/true);
    analyzer.set_overflowed_places(graph.statistics().overflowed_places);
    return analyzer.analyze();
}

TEST(MetricsTest, SingleTaskResponseTimeMatchesExecutionWindow)
{
    const verify::MetricsReport report = analyze(make_single_task_net(true));

    EXPECT_TRUE(report.bounded);
    EXPECT_TRUE(report.schedulable);
    EXPECT_TRUE(report.deadlock_states.empty());
    ASSERT_EQ(report.tasks.size(), 1u);

    const verify::TaskMetrics &t = report.tasks.front();
    EXPECT_EQ(t.name, "T");
    EXPECT_TRUE(t.observed);
    EXPECT_EQ(t.activations, 1);
    EXPECT_FALSE(t.wcrt.infinite);
    EXPECT_EQ(t.wcrt.value, 5);
    EXPECT_FALSE(t.bcrt.infinite);
    EXPECT_EQ(t.bcrt.value, 3);
    EXPECT_EQ(t.jitter.value, 2);
    EXPECT_EQ(t.max_in_flight, 1);
}

TEST(MetricsTest, StuckTaskIsReportedAsDeadlock)
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId entry = net.add_place("Uentry", 1);
    const TransitionId get_core = net.add_transition("Uget_core", petri::TimeInterval(0, 0), 1, 0, false);
    const PlaceId ready = net.add_place("Uready", 1);
    const PlaceId cpu = net.add_place("cpu", 1);
    net.set_initial_marking(entry, 1);
    net.set_initial_marking(cpu, 0);
    net.set_pre_arc(entry, get_core, 1);
    net.set_pre_arc(cpu, get_core, 1);
    net.set_post_arc(get_core, ready, 1);

    lower::TaskTrace task;
    task.name = "U";
    task.core = 0;
    task.priority = 1;
    task.entry_place = entry;
    task.exit_place = ready;
    task.all_places = {entry, ready};
    task.in_flight_places = {entry};
    task.all_transitions = {get_core};
    sys.trace.tasks.push_back(std::move(task));
    sys.trace.rebuild_index();

    const verify::MetricsReport report = analyze(sys);
    EXPECT_FALSE(report.deadlock_states.empty());
}

TEST(MetricsTest, JsonEscapesTaskAndLockNames)
{
    verify::MetricsReport report;
    verify::TaskMetrics task;
    task.name = "ta\"sk\\name\nline\x01"
                "end";
    report.tasks.push_back(task);
    verify::LockMetrics lock;
    lock.name = "lo\"ck\\name\ttab";
    report.locks.push_back(lock);

    const std::string path = ::testing::TempDir() + "ptpn_test_metrics_escape.json";
    ASSERT_TRUE(io::write_metrics_json(report, path));

    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.is_open());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    ASSERT_FALSE(parsed.is_discarded());

    ASSERT_EQ(parsed["tasks"].size(), 1u);
    EXPECT_EQ(parsed["tasks"][0]["name"].get<std::string>(), task.name);
    ASSERT_EQ(parsed["locks"].size(), 1u);
    EXPECT_EQ(parsed["locks"][0]["name"].get<std::string>(), lock.name);
}

TEST(MetricsTest, NetWithoutTaskInfoYieldsStructuralOnly)
{
    lower::LoweredSystem sys;
    const PlaceId in = sys.net.add_place("in", 1);
    const PlaceId done = sys.net.add_place("done", 1);
    const TransitionId t = sys.net.add_transition("t", petri::TimeInterval(0, 2), 0, kControlCore);
    sys.net.set_initial_marking(in, 1);
    sys.net.set_pre_arc(in, t, 1);
    sys.net.set_post_arc(t, done, 1);

    const verify::MetricsReport report = analyze(sys);
    EXPECT_TRUE(report.tasks.empty());
    EXPECT_TRUE(report.bounded);
    EXPECT_GE(report.states, 1u);
}

TEST(MetricsTest, WcrtCertifiedIntervalBracketsTheExactValue)
{
    const lower::LoweredSystem sys = make_single_task_net(true);
    const verify::MetricsReport exact_report = analyze(sys);

    ASSERT_EQ(exact_report.tasks.size(), 1u);
    const auto &t = exact_report.tasks.front();
    EXPECT_EQ(t.wcrt.value, 5);
    EXPECT_EQ(t.wcrt_lb.value, 5);
    EXPECT_TRUE(t.wcrt_interval_tight);
    EXPECT_TRUE(t.wcrt_exact);

    engine::StateClassExplorer graph(sys.net);
    graph.build(200);
    verify::MetricsAnalyzer dp_analyzer(graph.graph(), sys.net, graph.initial_vertex(), &sys.trace,
                                        /*exact=*/true);
    dp_analyzer.set_exact_wcrt(false);
    const verify::MetricsReport dp_report = dp_analyzer.analyze();
    ASSERT_EQ(dp_report.tasks.size(), 1u);
    const auto &dp_t = dp_report.tasks.front();
    EXPECT_EQ(dp_t.wcrt.value, 5);
    EXPECT_EQ(dp_t.wcrt_lb.value, 3);
    EXPECT_LE(dp_t.wcrt_lb.value, dp_t.wcrt.value);
    EXPECT_FALSE(dp_t.wcrt_interval_tight);
}

lower::LoweredSystem make_starved_task_net()
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    const PlaceId h_period = net.add_place("H_period", 1, true);
    const PlaceId h_entry = net.add_place("Hentry", 1);
    const PlaceId h_ready = net.add_place("Hready", 1);
    const PlaceId h_exit = net.add_place("Hexit", 1);
    net.set_initial_marking(h_period, 1);
    net.set_initial_marking(h_entry, 1);

    const TransitionId h_fire = net.add_transition("H_fire", petri::TimeInterval(2, 2), 0, kControlCore, false);
    net.set_pre_arc(h_period, h_fire, 1);
    net.set_post_arc(h_fire, h_period, 1);
    net.set_post_arc(h_fire, h_entry, 1);

    const TransitionId h_get = net.add_transition("Hget_core", petri::TimeInterval(0, 0), 10, 0, false);
    net.set_pre_arc(h_entry, h_get, 1);
    net.set_post_arc(h_get, h_ready, 1);

    const TransitionId h_exec = net.add_transition("Hexec", petri::TimeInterval(2, 2), 10, 0, false);
    net.set_pre_arc(h_ready, h_exec, 1);
    net.set_post_arc(h_exec, h_exit, 1);

    const TransitionId h_consume = net.add_transition("Hconsume", petri::TimeInterval(0, 0), 0, kControlCore, false);
    net.set_pre_arc(h_exit, h_consume, 1);

    const PlaceId l_entry = net.add_place("Lentry", 1);
    const PlaceId l_ready = net.add_place("Lready", 1);
    const PlaceId l_exit = net.add_place("Lexit", 1);
    net.set_initial_marking(l_entry, 1);

    const TransitionId l_get = net.add_transition("Lget_core", petri::TimeInterval(0, 0), 1, 0, false);
    net.set_pre_arc(l_entry, l_get, 1);
    net.set_post_arc(l_get, l_ready, 1);

    const TransitionId l_exec = net.add_transition("Lexec", petri::TimeInterval(1, 1), 1, 0, false);
    net.set_pre_arc(l_ready, l_exec, 1);
    net.set_post_arc(l_exec, l_exit, 1);

    net.set_core_parallelism(0, 1);

    lower::TaskTrace h;
    h.name = "H";
    h.core = 0;
    h.priority = 10;
    h.period = 2;
    h.wcet = 2;
    h.bcet = 2;
    h.entry_place = h_entry;
    h.exit_place = h_exit;
    h.periodic_transition = h_fire;
    h.period_place = h_period;
    h.all_places = {h_entry, h_ready, h_exit};
    h.in_flight_places = {h_entry, h_ready};
    h.admitted_places = {h_ready};
    h.all_transitions = {h_get, h_exec};
    h.exec_transitions = {h_exec};
    h.completion_transitions = {h_exec};

    lower::TaskTrace l;
    l.name = "L";
    l.core = 0;
    l.priority = 1;
    l.entry_place = l_entry;
    l.exit_place = l_exit;
    l.all_places = {l_entry, l_ready, l_exit};
    l.in_flight_places = {l_entry, l_ready};
    l.admitted_places = {l_ready};
    l.all_transitions = {l_get, l_exec};
    l.exec_transitions = {l_exec};
    l.completion_transitions = {l_exec};

    sys.trace.tasks = {h, l};
    sys.trace.rebuild_index();
    return sys;
}

TEST(MetricsTest, PeriodicLocalDeadlockIsDetected)
{
    const verify::MetricsReport report = analyze(make_starved_task_net());

    ASSERT_EQ(report.tasks.size(), 2u);
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(), [](const auto &t) { return t.name == "L"; });
    ASSERT_NE(it, report.tasks.end());
    EXPECT_TRUE(it->local_deadlock);
    EXPECT_GT(it->local_deadlock_scc_size, 0u);
    EXPECT_FALSE(report.schedulable);
}

TEST(MetricsTest, PeriodicCertificateRejectsAnInfeasibleSymbolicCycle)
{
    lower::LoweredSystem sys = make_starved_task_net();
    for (auto &t : sys.trace.tasks)
    {
        if (t.name == "L")
        {
            t.deadline = 1;
        }
    }
    engine::StateClassExplorer replay(sys.net);
    engine::ZoneGraph graph;
    const auto initial = graph.add_vertex(replay.compute_initial_class());
    const auto timer = sys.trace.find_task("H")->periodic_transition->index();
    graph.add_edge(initial, initial, engine::FiringEdge(static_cast<int>(timer), 2, 2));
    verify::MetricsAnalyzer analyzer(graph, sys.net, initial, &sys.trace, /*exact=*/false);
    analyzer.set_periodic_certification(true);
    const auto report = analyzer.analyze();
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(), [](const auto &t) { return t.name == "L"; });
    ASSERT_NE(it, report.tasks.end());
    EXPECT_FALSE(it->local_deadlock);
    EXPECT_FALSE(it->periodic_certificate.has_value());
    EXPECT_EQ(it->verdict, verify::DeadlineVerdict::Unknown);
    EXPECT_EQ(report.schedulability, verify::Schedulability::Unknown);
}

TEST(MetricsTest, PeriodicCertificateRejectsPersistentClockDrift)
{
    lower::LoweredSystem sys = make_starved_task_net();
    const auto watchdog_place = sys.net.add_place("watchdog", 1);
    const auto watchdog = sys.net.add_transition("watchdog_tick", petri::TimeInterval(50, 50), 0, kControlCore);
    sys.net.set_initial_marking(watchdog_place, 1);
    sys.net.set_pre_arc(watchdog_place, watchdog, 1);
    sys.net.set_post_arc(watchdog, watchdog_place, 1);

    engine::StateClassExplorer replay(sys.net);
    engine::ZoneGraph graph;
    const auto initial = graph.add_vertex(replay.compute_initial_class());
    auto cursor = initial;
    auto anchor = initial;
    const std::vector<std::string> word = {"Hget_core", "H_fire", "Hexec", "Hconsume", "Hget_core"};
    for (std::size_t i = 0; i < word.size(); ++i)
    {
        const auto &transitions = sys.net.transitions();
        const auto found =
            std::find_if(transitions.begin(), transitions.end(), [&](const auto &t) { return t.name == word[i]; });
        ASSERT_NE(found, transitions.end());
        const std::size_t t = static_cast<std::size_t>(found - transitions.begin());
        const auto elapsed = replay.time_elapse(graph.vertex(cursor));
        auto successors = replay.fire_all(elapsed, t);
        ASSERT_EQ(successors.size(), 1u);
        auto &next = successors.front();
        if (i + 1 == word.size())
        {
            const auto original = graph.vertex(anchor);
            ASSERT_EQ(original.marking, next.marking);
            ASSERT_EQ(original.priority_enabled, next.priority_enabled);
            ASSERT_FALSE(original.zone == next.zone);
            graph.add_edge(cursor, anchor, engine::FiringEdge(static_cast<int>(t), 0, 0));
        }
        else
        {
            next.id = graph.num_vertices();
            const auto destination = graph.add_vertex(next);
            graph.add_edge(cursor, destination, engine::FiringEdge(static_cast<int>(t), 0, 0));
            cursor = destination;
            if (i == 0)
            {
                anchor = cursor;
            }
        }
    }
    verify::MetricsAnalyzer analyzer(graph, sys.net, initial, &sys.trace, /*exact=*/false);
    analyzer.set_periodic_certification(true);
    const auto report = analyzer.analyze();
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(), [](const auto &t) { return t.name == "L"; });
    ASSERT_NE(it, report.tasks.end());
    EXPECT_FALSE(it->periodic_certificate);
    EXPECT_EQ(report.schedulability, verify::Schedulability::Unknown);
}

TEST(MetricsTest, PeriodicCertificateExportsAReachablePositiveTimeCycle)
{
    const std::string input = ptpn_test::write_temp_file("periodic", ".json", R"({
    "graph": {"name": "Starvation"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": [{"task": "H"}, {"task": "L"}],
      "periodic": [{"task": "H", "period": 2}]},
    "nodes": [
      {"id": "H", "type": "task", "priority": 10, "time": [[2, 2]], "locks": []},
      {"id": "L", "type": "task", "priority": 1, "time": [[1, 1]], "locks": []}],
    "edges": []
  })");
    const auto run = ptpn_test::run_cli({"tdg", "-f", input, "--certify-periodic", "--diagnostics", "json"});
    ASSERT_EQ(run.exit_code, 6) << run.stdout_text << run.stderr_text;
    const auto result = nlohmann::json::parse(run.stdout_text).at("result").at("analysis");
    const auto &certificate = result.at("periodic_noncompletion").at("L");
    EXPECT_EQ(certificate.at("status"), "certified");
    EXPECT_EQ(certificate.at("cycle_duration"), 2);
    EXPECT_FALSE(certificate.at("cycle").empty());
    EXPECT_FALSE(certificate.at("initial_active").empty());
    EXPECT_EQ(result.at("periodic_noncompletion").at("H").at("status"), "unknown");
}

TEST(MetricsTest, PeriodicCertificateExportsUnknownWithoutClaimingAbsence)
{
    const std::string input = ptpn_test::write_temp_file("aperiodic", ".json", R"({
    "graph": {"name": "Aperiodic"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": [{"task": "T"}]},
    "nodes": [{"id": "T", "type": "task", "priority": 1, "time": [[1, 1]], "locks": []}],
    "edges": []
  })");
    const std::string metrics_path = input + ".metrics.json";
    const auto run = ptpn_test::run_cli(
        {"tdg", "-f", input, "--certify-periodic", "--diagnostics", "json", "--export-metrics", metrics_path});
    ASSERT_EQ(run.exit_code, 0) << run.stdout_text << run.stderr_text;
    const auto analysis = nlohmann::json::parse(run.stdout_text).at("result").at("analysis");
    EXPECT_TRUE(analysis.at("schedulable").is_null());
    EXPECT_EQ(analysis.at("periodic_noncompletion").at("T").at("status"), "unknown");
    const auto metrics = nlohmann::json::parse(ptpn_test::read_file(metrics_path));
    std::filesystem::remove(metrics_path);
    EXPECT_TRUE(metrics.at("schedulable").is_null());
    EXPECT_TRUE(metrics.at("tasks").at(0).at("local_deadlock").is_null());
    EXPECT_EQ(metrics.at("periodic_noncompletion"), analysis.at("periodic_noncompletion"));
}

std::size_t place_index(const petri::Net &net, const std::string &name)
{
    for (std::size_t p = 0; p < net.num_places(); ++p)
    {
        if (net.place(PlaceId{p}).name == name)
        {
            return p;
        }
    }
    throw std::runtime_error("missing place " + name);
}

std::size_t transition_index(const petri::Net &net, const std::string &name)
{
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        if (net.transition(TransitionId{t}).name == name)
        {
            return t;
        }
    }
    throw std::runtime_error("missing transition " + name);
}

engine::SCVertex add_manual_state(engine::ZoneGraph &graph, std::vector<int> marking, std::size_t id)
{
    engine::StateClass state;
    state.marking = std::move(marking);
    state.id = id;
    return graph.add_vertex(state);
}

void add_manual_edge(engine::ZoneGraph &graph, engine::SCVertex from, engine::SCVertex to, int transition,
                     int dwell_min, int dwell_max)
{
    engine::FiringEdge edge(transition, dwell_min, dwell_max, dwell_min, dwell_max);
    graph.add_edge(from, to, edge);
}

lower::LoweredSystem make_two_equal_priority_start_tasks_net()
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;
    auto add_task = [&](const std::string &name, int exec_time) {
        const PlaceId entry = net.add_place(name + "entry", 1);
        const TransitionId get_core = net.add_transition(name + "get_core", petri::TimeInterval(0, 0), 1, 0, false);
        const PlaceId ready = net.add_place(name + "ready", 1);
        const TransitionId exec =
            net.add_transition(name + "exec", petri::TimeInterval(exec_time, exec_time), 1, 0, false);
        const PlaceId exit = net.add_place(name + "exit", 1);
        const PlaceId done = net.add_place(name + "done", 1);
        const TransitionId consume =
            net.add_transition(name + "consume", petri::TimeInterval(0, 0), 0, kControlCore, false);

        net.set_initial_marking(entry, 1);
        net.set_pre_arc(entry, get_core, 1);
        net.set_post_arc(get_core, ready, 1);
        net.set_pre_arc(ready, exec, 1);
        net.set_post_arc(exec, exit, 1);
        net.set_pre_arc(exit, consume, 1);
        net.set_post_arc(consume, done, 1);

        lower::TaskTrace task;
        task.name = name;
        task.core = 0;
        task.priority = 1;
        task.wcet = exec_time;
        task.bcet = exec_time;
        task.entry_place = entry;
        task.exit_place = exit;
        task.all_places = {entry, ready, exit};
        task.in_flight_places = {entry, ready};
        task.admitted_places = {ready};
        task.all_transitions = {get_core, exec};
        task.exec_transitions = {exec};
        task.completion_transitions = {exec};
        sys.trace.tasks.push_back(std::move(task));
    };

    add_task("A", 4);
    add_task("B", 2);
    net.set_core_parallelism(0, 1);
    sys.trace.rebuild_index();
    return sys;
}

TEST(MetricsTest, EqualPriorityStartTasksBuildMultipleInitialClasses)
{
    const auto sys = make_two_equal_priority_start_tasks_net();
    engine::StateClassExplorer graph(sys.net);
    graph.build(2048);
    EXPECT_FALSE(graph.statistics().truncated);

    ASSERT_EQ(graph.initial_vertices().size(), 2u);
    EXPECT_EQ(graph.initial_vertex(), graph.initial_vertices().front());

    verify::MetricsAnalyzer analyzer(graph.graph(), sys.net, graph.initial_vertices(), &sys.trace,
                                     /*exact=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    ASSERT_EQ(report.tasks.size(), 2u);
    for (const auto &task : report.tasks)
    {
        EXPECT_TRUE(task.observed) << task.name;
        EXPECT_EQ(task.activations, 1) << task.name;
        EXPECT_FALSE(task.wcrt.infinite) << task.name;
        EXPECT_EQ(task.wcrt.value, 6) << task.name;
    }
}

TEST(MetricsTest, StartReleaseInNonFirstInitialClassIsObserved)
{
    lower::LoweredSystem sys = make_single_task_net(true);
    const std::size_t entry = place_index(sys.net, "Tentry");
    const std::size_t ready = place_index(sys.net, "Tready");
    const std::size_t exit = place_index(sys.net, "Texit");
    const std::size_t done = place_index(sys.net, "Tdone");
    const int get_core = static_cast<int>(transition_index(sys.net, "Tget_core"));
    const int exec = static_cast<int>(transition_index(sys.net, "Texec"));
    const int consume = static_cast<int>(transition_index(sys.net, "Tconsume"));
    sys.net.set_initial_marking(PlaceId{entry}, 0);

    const std::vector<int> empty(sys.net.num_places(), 0);
    std::vector<int> at_entry = empty;
    at_entry[entry] = 1;
    std::vector<int> at_ready = empty;
    at_ready[ready] = 1;
    std::vector<int> at_exit = empty;
    at_exit[exit] = 1;
    std::vector<int> at_done = empty;
    at_done[done] = 1;

    engine::ZoneGraph graph;
    const engine::SCVertex first = add_manual_state(graph, empty, 0);
    const engine::SCVertex start = add_manual_state(graph, at_entry, 1);
    const engine::SCVertex running = add_manual_state(graph, at_ready, 2);
    const engine::SCVertex completed = add_manual_state(graph, at_exit, 3);
    const engine::SCVertex drained = add_manual_state(graph, at_done, 4);
    add_manual_edge(graph, start, running, get_core, 0, 0);
    add_manual_edge(graph, running, completed, exec, 3, 5);
    add_manual_edge(graph, completed, drained, consume, 0, 0);

    const std::vector<engine::SCVertex> initials = {first, start};
    verify::MetricsAnalyzer analyzer(graph, sys.net, initials, &sys.trace, /*exact=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    ASSERT_EQ(report.tasks.size(), 1u);
    EXPECT_TRUE(report.tasks.front().observed);
    EXPECT_EQ(report.tasks.front().activations, 1);
    EXPECT_EQ(report.tasks.front().wcrt.value, 5);
    EXPECT_EQ(report.tasks.front().bcrt.value, 3);

    verify::MetricsAnalyzer first_only(graph, sys.net, first, &sys.trace, /*exact=*/true);
    const verify::MetricsReport first_report = first_only.analyze();
    ASSERT_EQ(first_report.tasks.size(), 1u);
    EXPECT_FALSE(first_report.tasks.front().observed);
    EXPECT_EQ(first_report.tasks.front().activations, 0);
}

TEST(MetricsTest, ResponseTimeTakesMaximumOverInitialClasses)
{
    lower::LoweredSystem sys = make_single_task_net(true);
    const std::size_t entry = place_index(sys.net, "Tentry");
    const std::size_t ready = place_index(sys.net, "Tready");
    const std::size_t exit = place_index(sys.net, "Texit");
    const std::size_t done = place_index(sys.net, "Tdone");
    const int get_core = static_cast<int>(transition_index(sys.net, "Tget_core"));
    const int exec = static_cast<int>(transition_index(sys.net, "Texec"));
    const int consume = static_cast<int>(transition_index(sys.net, "Tconsume"));
    sys.net.set_initial_marking(PlaceId{entry}, 0);

    const std::vector<int> empty(sys.net.num_places(), 0);
    std::vector<int> at_entry = empty;
    at_entry[entry] = 1;
    std::vector<int> at_ready = empty;
    at_ready[ready] = 1;
    std::vector<int> at_exit = empty;
    at_exit[exit] = 1;
    std::vector<int> at_done = empty;
    at_done[done] = 1;

    engine::ZoneGraph graph;
    const engine::SCVertex short_start = add_manual_state(graph, at_entry, 0);
    const engine::SCVertex short_ready = add_manual_state(graph, at_ready, 1);
    const engine::SCVertex short_exit = add_manual_state(graph, at_exit, 2);
    const engine::SCVertex short_done = add_manual_state(graph, at_done, 3);
    const engine::SCVertex long_start = add_manual_state(graph, at_entry, 4);
    const engine::SCVertex long_ready = add_manual_state(graph, at_ready, 5);
    const engine::SCVertex long_exit = add_manual_state(graph, at_exit, 6);
    const engine::SCVertex long_done = add_manual_state(graph, at_done, 7);
    add_manual_edge(graph, short_start, short_ready, get_core, 0, 0);
    add_manual_edge(graph, short_ready, short_exit, exec, 1, 1);
    add_manual_edge(graph, short_exit, short_done, consume, 0, 0);
    add_manual_edge(graph, long_start, long_ready, get_core, 0, 0);
    add_manual_edge(graph, long_ready, long_exit, exec, 9, 9);
    add_manual_edge(graph, long_exit, long_done, consume, 0, 0);

    const std::vector<engine::SCVertex> initials = {short_start, long_start};
    verify::MetricsAnalyzer analyzer(graph, sys.net, initials, &sys.trace, /*exact=*/true);
    const verify::MetricsReport report = analyzer.analyze();
    ASSERT_EQ(report.tasks.size(), 1u);
    EXPECT_TRUE(report.tasks.front().observed);
    EXPECT_EQ(report.tasks.front().activations, 1);
    EXPECT_EQ(report.tasks.front().wcrt.value, 9);

    verify::MetricsAnalyzer first_only(graph, sys.net, short_start, &sys.trace, /*exact=*/true);
    EXPECT_EQ(first_only.analyze().tasks.front().wcrt.value, 1);
}

TEST(MetricsTest, TarjanComponentsHandlesDeepGraphs)
{
    const std::size_t depth = 400000;
    std::vector<std::vector<std::size_t>> adjacency(depth);
    for (std::size_t v = 0; v + 1 < depth; ++v)
    {
        adjacency[v].push_back(v + 1);
    }
    const std::vector<char> in_subgraph(depth, 1);

    const std::vector<long long> component = verify::tarjan_components(adjacency, in_subgraph);
    ASSERT_EQ(component.size(), depth);
    std::set<long long> distinct(component.begin(), component.end());
    EXPECT_EQ(distinct.size(), depth);
    EXPECT_NE(component.front(), component.back());
}

} // namespace
