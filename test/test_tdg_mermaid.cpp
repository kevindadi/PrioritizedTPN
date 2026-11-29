#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <string>

#include "export/tdg_mermaid.h"
#include "model/tdg.h"
#include "model/types.h"
#include "tdg_test_helpers.h"

namespace {

std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

}  // namespace

TEST(TdgMermaidTest, HwMatchesGoldenAcrossPlatforms) {
  const tdg::TDG tdg = ptpn_test::load_tdg("test/fixtures/motivating-examples/hw.json");
  const std::string actual = tdg::to_mermaid_string(tdg);
  const std::string golden = read_text("test/golden/hw.tdg.mmd");
  EXPECT_EQ(actual, golden);
}

TEST(TdgMermaidTest, RendersSubgraphsLocksForkJoinDashedAndReservedNames) {
  tdg::TDG graph(2, 1);
  graph.start_tasks.push_back({"sensor", 1});
  graph.end_tasks.push_back("end");
  graph.periodic_tasks.push_back({"sensor", 100});
  graph.lock_set.insert("mutex1");
  graph.lock_set.insert("spin1");

  TaskNode sensor;
  sensor.name = "sensor";
  sensor.core = 0;
  sensor.priority = 10;
  sensor.deadline = 80;
  sensor.time = {{2, 3}};
  graph.all_task.emplace_back(sensor);
  graph.nodes_type.emplace("sensor", sensor);
  graph.task_allowed_cores["sensor"] = {0};

  TaskNode worker;
  worker.name = "worker";
  worker.core = 1;
  worker.priority = 20;
  worker.time = {{1, 2}, {3, 4}, {1, 1}};
  worker.lock = {"mutex1"};
  graph.all_task.emplace_back(worker);
  graph.nodes_type.emplace("worker", worker);
  graph.task_allowed_cores["worker"] = {0, 1};

  TaskNode end_task;
  end_task.name = "end";
  end_task.core = 1;
  end_task.priority = 5;
  end_task.time = {};  // pending
  graph.all_task.emplace_back(end_task);
  graph.nodes_type.emplace("end", end_task);
  graph.task_allowed_cores["end"] = {1};

  ForkTask fork_node{"__fork_1"};
  graph.nodes_type.emplace("__fork_1", fork_node);

  JoinTask join_node{"__join_1"};
  graph.nodes_type.emplace("__join_1", join_node);

  graph.tdg_edges.push_back({"sensor", "__fork_1", "", ""});
  graph.tdg_edges.push_back({"__fork_1", "worker", "", ""});
  graph.tdg_edges.push_back({"worker", "__join_1", "data \"ok\"", "dashed"});
  graph.tdg_edges.push_back({"__join_1", "end", "", ""});

  const std::string mmd = tdg::to_mermaid_string(graph);

  EXPECT_EQ(mmd.find("flowchart LR\n"), 0u);
  EXPECT_NE(mmd.find("  subgraph core_0[\"Core 0\"]\n"), std::string::npos);
  EXPECT_NE(mmd.find("    sensor[\"sensor [start]\\nprio=10 period=100 dl=80\\nexec=[2, 3]\"]\n"),
            std::string::npos);
  EXPECT_NE(mmd.find("  subgraph core_1[\"Core 1\"]\n"), std::string::npos);
  EXPECT_NE(mmd.find("    node_end[\"end [end]\\nprio=5\\ntime=pending\"]\n"), std::string::npos);
  EXPECT_NE(
      mmd.find("    worker[\"worker\\nprio=20 cores={0,1}\\npre=[1, 2], cs:mutex1=[3, 4], "
               "post=[1, 1]\\nlocks=[M]mutex1\"]\n"),
      std::string::npos);
  EXPECT_NE(mmd.find("  __fork_1{{\"__fork_1\\nfork\"}}\n"), std::string::npos);
  EXPECT_NE(mmd.find("  __join_1{{\"__join_1\\njoin\"}}\n"), std::string::npos);
  EXPECT_NE(mmd.find("  sensor --> __fork_1\n"), std::string::npos);
  EXPECT_NE(mmd.find("  __fork_1 --> worker\n"), std::string::npos);
  EXPECT_NE(mmd.find("  worker -. \"data #quot;ok#quot;\" .-> __join_1\n"), std::string::npos);
  EXPECT_NE(mmd.find("  __join_1 --> node_end\n"), std::string::npos);
}
