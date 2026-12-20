#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <string>

#include "io/mermaid_writer.h"
#include "model/tdg/graph.h"
#include "tdg_test_helpers.h"

namespace
{

using namespace ptpn;

std::string read_text(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

} // namespace

TEST(TdgMermaidTest, HwMatchesGoldenAcrossPlatforms)
{
    const tdg::Graph graph = ptpn_test::load_tdg("benchmarks/fixtures/motivating-examples/hw.json");
    const std::string actual = io::format_tdg_mermaid(graph);
    const std::string golden = read_text("test/golden/hw.tdg.mmd");
    EXPECT_EQ(actual, golden);
}

TEST(TdgMermaidTest, RendersSubgraphsLocksForkJoinDashedAndReservedNames)
{
    tdg::Graph graph;
    graph.platform.num_cpus = 2;
    graph.platform.cores_per_cpu = 1;
    graph.start_bindings.push_back({"sensor", 1});
    graph.end_tasks.push_back("end");
    graph.periodic_bindings.push_back({"sensor", 100});
    graph.shared_locks = {"mutex1", "spin1"};

    tdg::TaskSpec sensor;
    sensor.id = "sensor";
    sensor.core = 0;
    sensor.priority = 10;
    sensor.deadline = 80;
    sensor.has_deadline = true;
    sensor.time = {{2, 3}};
    sensor.allowed_cores = {0};
    sensor.has_allowed_cores = true;
    graph.add_task(sensor);

    tdg::TaskSpec worker;
    worker.id = "worker";
    worker.core = 1;
    worker.priority = 20;
    worker.time = {{1, 2}, {3, 4}, {1, 1}};
    worker.locks = {"mutex1"};
    worker.allowed_cores = {0, 1};
    worker.has_allowed_cores = true;
    graph.add_task(worker);

    tdg::TaskSpec end_task;
    end_task.id = "end";
    end_task.core = 1;
    end_task.priority = 5;
    end_task.allowed_cores = {1};
    end_task.has_allowed_cores = true;
    graph.add_task(end_task);

    tdg::SyncNodeSpec fork_node;
    fork_node.id = "__fork_1";
    fork_node.kind = tdg::SyncNodeSpec::Kind::Fork;
    graph.add_sync(fork_node);

    tdg::SyncNodeSpec join_node;
    join_node.id = "__join_1";
    join_node.kind = tdg::SyncNodeSpec::Kind::Join;
    graph.add_sync(join_node);

    graph.edges.push_back({"sensor", "__fork_1", "", ""});
    graph.edges.push_back({"__fork_1", "worker", "", ""});
    graph.edges.push_back({"worker", "__join_1", "data \"ok\"", "dashed"});
    graph.edges.push_back({"__join_1", "end", "", ""});

    const std::string mmd = io::format_tdg_mermaid(graph);

    EXPECT_EQ(mmd.find("flowchart LR\n"), 0u);
    EXPECT_NE(mmd.find("  subgraph core_0[\"Core 0\"]\n"), std::string::npos);
    EXPECT_NE(mmd.find("    sensor[\"sensor [start]\\nprio=10 period=100 dl=80\\nexec=[2, 3]\"]\n"), std::string::npos);
    EXPECT_NE(mmd.find("  subgraph core_1[\"Core 1\"]\n"), std::string::npos);
    EXPECT_NE(mmd.find("    node_end[\"end [end]\\nprio=5\\ntime=pending\"]\n"), std::string::npos);
    EXPECT_NE(mmd.find("    worker[\"worker\\nprio=20 cores={0,1}\\npre=[1, 2], cs:mutex1=[3, 4], "
                       "post=[1, 1]\\nlocks=[M]mutex1\"]\n"),
              std::string::npos);
    EXPECT_NE(mmd.find("  __fork_1{{\"__fork_1\\nfork\"}}\n"), std::string::npos);
    EXPECT_NE(mmd.find("  __join_1{{\"__join_1\\njoin\"}}\n"), std::string::npos);
    EXPECT_NE(mmd.find("  sensor --> __fork_1\n"), std::string::npos);
    EXPECT_NE(mmd.find("  __fork_1 --> worker\n"), std::string::npos);
    EXPECT_NE(mmd.find("  worker -. \"data #quot;ok#quot;\" .-> __join_1\n"), std::string::npos);
    EXPECT_NE(mmd.find("  __join_1 --> node_end\n"), std::string::npos);
}
