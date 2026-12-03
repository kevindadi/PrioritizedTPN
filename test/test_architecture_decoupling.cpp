#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "common/ids.h"
#include "engine/explorer.h"
#include "engine/semantics.h"
#include "lower/trace.h"
#include "model/ptpn/interval.h"
#include "model/ptpn/net.h"
#include "model/tdg/policy.h"
#include "passes/cone_projection.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

// Verifies that the pure mathematical petri::Net + engine::StateClassExplorer +
// verify::MetricsAnalyzer operate cleanly with zero TDG metadata (trace == nullptr).
TEST(ArchitectureDecouplingTest, PurePetriNetExplorationWithoutTdgOrTrace)
{
    petri::Net net;
    const PlaceId p0 = net.add_place("p_start", 1, false);
    const PlaceId p1 = net.add_place("p_mid", 1, false);
    const PlaceId p2 = net.add_place("p_done", 1, false);
    net.set_initial_marking(p0, 1);

    const TransitionId t0 = net.add_transition("step_a", petri::TimeInterval{2, 4}, 10, 0, true);
    const TransitionId t1 = net.add_transition("step_b", petri::TimeInterval{1, 3}, 10, 0, true);
    net.set_pre_arc(p0, t0);
    net.set_post_arc(t0, p1);
    net.set_pre_arc(p1, t1);
    net.set_post_arc(t1, p2);

    engine::ExplorationConfig cfg;
    engine::StateClassExplorer explorer(net, cfg, std::make_unique<engine::DefaultPtpnRule>());
    explorer.build();

    EXPECT_EQ(explorer.statistics().total_states, 3u);
    EXPECT_EQ(explorer.statistics().total_transitions, 2u);
    EXPECT_FALSE(explorer.statistics().truncated);

    verify::MetricsAnalyzer analyzer(explorer.graph(), net, explorer.initial_vertices(),
                                     /*trace=*/nullptr, /*exact=*/true, /*wcrt_lb_valid=*/true);
    analyzer.set_overflowed_places(explorer.statistics().overflowed_places);
    const verify::MetricsReport report = analyzer.analyze();

    EXPECT_TRUE(report.bounded);
    EXPECT_TRUE(report.tasks.empty());
    EXPECT_EQ(report.states, 3u);
    EXPECT_EQ(report.max_tokens_per_place[p2.index()], 1);
}

// Verifies that passes (PIP/PCP/SRP, cone projection, probes, and metrics) read
// semantic sets from LoweringTrace without assuming TaskChainLayout or "get_core".
TEST(ArchitectureDecouplingTest, HandBuiltNonStandardTopologyWithLoweringTrace)
{
    lower::LoweredSystem sys;
    petri::Net &net = sys.net;

    const PlaceId cpu0 = net.add_place("custom_cpu_pool", 1, false);
    const PlaceId lock = net.add_place("custom_mutex_cell", 1, false);

    // Task High: arbitrary place/transition names, no "get_core" or chain order.
    const PlaceId h_entry = net.add_place("alpha_release", 1, false);
    const PlaceId h_req = net.add_place("alpha_req_res", 1, false);
    const PlaceId h_cs = net.add_place("alpha_in_cs", 1, false);
    const PlaceId h_exit = net.add_place("alpha_done", 1, false);
    net.set_initial_marking(cpu0, 1);
    net.set_initial_marking(lock, 1);
    net.set_initial_marking(h_entry, 1);

    const TransitionId h_disp = net.add_transition("alpha_dispatch", {0, 0}, 20, kControlCore, false);
    const TransitionId h_acq = net.add_transition("alpha_lock", {0, 0}, 20, 0, false);
    const TransitionId h_rel = net.add_transition("alpha_work_rel", {2, 2}, 20, 0, true);
    const TransitionId h_done = net.add_transition("alpha_retire", {0, 0}, 20, kControlCore, false);

    net.set_pre_arc(h_entry, h_disp);
    net.set_post_arc(h_disp, h_req);
    net.set_pre_arc(h_req, h_acq);
    net.set_pre_arc(lock, h_acq);
    net.set_post_arc(h_acq, h_cs);
    net.set_pre_arc(h_cs, h_rel);
    net.set_post_arc(h_rel, h_exit);
    net.set_post_arc(h_rel, lock);
    net.set_pre_arc(h_exit, h_done);

    // Populate semantic trace manually with non-standard topology.
    lower::LoweringTrace &trace = sys.trace;
    trace.policy = tdg::SchedulePolicy::Pip;
    trace.cpu_places = {cpu0};
    trace.lock_places["mutexA"] = lock;

    lower::TaskTrace high;
    high.name = "High";
    high.core = 0;
    high.priority = 20;
    high.wcet = 2;
    high.bcet = 2;
    high.deadline = 5;
    high.locks = {"mutexA"};
    high.entry_place = h_entry;
    high.exit_place = h_exit;
    high.all_places = {h_entry, h_req, h_cs, h_exit};
    high.in_flight_places = {h_entry, h_req, h_cs};
    high.admitted_places = {h_req, h_cs};
    high.all_transitions = {h_disp, h_acq, h_rel, h_done};
    high.exec_transitions = {h_rel};
    high.completion_transitions = {h_rel};
    high.lock_spans.push_back(lower::LockSpanTrace{
        .lock_name = "mutexA",
        .lock_place = lock,
        .request_places = {h_req},
        .acquire_transitions = {h_acq},
        .hold_places = {h_cs},
        .release_transitions = {h_rel},
    });
    trace.tasks.push_back(high);
    trace.rebuild_index();

    const lower::LoweredSystem cone = passes::project_task_cone(sys, "High");
    ASSERT_EQ(cone.trace.tasks.size(), 1u);
    EXPECT_EQ(cone.trace.tasks[0].name, "High");

    engine::ExplorationConfig cfg;
    cfg.completion_observation = true;
    engine::StateClassExplorer explorer(sys.net, cfg, passes::ext::make_scheduler_rule(trace.policy, sys.net, &trace),
                                        passes::build_job_probes(sys.net, trace));
    explorer.build();

    verify::MetricsAnalyzer analyzer(explorer.graph(), sys.net, explorer.initial_vertices(), &trace,
                                     /*exact=*/true, /*wcrt_lb_valid=*/true);
    analyzer.set_completion_observation(explorer.observation_active(), true);
    analyzer.set_overflowed_places(explorer.statistics().overflowed_places);
    const verify::MetricsReport report = analyzer.analyze();

    ASSERT_EQ(report.tasks.size(), 1u);
    EXPECT_TRUE(report.tasks[0].observed);
    EXPECT_EQ(report.tasks[0].wcrt.value, 2);
    EXPECT_TRUE(report.schedulable);
    ASSERT_EQ(report.locks.size(), 1u);
    EXPECT_EQ(report.locks[0].name, "mutexA");
    EXPECT_EQ(report.locks[0].worst_hold.value, 2);
}

} // namespace
