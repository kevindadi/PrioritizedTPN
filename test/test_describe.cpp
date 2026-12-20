#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "cli_test_helpers.h"
#include "common/diagnostics.h"
#include "io/json_writers.h"
#include "io/tdg_json_reader.h"
#include "model/tdg/graph.h"

namespace
{

using namespace ptpn_test;

std::string describe_json(const std::string &json_text, std::string_view tie_mode = "fifo",
                          std::string_view policy_override = {})
{
    ptpn::Diagnostics diagnostics;
    ptpn::io::TdgReadOptions opts;
    opts.allow_pending_time = true;
    if (!policy_override.empty())
    {
        opts.policy_override = ptpn::tdg::parse_schedule_policy(policy_override);
    }
    auto res = ptpn::io::read_tdg_json_string(json_text, "<inline>", opts, &diagnostics);
    EXPECT_TRUE(res.ok()) << res.error();
    return ptpn::io::format_tdg_description(res.value(), diagnostics, tie_mode, policy_override);
}

} // namespace

TEST(DescribeTest, ReportsEffectiveSemantics)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "shared_locks": ["mutex1"],
      "policy": "rm",
      "start": ["a", "b"],
      "periodic": [{"task": "a", "period": 10}]
    },
    "nodes": [
      {"id": "a", "type": "task", "core": 0, "deadline": 5, "time": [[1, 1]]},
      {"id": "b", "type": "task", "core": 1, "allowed_cores": [0, 1], "locks": ["mutex1"],
       "time": [[1, 1], [2, 2], [1, 1]]},
      {"id": "c", "type": "task", "core": 1, "time": [[1, 1]]},
      {"id": "__join_b_c", "type": "join"}
    ],
    "edges": [
      {"source": "b", "target": "__join_b_c"},
      {"source": "c", "target": "__join_b_c"},
      {"source": "__join_b_c", "target": "c"}
    ]
  })";
    const std::string text = describe_json(json);
    ASSERT_FALSE(text.empty());

    EXPECT_NE(text.find("policy rm"), std::string::npos);
    EXPECT_NE(text.find("the rm policy computes 1 during lowering"), std::string::npos);
    EXPECT_NE(text.find("allowed {0, 1}"), std::string::npos);
    EXPECT_NE(text.find("deadline 5 (relative to release)"), std::string::npos);
    EXPECT_NE(text.find("pre-critical [1, 1] | mutex1 critical section [2, 2] | post-critical [1, 1]"),
              std::string::npos);
    EXPECT_NE(text.find("first release at 10; the start binding adds t=0"), std::string::npos);
    EXPECT_NE(text.find("mutex1: used by b"), std::string::npos);
    EXPECT_NE(text.find("AND join (__join_b_c)"), std::string::npos);
}

TEST(DescribeTest, MultiEdgeDirectWiringIsDescribedAsChoice)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed", "start": ["a"]},
    "nodes": [
      {"id": "a", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "b", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "c", "type": "task", "core": 0, "time": [[1, 1]]}
    ],
    "edges": [
      {"source": "a", "target": "b"},
      {"source": "a", "target": "c"},
      {"source": "b", "target": "b"},
      {"source": "c", "target": "b"}
    ]
  })";
    const std::string text = describe_json(json);
    ASSERT_FALSE(text.empty());
    EXPECT_NE(text.find("broadcast: a -> b, c"), std::string::npos);
    EXPECT_NE(text.find("every target is released per completion"), std::string::npos);
    EXPECT_NE(text.find("choice: a | c -> b"), std::string::npos);
    EXPECT_NE(text.find("released by whichever source completes"), std::string::npos);

    const std::string branch_json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed", "start": ["a"]},
    "nodes": [
      {"id": "a", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "b", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "c", "type": "task", "core": 0, "time": [[1, 1]]}
    ],
    "edges": [
      {"source": "a", "target": "b", "kind": "branch"},
      {"source": "a", "target": "c", "kind": "branch"}
    ]
  })";
    const std::string branch_text = describe_json(branch_json);
    ASSERT_FALSE(branch_text.empty());
    EXPECT_NE(branch_text.find("choice: a -> b | c"), std::string::npos);
    EXPECT_NE(branch_text.find("only one target is released per completion"), std::string::npos);
}

TEST(DescribeTest, ExplicitForkAndJoinStaySilentAboutChoice)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed", "start": ["a"]},
    "nodes": [
      {"id": "a", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "b", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "c", "type": "task", "core": 0, "time": [[1, 1]]},
      {"id": "__fork_a", "type": "fork"},
      {"id": "__join_bc", "type": "join"}
    ],
    "edges": [
      {"source": "a", "target": "__fork_a"},
      {"source": "__fork_a", "target": "b"},
      {"source": "__fork_a", "target": "c"},
      {"source": "b", "target": "__join_bc"},
      {"source": "c", "target": "__join_bc"},
      {"source": "__join_bc", "target": "c"}
    ]
  })";
    const std::string text = describe_json(json);
    ASSERT_FALSE(text.empty());
    EXPECT_NE(text.find("AND fork (__fork_a)"), std::string::npos);
    EXPECT_NE(text.find("AND join (__join_bc)"), std::string::npos);
    EXPECT_EQ(text.find("choice:"), std::string::npos);
}

TEST(DescribeCliTest, CommandPrintsAndEmbedsTheDescription)
{
    const CliResult plain = run_cli({"describe", "-f", "benchmarks/fixtures/introduction/demo.json"});
    ASSERT_EQ(plain.exit_code, 0) << plain.stderr_text;
    EXPECT_NE(plain.stdout_text.find("model: 3 core(s)"), std::string::npos);
    EXPECT_NE(plain.stdout_text.find("sensor: periodic, core 0, priority 100"), std::string::npos);

    const CliResult envelope_result =
        run_cli({"describe", "-f", "benchmarks/fixtures/introduction/demo.json", "--diagnostics", "json"});
    ASSERT_EQ(envelope_result.exit_code, 0) << envelope_result.stderr_text;
    const nlohmann::json envelope = parse_envelope(envelope_result.stdout_text);
    ASSERT_TRUE(envelope.at("result").contains("description"));
    EXPECT_NE(envelope.at("result").at("description").get<std::string>().find("sensor: periodic"), std::string::npos);
}

TEST(DescribeCliTest, PendingMeasurementIsReportedInsteadOfASemanticGuess)
{
    const CliResult result = run_cli({"describe", "-f", "benchmarks/fixtures/introduction/demo-pending.json"});
    ASSERT_EQ(result.exit_code, 0) << result.stderr_text;
    EXPECT_NE(result.stdout_text.find("pending measurements"), std::string::npos);
    EXPECT_NE(result.stdout_text.find("fusion: needs 3 interval(s)"), std::string::npos);
}
