#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "app/describe.h"
#include "cli_test_helpers.h"
#include "common/diagnostics.h"
#include "model/tdg.h"
#include "parse/json.h"

namespace {

using namespace ptpn_test;

std::string describe_json(const std::string& json_text, const app::DescribeOptions& options = {}) {
  parse::Parser parser;
  const auto parsed = parser.parse_string(json_text);
  EXPECT_TRUE(parsed.success) << parsed.error_message;
  const auto validation = parser.validate(/*allow_pending_time=*/true);
  EXPECT_TRUE(validation.success)
      << (validation.errors.empty() ? std::string() : validation.errors.front());

  tdg::TDG tdg(parser.get_num_cpus(), parser.get_cores_per_cpu());
  parse::load_tdg(parser, tdg, /*log_nodes=*/false);
  return app::build_model_description(tdg, parser.diagnostics(), options);
}

}  // namespace

TEST(DescribeTest, ReportsEffectiveSemantics) {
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

TEST(DescribeTest, MultiEdgeDirectWiringIsDescribedAsChoice) {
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
  EXPECT_NE(text.find("choice: a -> b | c"), std::string::npos);
  EXPECT_NE(text.find("only one target is released per completion"), std::string::npos);
  EXPECT_NE(text.find("choice: a | c -> b"), std::string::npos);
  EXPECT_NE(text.find("released by whichever source completes first"), std::string::npos);
}

TEST(DescribeTest, ExplicitForkAndJoinStaySilentAboutChoice) {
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

TEST(DescribeCliTest, CommandPrintsAndEmbedsTheDescription) {
  const CliResult plain =
      run_cli({"describe", "-f", "test/fixtures/introduction/demo.json"});
  ASSERT_EQ(plain.exit_code, 0) << plain.stderr_text;
  EXPECT_NE(plain.stdout_text.find("model: 3 core(s)"), std::string::npos);
  EXPECT_NE(plain.stdout_text.find("sensor: periodic, core 0, priority 100"), std::string::npos);

  const CliResult envelope_result =
      run_cli({"describe", "-f", "test/fixtures/introduction/demo.json", "--diagnostics", "json"});
  ASSERT_EQ(envelope_result.exit_code, 0) << envelope_result.stderr_text;
  const nlohmann::json envelope = parse_envelope(envelope_result.stdout_text);
  ASSERT_TRUE(envelope.at("result").contains("description"));
  EXPECT_NE(envelope.at("result").at("description").get<std::string>().find("sensor: periodic"),
            std::string::npos);
}

TEST(DescribeCliTest, PendingMeasurementIsReportedInsteadOfASemanticGuess) {
  const CliResult result =
      run_cli({"describe", "-f", "test/fixtures/introduction/demo-pending.json"});
  ASSERT_EQ(result.exit_code, 0) << result.stderr_text;
  EXPECT_NE(result.stdout_text.find("pending measurements"), std::string::npos);
  EXPECT_NE(result.stdout_text.find("fusion: needs 3 interval(s)"), std::string::npos);
}
