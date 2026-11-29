#include <gtest/gtest.h>
#include <vector>

#include "analysis/reachability/flat_sc_graph.h"
#include "analysis/reachability/ptpn_analysis.h"
#include "lower/tdg2pn/tdg2pn.h"
#include "tdg_test_helpers.h"

namespace {

TEST(FlatSCGraphTest, StoresVerticesAndEdgesDeterministically) {
  state_class::FlatSCGraph graph;
  EXPECT_EQ(graph.num_vertices(), 0u);
  EXPECT_EQ(graph.num_edges(), 0u);

  state_class::StateClass s0;
  s0.id = 0;
  s0.marking = {1, 0};
  state_class::StateClass s1;
  s1.id = 1;
  s1.marking = {0, 1};

  const auto v0 = graph.add_vertex(std::move(s0));
  const auto v1 = graph.add_vertex(std::move(s1));
  EXPECT_EQ(v0, 0u);
  EXPECT_EQ(v1, 1u);
  EXPECT_EQ(graph.num_vertices(), 2u);

  graph.add_edge(v0, v1, state_class::FiringEdge(2, 1, 3, 1, 3));
  graph.add_edge(v1, v0, state_class::FiringEdge(4, 0, 2, 0, 2));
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

TEST(FlatSCGraphTest, BuildIsIdenticalAndDeterministicAcrossRepeatedRuns) {
  const tdg::TDG tdg = ptpn_test::load_tdg("test/fixtures/l-bench/pipeline-20t-4c.json");
  petri::PTPN net;
  converter::TDG2PN::transform(tdg, net);

  state_class::StateClassReachabilityGraph g1(net);
  g1.build(10000);
  state_class::StateClassReachabilityGraph g2(net);
  g2.build(10000);

  const auto& s1 = g1.get_statistics();
  const auto& s2 = g2.get_statistics();
  EXPECT_EQ(s1.total_states, s2.total_states);
  EXPECT_EQ(s1.total_transitions, s2.total_transitions);
  EXPECT_EQ(s1.dedup_hits, s2.dedup_hits);
  EXPECT_EQ(g1.get_graph().num_vertices(), s1.total_states);
  EXPECT_EQ(g1.get_graph().num_edges(), s1.total_transitions);
}

}  // namespace
