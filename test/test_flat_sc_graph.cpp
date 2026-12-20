#include <gtest/gtest.h>
#include <vector>

#include "engine/explorer.h"
#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "tdg_test_helpers.h"

namespace
{

using namespace ptpn;

TEST(FlatSCGraphTest, StoresVerticesAndEdgesDeterministically)
{
    engine::ZoneGraph graph;
    EXPECT_EQ(graph.num_vertices(), 0u);
    EXPECT_EQ(graph.num_edges(), 0u);

    engine::StateClass s0;
    s0.id = 0;
    s0.marking = {1, 0};
    engine::StateClass s1;
    s1.id = 1;
    s1.marking = {0, 1};

    const auto v0 = graph.add_vertex(s0);
    const auto v1 = graph.add_vertex(s1);
    EXPECT_EQ(v0, 0u);
    EXPECT_EQ(v1, 1u);
    EXPECT_EQ(graph.num_vertices(), 2u);

    graph.add_edge(v0, v1, engine::FiringEdge(2, 1, 3, 1, 3));
    graph.add_edge(v1, v0, engine::FiringEdge(4, 0, 2, 0, 2));
    EXPECT_EQ(graph.num_edges(), 2u);
    ASSERT_EQ(graph.out_edges(v0).size(), 1u);
    EXPECT_EQ(graph.out_edges(v0)[0].target, v1);
    EXPECT_EQ(graph.out_edges(v0)[0].weight.transition_id, 2);
    EXPECT_EQ(graph.out_edges(v0)[0].weight.dwell_max, 3);
    EXPECT_EQ(graph.vertex(v1).marking, (std::vector<int>{0, 1}));

    graph.clear();
    EXPECT_EQ(graph.num_vertices(), 0u);
    EXPECT_EQ(graph.num_edges(), 0u);
}

TEST(FlatSCGraphTest, BuildIsIdenticalAndDeterministicAcrossRepeatedRuns)
{
    const auto sys = ptpn_test::lower_tdg_file("benchmarks/fixtures/l-bench/pipeline-20t-4c.json");

    auto g1 = ptpn_test::make_explorer(sys);
    g1.build(10000);
    auto g2 = ptpn_test::make_explorer(sys);
    g2.build(10000);

    const auto &s1 = g1.statistics();
    const auto &s2 = g2.statistics();
    EXPECT_EQ(s1.total_states, s2.total_states);
    EXPECT_EQ(s1.total_transitions, s2.total_transitions);
    EXPECT_EQ(s1.dedup_hits, s2.dedup_hits);
    EXPECT_EQ(g1.graph().num_vertices(), s1.total_states);
    EXPECT_EQ(g1.graph().num_edges(), s1.total_transitions);
}

} // namespace
