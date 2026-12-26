// ============================================================================
// File: test/test_lowering_core.cpp
// Role: Formal unit & regression tests for Minimal Isomorphic Lowering (L_min)
//       and static TDG validation: `<id>_idle` P-invariant & FIFO channel
//       preservation (#68), delayed XOR branch & Empty broadcast & validator
//       structural guards (#69), sporadic jitter, RM/DM segment-priority,
//       spin_lock_irqsave wait-phase masking, conservative speed scaling, and
//       resource/deadline validation (#70).
// ============================================================================

#include <algorithm>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/diagnostics.h"
#include "lower/lower.h"
#include "model/tdg/graph.h"
#include "model/tdg/validate.h"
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
    // AND-join + non-zero delayed Precedence edge:
    // A [1,1] -> B [2,2] (0-delay) and A -> C [5,6] (delay [3,5]); D (AND-join) runs [1,1]
    // only after BOTH B and delayed C finish.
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
        g.edges.push_back(ptpn_test::make_edge("A", "C", tdg::EdgeKind::Precedence, 3, 5));
        g.edges.push_back(ptpn_test::make_edge("B", "D"));
        g.edges.push_back(ptpn_test::make_edge("C", "D"));
        g.chains.push_back(tdg::EndToEndChain{"c_acd", {"A", "C", "D"}, 20, true, tdg::ChainSemantics::Precedence});

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        bool found_delay_tr = false;
        for (const auto &tr : wf.system.net.transitions())
        {
            if (tr.name == "A_to_C")
            {
                found_delay_tr = true;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(3, 5));
                EXPECT_EQ(tr.core, kControlCore);
            }
        }
        EXPECT_TRUE(found_delay_tr);

        const auto *dm = ptpn_test::find_task(*wf.report, "D");
        ASSERT_NE(dm, nullptr);
        EXPECT_EQ(dm->activations, 1);
        EXPECT_EQ(dm->bcrt.value, 1);
        EXPECT_EQ(dm->wcrt.value, 1);
        // End-to-end A(1) + delay[3,5] + C[5,6] + D(1) = [10, 13].
        const auto *ch = ptpn_test::find_chain(*wf.report, "c_acd");
        ASSERT_NE(ch, nullptr);
        EXPECT_EQ(ch->bcrt.value, 10);
        EXPECT_EQ(ch->wcrt.value, 13);
    }

    // Delayed XOR-branch: A branches to B with delay [1, 1] OR to C with delay [5, 5].
    // Immediate [0, 0] choice transitions decouple selection from per-branch delay buffers
    // so BOTH B and slower C are mutually exclusive AND reachable (slower C is never starved!).
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"A", 1}};
        g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(1, 1)}));
        g.add_task(ptpn_test::make_task("B", 0, 5, {ptpn_test::seg(2, 2)}));
        g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(4, 4)}));
        g.edges.push_back(ptpn_test::make_edge("A", "B", tdg::EdgeKind::Branch, 1, 1));
        g.edges.push_back(ptpn_test::make_edge("A", "C", tdg::EdgeKind::Branch, 5, 5));

        verify::AnalysisOptions opts;
        opts.build_scg_graph = true;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.graph.has_value());
        ASSERT_TRUE(wf.report.has_value());

        int choose_count = 0;
        bool saw_b_delay = false;
        bool saw_c_delay = false;
        for (const auto &tr : wf.system.net.transitions())
        {
            if (tr.name.find("A_choose_") == 0)
            {
                ++choose_count;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(0, 0));
            }
            if (tr.name.find("A_branch_B_") == 0)
            {
                saw_b_delay = true;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(1, 1));
            }
            if (tr.name.find("A_branch_C_") == 0)
            {
                saw_c_delay = true;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(5, 5));
            }
        }
        EXPECT_EQ(choose_count, 2);
        EXPECT_TRUE(saw_b_delay);
        EXPECT_TRUE(saw_c_delay);

        const PlaceId b_ready = wf.system.trace.find_task("B")->entry_place;
        const PlaceId c_ready = wf.system.trace.find_task("C")->entry_place;
        bool b_reached = false;
        bool c_reached = false;
        for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
        {
            const auto &m = wf.graph->discrete(v).marking;
            EXPECT_FALSE(m[b_ready.index()] > 0 && m[c_ready.index()] > 0);
            b_reached = b_reached || m[b_ready.index()] > 0;
            c_reached = c_reached || m[c_ready.index()] > 0;
        }
        EXPECT_TRUE(b_reached);
        EXPECT_TRUE(c_reached);
        EXPECT_TRUE(ptpn_test::find_task(*wf.report, "B")->observed);
        EXPECT_TRUE(ptpn_test::find_task(*wf.report, "C")->observed);
    }
}

TEST(LoweringCoreTest, ExplicitSegmentsSelfSuspensionFreesCoreAndHandOverHandLocks)
{
    // Part 1: Self-suspension frees Core 0 while H suspends off-CPU [4, 4].
    // Low-priority L ([3, 3]) runs during H's suspension and finishes at t=4!
    {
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

    // Part 2: Non-LIFO hand-over-hand locking:
    // T (Core 0): Acquire(mutex_1) -> Compute[2,2] -> Acquire(mutex_2) -> Release(mutex_1)
    //             -> Compute[2,2] -> Release(mutex_2).
    // U (Core 1, offset=1): Acquire(mutex_1) -> Compute[1,1] -> Release(mutex_1).
    // T releases mutex_1 at t=2 while STILL holding mutex_2 over [2,4], so U runs [2,3]
    // concurrently with T's second compute segment -> WCRT(U) = 2 (NOT 4 under LIFO!).
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.shared_locks = {"mutex_1", "mutex_2"};
        g.start_bindings = {{"T", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("U", 50, /*offset=*/1));

        tdg::TaskSpec t;
        t.id = "T";
        t.core = 0;
        t.has_core = true;
        t.priority = 10;
        t.has_priority = true;
        t.deadline = 10;
        t.has_deadline = true;
        t.segments = {
            tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_2", false},
            tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_2", false},
        };
        g.add_task(std::move(t));

        tdg::TaskSpec u;
        u.id = "U";
        u.core = 1;
        u.has_core = true;
        u.priority = 10;
        u.has_priority = true;
        u.deadline = 10;
        u.has_deadline = true;
        u.segments = {
            tdg::TaskSegment{tdg::SegmentKind::Acquire, "acquire", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 1, 1, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Release, "release", 0, 0, std::nullopt, std::nullopt, "mutex_1", false},
        };
        g.add_task(std::move(u));

        const auto wf = ptpn_test::run_workflow(g);
        ASSERT_TRUE(wf.report.has_value());
        const auto *tt = wf.system.trace.find_task("T");
        ASSERT_NE(tt, nullptr);
        ASSERT_EQ(tt->lock_spans.size(), 2u);
        const lower::LockSpanTrace *span1 = nullptr;
        const lower::LockSpanTrace *span2 = nullptr;
        for (const auto &sp : tt->lock_spans)
        {
            if (sp.lock_name == "mutex_1")
            {
                span1 = &sp;
            }
            else if (sp.lock_name == "mutex_2")
            {
                span2 = &sp;
            }
        }
        ASSERT_NE(span1, nullptr);
        ASSERT_NE(span2, nullptr);
        EXPECT_FALSE(span1->hold_places.empty());
        EXPECT_FALSE(span2->hold_places.empty());
        // Non-LIFO: mutex_1 and mutex_2 have disjoint release transitions and distinct hold spans.
        EXPECT_NE(span1->release_transitions, span2->release_transitions);
        EXPECT_NE(span1->hold_places, span2->hold_places);

        EXPECT_EQ(ptpn_test::find_task(*wf.report, "T")->wcrt.value, 4);
        EXPECT_EQ(ptpn_test::find_task(*wf.report, "U")->wcrt.value, 2);
    }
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

TEST(LoweringCoreTest, MultiSegmentIdleInvariantSerializesOverrunAndPreservesChannelMessages)
{
    // Issue #68: Multi-segment task `<id>_idle` enforces P-invariant
    // `M(<id>_idle) + sum_{p in admitted_places} M(p) == 1`, serializing Queue overruns
    // cleanly while preserving waiting entry tokens.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"T", 1}};
        g.periodic_bindings.push_back(ptpn_test::make_periodic("T", 3));

        tdg::TaskSpec t;
        t.id = "T";
        t.core = 0;
        t.has_core = true;
        t.priority = 5;
        t.has_priority = true;
        t.overrun_policy = tdg::OverrunPolicy::Queue;
        t.queue_depth = 2;
        t.segments = {
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
        };
        g.add_task(std::move(t));

        verify::AnalysisOptions opts;
        opts.build_scg_graph = true;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.graph.has_value());

        const auto *tt = wf.system.trace.find_task("T");
        ASSERT_NE(tt, nullptr);
        PlaceId idle_place = kInvalidPlace;
        for (std::size_t p = 0; p < wf.system.net.num_places(); ++p)
        {
            if (wf.system.net.place(PlaceId{p}).name == "T_idle")
            {
                idle_place = PlaceId{p};
                break;
            }
        }
        ASSERT_TRUE(idle_place.is_valid());
        EXPECT_EQ(wf.system.net.place(idle_place).capacity, 1);
        EXPECT_EQ(wf.system.net.initial_marking()[idle_place.index()], 1);
        EXPECT_EQ(std::find(tt->all_places.begin(), tt->all_places.end(), idle_place), tt->all_places.end());
        EXPECT_EQ(std::find(tt->in_flight_places.begin(), tt->in_flight_places.end(), idle_place),
                  tt->in_flight_places.end());
        EXPECT_EQ(std::find(tt->admitted_places.begin(), tt->admitted_places.end(), idle_place),
                  tt->admitted_places.end());

        bool saw_waiting_overrun = false;
        for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
        {
            const auto &m = wf.graph->discrete(v).marking;
            int admitted_sum = 0;
            for (const PlaceId ap : tt->admitted_places)
            {
                admitted_sum += m[ap.index()];
            }
            EXPECT_EQ(m[idle_place.index()] + admitted_sum, 1);
            if (m[idle_place.index()] == 0 && m[tt->entry_place.index()] > 0)
            {
                saw_waiting_overrun = true;
            }
        }
        EXPECT_TRUE(saw_waiting_overrun);
    }

    // FIFO channel feeding a multi-segment consumer: producer emits a 2nd message at t=1 while
    // consumer is busy with its initial pre-queued message [0,4]; `<id>_idle` preserves the 2nd
    // buffered message without loss!
    {
        tdg::Graph g;
        g.platform.num_cpus = 2;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.start_bindings = {{"P1", 1}};
        g.add_task(ptpn_test::make_task("P1", 0, 10, {ptpn_test::seg(1, 1)}));

        tdg::TaskSpec c;
        c.id = "C";
        c.core = 1;
        c.has_core = true;
        c.priority = 5;
        c.has_priority = true;
        c.segments = {
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
            tdg::TaskSegment{tdg::SegmentKind::Compute, "compute", 2, 2, true, std::nullopt, {}, false},
        };
        g.add_task(std::move(c));

        auto ch = ptpn_test::make_edge("P1", "C", tdg::EdgeKind::Channel);
        ch.buffer_size = 3;
        ch.initial_tokens = 1; // 1 pre-queued message + 1 produced by P1 at t=1 = 2 messages total
        ch.overrun_policy = tdg::OverrunPolicy::Queue;
        g.edges.push_back(std::move(ch));

        verify::AnalysisOptions opts;
        opts.build_scg_graph = true;
        const auto wf = ptpn_test::run_workflow(g, opts);
        ASSERT_TRUE(wf.report.has_value());
        ASSERT_TRUE(wf.graph.has_value());
        ASSERT_EQ(wf.report->channels.size(), 1u);
        EXPECT_FALSE(wf.report->channels[0].overflow);

        // Verify C preserves BOTH messages across consumer overrun:
        // 1) A state exists where Job 1 is busy (C_idle == 0) while Job 2 waits in buffer_place,
        // 2) C's completion transition fires TWICE along the deterministic run (total time 8),
        // 3) Terminal state drains buffer_place to 0 and restores C_idle == 1.
        const auto *ct = wf.system.trace.find_task("C");
        ASSERT_NE(ct, nullptr);
        ASSERT_EQ(wf.system.trace.channels.size(), 1u);
        const PlaceId buf_p = wf.system.trace.channels[0].buffer_place;
        PlaceId c_idle = kInvalidPlace;
        for (std::size_t p = 0; p < wf.system.net.num_places(); ++p)
        {
            if (wf.system.net.place(PlaceId{p}).name == "C_idle")
            {
                c_idle = PlaceId{p};
                break;
            }
        }
        ASSERT_TRUE(c_idle.is_valid());
        ASSERT_EQ(ct->completion_transitions.size(), 1u);
        const int comp_tid = static_cast<int>(ct->completion_transitions[0].index());

        bool saw_buffered_during_overrun = false;
        int c_completions = 0;
        long long total_dwell = 0;
        engine::SCVertex cur = 0;
        for (std::size_t step = 0; step < 32; ++step)
        {
            const auto &m = wf.graph->discrete(cur).marking;
            if (m[c_idle.index()] == 0 && m[buf_p.index()] > 0)
            {
                saw_buffered_during_overrun = true;
            }
            const auto &edges = wf.graph->out_edges(cur);
            if (edges.empty())
            {
                EXPECT_EQ(m[buf_p.index()], 0);
                EXPECT_EQ(m[c_idle.index()], 1);
                break;
            }
            ASSERT_EQ(edges.size(), 1u);
            if (edges[0].weight.transition_id == comp_tid)
            {
                ++c_completions;
            }
            total_dwell += edges[0].weight.dwell_max;
            cur = edges[0].target;
        }
        EXPECT_TRUE(saw_buffered_during_overrun);
        EXPECT_EQ(c_completions, 2);
        EXPECT_EQ(total_dwell, 8);
    }
}

TEST(LoweringCoreTest, EmptyNodeMultiOutPrecedenceBroadcastsToAllSuccessors)
{
    // Issue #69: An Empty sync node with multiple outgoing Precedence edges MUST emit a
    // broadcast transition so BOTH successors execute concurrently (not XOR choice!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A", 1}};
    g.add_task(ptpn_test::make_task("A", 0, 10, {ptpn_test::seg(1, 1)}));

    tdg::SyncNodeSpec empty;
    empty.id = "E";
    empty.kind = tdg::SyncNodeSpec::Kind::Empty;
    g.add_sync(std::move(empty));

    g.add_task(ptpn_test::make_task("B", 0, 5, {ptpn_test::seg(2, 2)}));
    g.add_task(ptpn_test::make_task("C", 1, 5, {ptpn_test::seg(3, 3)}));
    g.edges.push_back(ptpn_test::make_edge("A", "E"));
    g.edges.push_back(ptpn_test::make_edge("E", "B"));
    g.edges.push_back(ptpn_test::make_edge("E", "C"));

    verify::AnalysisOptions opts;
    opts.build_scg_graph = true;
    const auto wf = ptpn_test::run_workflow(g, opts);
    ASSERT_TRUE(wf.graph.has_value());
    ASSERT_TRUE(wf.report.has_value());

    bool has_bcast = false;
    for (const auto &tr : wf.system.net.transitions())
    {
        if (tr.name == "E_bcast")
        {
            has_bcast = true;
            EXPECT_EQ(tr.time_interval, petri::TimeInterval(0, 0));
        }
    }
    EXPECT_TRUE(has_bcast);

    const PlaceId b_ready = wf.system.trace.find_task("B")->entry_place;
    const PlaceId c_ready = wf.system.trace.find_task("C")->entry_place;
    bool saw_both_marked = false;
    for (engine::SCVertex v = 0; v < wf.graph->num_vertices(); ++v)
    {
        const auto &m = wf.graph->discrete(v).marking;
        if (m[b_ready.index()] > 0 && m[c_ready.index()] > 0)
        {
            saw_both_marked = true;
        }
    }
    EXPECT_TRUE(saw_both_marked);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "B")->activations, 1);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "C")->activations, 1);
}

TEST(LoweringCoreTest, ValidatorRejectsAndJoinWithStartOrPeriodicAndOrphanForkJoin)
{
    // Issue #69: JoinPolicy::And + start / periodic rejected; orphan Fork / Join rejected.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.start_bindings = {{"D", 1}};
        auto d = ptpn_test::make_task("D", 0, 5, {ptpn_test::seg(1, 1)});
        d.join_policy = tdg::JoinPolicy::And;
        g.add_task(std::move(d));

        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "task:D"));
    }
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.periodic_bindings.push_back(ptpn_test::make_periodic("D", 10));
        auto d = ptpn_test::make_task("D", 0, 5, {ptpn_test::seg(1, 1)});
        d.join_policy = tdg::JoinPolicy::And;
        g.add_task(std::move(d));

        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "task:D"));
    }
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        tdg::SyncNodeSpec fork;
        fork.id = "F_orphan";
        fork.kind = tdg::SyncNodeSpec::Kind::Fork;
        g.add_sync(std::move(fork));
        tdg::SyncNodeSpec join;
        join.id = "J_orphan";
        join.kind = tdg::SyncNodeSpec::Kind::Join;
        g.add_sync(std::move(join));
        g.add_task(ptpn_test::make_task("T", 0, 5, {ptpn_test::seg(1, 1)}));
        g.edges.push_back(ptpn_test::make_edge("F_orphan", "T"));

        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "node:F_orphan"));
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "node:J_orphan"));
    }
}

TEST(LoweringCoreTest, SporadicJitterLoweringAndJitterGePeriodRejection)
{
    // Issue #70: Sporadic binding with 0 < jitter < period lowers cleanly with `[P, inf)` + `[0, J]`.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = tdg::SchedulePolicy::Fixed;
        g.periodic_bindings.push_back(ptpn_test::make_periodic("S", 10, /*offset=*/0, /*jitter=*/3, /*sporadic=*/true));
        g.add_task(ptpn_test::make_task("S", 0, 5, {ptpn_test::seg(1, 1)}, 10));

        Diagnostics diags;
        const auto vres = tdg::validate_graph(g, false, &diags);
        EXPECT_TRUE(vres.success);

        const auto sys = lower::lower_tdg(g);
        bool saw_fire = false;
        bool saw_jitter = false;
        for (const auto &tr : sys.net.transitions())
        {
            if (tr.name == "S_fire")
            {
                saw_fire = true;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(10, kInfTime));
                EXPECT_EQ(tr.core, kControlCore);
            }
            else if (tr.name == "S_jitter")
            {
                saw_jitter = true;
                EXPECT_EQ(tr.time_interval, petri::TimeInterval(0, 3));
                EXPECT_EQ(tr.core, kControlCore);
            }
        }
        EXPECT_TRUE(saw_fire);
        EXPECT_TRUE(saw_jitter);
    }

    // `jitter >= period` is rejected by validate_graph (both sporadic and periodic).
    for (bool sporadic : {false, true})
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.periodic_bindings.push_back(ptpn_test::make_periodic("T", 10, 0, /*jitter=*/10, sporadic));
        g.add_task(ptpn_test::make_task("T", 0, 5, {ptpn_test::seg(1, 1)}, 10));

        Diagnostics diags;
        const auto vres = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(vres.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-027", "task:T"));
    }
}

TEST(LoweringCoreTest, RmDmRejectsPerSegmentPriorityOverride)
{
    for (tdg::SchedulePolicy pol : {tdg::SchedulePolicy::Rm, tdg::SchedulePolicy::Dm})
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.policy = pol;
        g.periodic_bindings.push_back(ptpn_test::make_periodic("T", 10));
        g.add_task(ptpn_test::make_task("T", 0, 5, {ptpn_test::seg(2, 2, true, /*seg_prio=*/99)}, 10));

        Diagnostics diags;
        const auto vres = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(vres.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-015", "task:T"));
    }
}

TEST(LoweringCoreTest, SpinLockIrqsaveMasksMaskableIsrDuringWaitAndAcquire)
{
    // Issue #70: spin_lock_irqsave (`disable_irq=true`) masks maskable IRQs across BOTH
    // the spin-wait request place and the held critical section.
    // Core 1 Holder holds `spin_irq` for [0, 5].
    // Core 0 Waiter runs pre-CS [0, 1], enters spin-wait [1, 5] (IRQ masked!), holds CS [5, 7], post [7, 8].
    // Maskable IRQ arrives on Core 0 at t=2 -> masked until Waiter releases `spin_irq` at t=7!
    // IRQ then preempts Waiter's post-CS and runs [7, 9] -> WCRT(IRQ) = 9 - 2 = 7 (NOT 2!).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.resources.push_back(ptpn_test::make_resource("spin_irq", tdg::LockKind::Spin, 1, 1, /*disable_irq=*/true));
    g.start_bindings = {{"Holder", 1}, {"Waiter", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("IRQ", 50, /*offset=*/2));

    g.add_task(ptpn_test::make_task(
        "Holder", 1, 10, {ptpn_test::seg(0, 0), ptpn_test::seg(5, 5), ptpn_test::seg(0, 0)}, 20, {"spin_irq"}));
    g.add_task(ptpn_test::make_task(
        "Waiter", 0, 1, {ptpn_test::seg(1, 1), ptpn_test::seg(2, 2), ptpn_test::seg(1, 1)}, 20, {"spin_irq"}));
    g.add_task(ptpn_test::make_isr("IRQ", 0, 10, {ptpn_test::seg(2, 2)}, /*maskable=*/true, /*nested=*/false, 20));

    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());

    const auto *wt = wf.system.trace.find_task("Waiter");
    ASSERT_NE(wt, nullptr);
    ASSERT_EQ(wt->lock_spans.size(), 1u);
    for (const PlaceId rp : wt->lock_spans[0].request_places)
    {
        EXPECT_NE(std::find(wt->irq_mask_hold_places.begin(), wt->irq_mask_hold_places.end(), rp),
                  wt->irq_mask_hold_places.end());
    }
    for (const PlaceId hp : wt->lock_spans[0].hold_places)
    {
        EXPECT_NE(std::find(wt->irq_mask_hold_places.begin(), wt->irq_mask_hold_places.end(), hp),
                  wt->irq_mask_hold_places.end());
    }
    for (const TransitionId acq : wt->lock_spans[0].acquire_transitions)
    {
        EXPECT_NE(std::find(wt->irq_masked_transitions.begin(), wt->irq_masked_transitions.end(), acq),
                  wt->irq_masked_transitions.end());
    }

    EXPECT_EQ(ptpn_test::find_task(*wf.report, "IRQ")->wcrt.value, 7);
    EXPECT_EQ(ptpn_test::find_task(*wf.report, "Waiter")->wcrt.value, 10);
}

TEST(LoweringCoreTest, HeterogeneousSpeedScalingConservativeBoundsAndOverflow)
{
    // Issue #70: Conservative floor(min / speed) and ceil(max / speed), exact for integer
    // quotients, and throwing std::overflow_error (caught by validate_graph as E-VAL-016).
    tdg::Graph g;
    g.platform.num_cpus = 2;
    tdg::CoreSpec fast;
    fast.id = 0;
    fast.type = "fast";
    fast.speed = 3.0;
    tdg::CoreSpec tiny;
    tiny.id = 1;
    tiny.type = "tiny";
    tiny.speed = 1e-6;
    g.platform.cores = {fast, tiny};

    g.add_task(ptpn_test::make_task("T_frac", 0, 5, {ptpn_test::seg(4, 4)}, 20));
    g.add_task(ptpn_test::make_task("T_exact", 0, 5, {ptpn_test::seg(6, 6)}, 20));

    const auto scaled_frac = g.effective_time_for_core(*g.find_task("T_frac"), 0);
    ASSERT_EQ(scaled_frac.size(), 1u);
    EXPECT_EQ(scaled_frac[0].min, 1); // floor(4 / 3) = 1
    EXPECT_EQ(scaled_frac[0].max, 2); // ceil(4 / 3) = 2

    const auto scaled_exact = g.effective_time_for_core(*g.find_task("T_exact"), 0);
    ASSERT_EQ(scaled_exact.size(), 1u);
    EXPECT_EQ(scaled_exact[0].min, 2);
    EXPECT_EQ(scaled_exact[0].max, 2);

    // Overflowing speed scaling throws std::overflow_error and fails validation with E-VAL-016.
    g.add_task(ptpn_test::make_task("T_ovf", 1, 5, {ptpn_test::seg(10000, 10000)}, 20));
    EXPECT_THROW(static_cast<void>(g.effective_time_for_core(*g.find_task("T_ovf"), 1)), std::overflow_error);

    Diagnostics diags;
    const auto vres = tdg::validate_graph(g, false, &diags);
    EXPECT_FALSE(vres.success);
    EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-016", "task:T_ovf"));
}

TEST(LoweringCoreTest, ValidatorRejectsDuplicateLegacyLocksZeroDeadlineAndZeroInitSemaphore)
{
    // Duplicate lock in legacy locks array -> E-VAL-015.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.shared_locks = {"mutex_a"};
        g.add_task(ptpn_test::make_task(
            "T_dup", 0, 5,
            {ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1),
             ptpn_test::seg(1, 1)},
            10, {"mutex_a", "mutex_a"}));
        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-015", "task:T_dup"));
    }

    // Explicit deadline == 0 -> E-VAL-007.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        auto t = ptpn_test::make_task("T_dl0", 0, 5, {ptpn_test::seg(1, 1)});
        t.has_deadline = true;
        t.deadline = 0;
        g.add_task(std::move(t));
        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-007", "task:T_dl0"));
    }

    // Counting Semaphore with initial_tokens == 0 -> E-VAL-014.
    {
        tdg::Graph g;
        g.platform.num_cpus = 1;
        g.resources.push_back(ptpn_test::make_resource("sem_zero", tdg::LockKind::Semaphore, 2, /*init=*/0));
        g.add_task(ptpn_test::make_task(
            "T_sem", 0, 5, {ptpn_test::seg(1, 1), ptpn_test::seg(1, 1), ptpn_test::seg(1, 1)}, 10, {"sem_zero"}));
        Diagnostics diags;
        const auto res = tdg::validate_graph(g, false, &diags);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-014", "lock:sem_zero"));
    }
}

} // namespace
