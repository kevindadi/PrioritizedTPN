#include <algorithm>
#include <gtest/gtest.h>
#include <string>

#include "lower/lower.h"
#include "model/tdg/graph.h"
#include "test_helpers.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

TEST(LoweringCoreTest, MinimalIsomorphismHasNoSyntheticCpuOrRestartTransitions)
{
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::FixedRestart;
    g.start_bindings = {{"A", 1}};
    g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(2, 5)}));

    const auto sys = lower::lower_tdg(g);
    EXPECT_EQ(sys.net.num_places(), 1u);
    EXPECT_EQ(sys.net.num_transitions(), 1u);
    EXPECT_TRUE(sys.trace.cpu_places.empty());
    EXPECT_EQ(sys.net.place(PlaceId{0}).name, "A_ready");
    EXPECT_EQ(sys.net.transition(TransitionId{0}).name, "A_exec");
    EXPECT_TRUE(sys.net.post_arcs(TransitionId{0}).empty());
    EXPECT_EQ(sys.net.initial_marking()[0], 1);
}

TEST(LoweringCoreTest, PeriodicOffsetAndJitterArePhaseLockedWithoutDoubleJitter)
{
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.periodic_bindings.push_back(ptpn_test::make_periodic("T1", 20, /*offset=*/5, /*jitter=*/2));
    g.add_task(ptpn_test::make_task("T1", 0, 5, {ptpn_test::seg(1, 1)}, 15));

    const auto sys = lower::lower_tdg(g);
    bool checked_offset = false;
    bool checked_jitter = false;
    bool checked_fire = false;
    for (const auto &tr : sys.net.transitions())
    {
        if (tr.name == "T1_offset_fire")
        {
            checked_offset = true;
            EXPECT_EQ(tr.time_interval, petri::TimeInterval(5, 5));
            EXPECT_EQ(tr.core, kControlCore);
        }
        else if (tr.name == "T1_jitter")
        {
            checked_jitter = true;
            EXPECT_EQ(tr.time_interval, petri::TimeInterval(0, 2));
            EXPECT_EQ(tr.core, kControlCore);
        }
        else if (tr.name == "T1_fire")
        {
            checked_fire = true;
            EXPECT_EQ(tr.time_interval, petri::TimeInterval(20, 20));
            EXPECT_EQ(tr.core, kControlCore);
        }
    }
    EXPECT_TRUE(checked_offset);
    EXPECT_TRUE(checked_jitter);
    EXPECT_TRUE(checked_fire);
}

TEST(LoweringCoreTest, AndJoinXorBranchAndDelayedEdges)
{
    // AND-join: D executes only after BOTH B (core 0, 2) and C (core 1, 5..6) finish.
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"A", 1}};
        g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(1, 1)}));
        g.add_task(ptpn_test::make_task("B", 0, 5, {ptpn_test::seg(2, 2)}));
        g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(5, 6)}));
        auto d = ptpn_test::make_task("D", 0, 8, {ptpn_test::seg(1, 1)});
        d.join_policy = tdg::JoinPolicy::And;
        g.add_task(std::move(d));
        g.edges.push_back(ptpn_test::make_edge("A", "B"));
        g.edges.push_back(ptpn_test::make_edge("A", "C"));
        g.edges.push_back(ptpn_test::make_edge("B", "D"));
        g.edges.push_back(ptpn_test::make_edge("C", "D"));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        const auto *dm = ptpn_test::find_task(*wf.report, "D");
        ASSERT_NE(dm, nullptr);
        EXPECT_EQ(dm->activations, 1);
        EXPECT_EQ(dm->bcrt.value, 1);
        EXPECT_EQ(dm->wcrt.value, 1);
    }

    // XOR-branch: B and C are mutually exclusive targets of A (never simultaneously marked).
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"A", 1}};
        g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(1, 1)}));
        g.add_task(ptpn_test::make_task("B", 0, 5, {ptpn_test::seg(2, 2)}));
        g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(4, 4)}));
        g.edges.push_back(ptpn_test::make_edge("A", "B", tdg::EdgeKind::Branch));
        g.edges.push_back(ptpn_test::make_edge("A", "C", tdg::EdgeKind::Branch));

        verify::AnalysisOptions opts;
        opts.build_scg_graph = true;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.graph.has_value());
        const PlaceId b_ready = wf.system.trace.find_task("B")->entry_place;
        const PlaceId c_ready = wf.system.trace.find_task("C")->entry_place;
        for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
        {
            const auto &m = wf.graph->discrete(v).marking;
            EXPECT_FALSE(m[b_ready.index()] > 0 && m[c_ready.index()] > 0);
        }
    }
}

TEST(LoweringCoreTest, ExplicitSegmentsSelfSuspensionFreesCoreAndHandOverHandLocks)
{
    // High-priority task H on Core 0 runs compute [1,1], off-CPU suspend [4,4], compute [1,1].
    // Low-priority task L on Core 0 ([3,3]) executes DURING H's self-suspension and finishes at t=4!
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"H", 1}, {"L", 1}};

    tdg::TaskSpec h;
    h.id = "H";
    h.core = 0;
    h.has_core = true;
    h.priority = 10;
    h.has_priority = true;
    h.deadline = 10;
    h.has_deadline = true;
    h.segments = {
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Suspend, "suspend", 4, 4, std::nullopt, std::nullopt, {}, false},
        tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
    };
    g.add_task(std::move(h));
    g.add_task(ptpn_test::make_task("L", 0, 1, {ptpn_test::seg(3, 3)}, 10));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "H")->wcrt.value, 6);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "L")->wcrt.value, 4);
}

TEST(LoweringCoreTest, BoundedFifoChannelDetectsOverflowAndDropOnFull)
{
    auto build_channel_graph = [](tdg::OverrunPolicy overrun) {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"P", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("P", 2));
        g.add_task(ptpn_test::make_task("P", 0, 10, {ptpn_test::seg(1, 1)}, 10));
        g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(5, 5)}, 20));
        auto ch = ptpn_test::make_edge("P", "C", tdg::EdgeKind::Channel);
        ch.buffer_size = 1;
        ch.overrun_policy = overrun;
        g.edges.push_back(std::move(ch));
        return g;
    };

    const auto ovf_wf = ptpn_test::run_workflow(build_channel_graph(tdg::OverrunPolicy::Queue));
    ASSERT_TRUE(ovf_wf.report.has_value());
    ASSERT_EQ(ovf_wf.report->channels.size(), 1u);
    EXPECT_TRUE(ovf_wf.report->channels[0].overflow);
    EXPECT_EQ(ovf_wf.report->schedulability, verify::Schedulability::Unschedulable);

    const auto drop_wf = ptpn_test::run_workflow(build_channel_graph(tdg::OverrunPolicy::Drop));
    ASSERT_TRUE(drop_wf.report.has_value());
    ASSERT_EQ(drop_wf.report->channels.size(), 1u);
    EXPECT_FALSE(drop_wf.report->channels[0].overflow);
}

} // namespace
