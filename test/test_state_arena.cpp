#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <vector>

#include "analysis/reachability/flat_sc_graph.h"
#include "analysis/reachability/ptpn_analysis.h"
#include "analysis/reachability/state_arena.h"
#include "cli_test_helpers.h"
#include "lower/tdg2pn/tdg2pn.h"
#include "tdg_test_helpers.h"

namespace {

TEST(StateArenaTest, CompactVertexSizeAndLayoutSharing) {
  static_assert(sizeof(state_class::CompactVertex) <= 24,
                "CompactVertex must remain compact (24 bytes or less)");

  const tdg::TDG tdg = ptpn_test::load_tdg("test/fixtures/l-bench/pipeline-40t-8c-5l.json");
  petri::PTPN net;
  converter::TDG2PN::transform(tdg, net);

  state_class::StateClassReachabilityGraph graph(net);
  graph.build(10000);
  const auto& scg = graph.get_graph();

  ASSERT_GT(scg.num_vertices(), 100u);
  // 998 state classes share significantly fewer distinct discrete layouts.
  EXPECT_LT(scg.layouts().size(), scg.num_vertices());
  EXPECT_GT(scg.zone_arena().total_ints_allocated(), 0u);
}

TEST(StateArenaTest, ZoneArenaHandlesMultipleSlabsWithoutInvalidation) {
  state_class::ZoneArena arena;
  std::vector<const int*> ptrs;
  constexpr size_t kBlockInts = 10000;
  std::vector<int> sample(kBlockInts, 0);

  // Allocate > 320,000 ints to span at least two 1 MB (262,144-int) slabs.
  for (int b = 0; b < 35; ++b) {
    std::fill(sample.begin(), sample.end(), b + 42);
    const int* p = arena.allocate_copy(sample.data(), sample.size());
    ASSERT_NE(p, nullptr);
    ptrs.push_back(p);
  }
  EXPECT_GE(arena.slab_count(), 2u);
  for (int b = 0; b < 35; ++b) {
    EXPECT_EQ(ptrs[static_cast<size_t>(b)][0], b + 42);
    EXPECT_EQ(ptrs[static_cast<size_t>(b)][kBlockInts - 1], b + 42);
  }
}

TEST(StateArenaTest, StopOnMissHaltsEarlyWithDeadlineMissCounterexample) {
  const auto full = ptpn_test::run_cli(
      {"tdg", "-f", "test/fixtures/diagnostics/deadline-miss.json", "--diagnostics", "json"});
  ASSERT_EQ(full.exit_code, 6) << full.stdout_text << full.stderr_text;

  const auto early = ptpn_test::run_cli({"tdg", "-f", "test/fixtures/diagnostics/deadline-miss.json",
                                          "--stop-on-miss", "--diagnostics", "json"});
  ASSERT_EQ(early.exit_code, 6) << early.stdout_text << early.stderr_text;

  const auto full_env = nlohmann::json::parse(full.stdout_text);
  const auto early_env = nlohmann::json::parse(early.stdout_text);
  const size_t full_states = full_env.at("result").at("analysis").at("states").get<size_t>();
  const size_t early_states = early_env.at("result").at("analysis").at("states").get<size_t>();

  EXPECT_EQ(early_env.at("result").at("analysis").at("schedulable").get<bool>(), false);
  EXPECT_EQ(early_env.at("result").at("analysis").at("schedulability"), "unschedulable");
  EXPECT_LE(early_states, full_states);

  bool saw_miss_diag = false;
  bool saw_max_states_diag = false;
  for (const auto& d : early_env.at("diagnostics")) {
    if (d.at("code") == "R-ANA-002") {
      saw_miss_diag = true;
    }
    if (d.at("code") == "E-PERF-001") {
      saw_max_states_diag = true;
    }
  }
  EXPECT_TRUE(saw_miss_diag);
  EXPECT_FALSE(saw_max_states_diag);
}

}  // namespace
