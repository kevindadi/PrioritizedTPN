#include <gtest/gtest.h>
#include <set>
#include <vector>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "engine/explorer.h"
#include "model/ptpn/net.h"

namespace
{

using namespace ptpn;
using engine::DBM;
using engine::StateClassExplorer;

std::set<std::vector<int>> reachable_markings(const engine::ZoneGraph &graph)
{
    std::set<std::vector<int>> markings;
    for (std::size_t v = 0; v < graph.num_vertices(); ++v)
    {
        markings.insert(graph.vertex(v).marking);
    }
    return markings;
}

petri::Net make_unbounded_clock_net()
{
    petri::Net net;
    const PlaceId tick_p = net.add_place("tick_p", 1);
    const PlaceId slow_p = net.add_place("slow_p", 1);
    const PlaceId slow_done = net.add_place("slow_done", 1);
    net.set_initial_marking(tick_p, 1);
    net.set_initial_marking(slow_p, 1);

    const TransitionId tick = net.add_transition("tick", petri::TimeInterval(1, 1), kInfTime, kControlCore);
    const TransitionId slow = net.add_transition("slow", petri::TimeInterval(5, kInfTime), kInfTime, kControlCore);
    net.set_pre_arc(tick_p, tick, 1);
    net.set_post_arc(tick, tick_p, 1);
    net.set_pre_arc(slow_p, slow, 1);
    net.set_post_arc(slow, slow_done, 1);
    return net;
}

petri::Net make_preemption_net()
{
    petri::Net net;
    const PlaceId low_in = net.add_place("low_in", 1);
    const PlaceId low_done = net.add_place("low_done", 1);
    const PlaceId high_in = net.add_place("high_in", 1);
    const PlaceId high_done = net.add_place("high_done", 1);
    net.set_initial_marking(low_in, 1);
    net.set_initial_marking(high_in, 1);

    const TransitionId low = net.add_transition("low", petri::TimeInterval(4, 6), 1, 0, true);
    const TransitionId high = net.add_transition("high", petri::TimeInterval(2, 3), 9, 0, false);
    net.set_pre_arc(low_in, low, 1);
    net.set_post_arc(low, low_done, 1);
    net.set_pre_arc(high_in, high, 1);
    net.set_post_arc(high, high_done, 1);
    return net;
}

TEST(DbmExtrapolationTest, RelaxesBoundsAboveKAndClampsBelowMinusK)
{
    DBM dbm(3);
    dbm.set_constraint(0, 1, -7);
    dbm.set_constraint(1, 0, 12);
    dbm.set_constraint(0, 2, -1);
    dbm.set_constraint(2, 0, 2);
    dbm.minimize();

    DBM original = dbm;
    dbm.extrapolate(5);

    EXPECT_TRUE(original.included_in(dbm));
    EXPECT_EQ(dbm.get_constraint(1, 0), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(0, 1), -6);
    EXPECT_EQ(dbm.get_constraint(2, 0), 2);
    EXPECT_EQ(dbm.get_constraint(0, 2), -1);
}

TEST(DbmExtrapolationTest, FrozenClockRowsAndColumnsAreUntouched)
{
    DBM dbm(3);
    dbm.set_constraint(0, 1, -7);
    dbm.set_constraint(1, 0, 12);
    dbm.set_constraint(0, 2, -8);
    dbm.set_constraint(2, 0, 9);
    dbm.minimize();
    dbm.freeze_clock(1);

    DBM original = dbm;
    dbm.extrapolate(5);

    EXPECT_TRUE(original.included_in(dbm));
    EXPECT_EQ(dbm.get_constraint(1, 0), 12);
    EXPECT_EQ(dbm.get_constraint(0, 1), -7);
    EXPECT_EQ(dbm.get_constraint(2, 0), 14);
    EXPECT_EQ(dbm.get_constraint(0, 2), -5);
}

TEST(ExtrapolationSemanticsTest, UnboundedIntervalNetBecomesFinite)
{
    const petri::Net without_net = make_unbounded_clock_net();
    StateClassExplorer without(without_net);
    without.build(200);
    EXPECT_TRUE(without.statistics().truncated);

    const petri::Net with_net = make_unbounded_clock_net();
    StateClassExplorer with(with_net);
    with.set_extrapolation(true);
    EXPECT_EQ(with.extrapolation_bound(), 5);
    with.build(200);
    EXPECT_FALSE(with.statistics().truncated);
    EXPECT_LT(with.statistics().total_states, 50u);

    EXPECT_EQ(reachable_markings(without.graph()), reachable_markings(with.graph()));
}

TEST(ExtrapolationSemanticsTest, PreemptionNetKeepsExactStateGraph)
{
    const petri::Net plain_net = make_preemption_net();
    StateClassExplorer plain(plain_net);
    plain.build(10000);
    ASSERT_FALSE(plain.statistics().truncated);

    const petri::Net extra_net = make_preemption_net();
    StateClassExplorer extra(extra_net);
    extra.set_extrapolation(true);
    extra.build(10000);
    ASSERT_FALSE(extra.statistics().truncated);

    EXPECT_EQ(reachable_markings(plain.graph()), reachable_markings(extra.graph()));
    EXPECT_LE(extra.statistics().total_states, plain.statistics().total_states);
}

TEST(ExtrapolationSemanticsTest, SBenchStyleFiniteNetIsUnchanged)
{
    const petri::Net plain_net = make_preemption_net();
    StateClassExplorer plain(plain_net);
    plain.build(10000);

    const petri::Net extra_net = make_preemption_net();
    StateClassExplorer extra(extra_net);
    extra.set_extrapolation(true);
    extra.build(10000);

    EXPECT_EQ(extra.statistics().total_states, plain.statistics().total_states);
    EXPECT_EQ(extra.statistics().total_transitions, plain.statistics().total_transitions);
}

} // namespace
