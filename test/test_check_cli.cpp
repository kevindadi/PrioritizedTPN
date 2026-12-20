#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "cli_test_helpers.h"

namespace
{

using namespace ptpn_test;

} // namespace

TEST(CheckCliTest, PendingModelPassesCheckWithMeasurementsAndFailsStrictAnalysis)
{
    const CliResult check =
        run_cli({"check", "-f", "benchmarks/fixtures/introduction/demo-pending.json", "--diagnostics", "json"});
    ASSERT_EQ(check.exit_code, 0) << check.stderr_text;
    EXPECT_NE(check.stderr_text.find("TDG check: 4 tasks, 6 edges, ok"), std::string::npos);

    const nlohmann::json envelope = parse_envelope(check.stdout_text);
    EXPECT_TRUE(envelope.at("ok").get<bool>());
    ASSERT_TRUE(envelope.at("result").contains("pending_measurements"));
    const nlohmann::json &pending = envelope.at("result").at("pending_measurements");
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].at("task"), "fusion");
    EXPECT_EQ(pending[0].at("expected_segments"), 3);
    EXPECT_EQ(pending[0].at("locks"), nlohmann::json::array({"mutex1"}));

    // Strict `tdg` and `allocate` commands must reject pending timing with E-VAL-015.
    const CliResult tdg =
        run_cli({"tdg", "-f", "benchmarks/fixtures/introduction/demo-pending.json", "--diagnostics", "json"});
    EXPECT_EQ(tdg.exit_code, 3);
    EXPECT_NE(find_diagnostic(parse_envelope(tdg.stdout_text), "E-VAL-015"), nullptr);

    const std::string report_path = test_artifact_name("check_", ".alloc.json");
    const CliResult alloc = run_cli(
        {"allocate", "-f", "benchmarks/fixtures/introduction/demo-pending.json", "-o", report_path, "--diagnostics", "json"});
    EXPECT_EQ(alloc.exit_code, 3);
    EXPECT_NE(find_diagnostic(parse_envelope(alloc.stdout_text), "E-VAL-015"), nullptr);
}

TEST(CheckCliTest, CompleteModelProducesEmptyPendingList)
{
    const CliResult check = run_cli({"check", "-f", "benchmarks/fixtures/introduction/demo.json", "--diagnostics", "json"});
    ASSERT_EQ(check.exit_code, 0) << check.stderr_text;
    EXPECT_NE(check.stderr_text.find("TDG check: 4 tasks, 6 edges, ok"), std::string::npos);

    const nlohmann::json envelope = parse_envelope(check.stdout_text);
    EXPECT_TRUE(envelope.at("ok").get<bool>());
    ASSERT_TRUE(envelope.at("result").contains("pending_measurements"));
    EXPECT_TRUE(envelope.at("result").at("pending_measurements").empty());

    const CliResult legacy = run_cli({"check", "-f", "benchmarks/fixtures/introduction/demo.json"});
    ASSERT_EQ(legacy.exit_code, 0) << legacy.stderr_text;
    EXPECT_TRUE(legacy.stdout_text.empty());
    EXPECT_NE(legacy.stderr_text.find("TDG check: 4 tasks, 6 edges, ok"), std::string::npos);
}

TEST(CheckCliTest, SyntaxAndValidationErrorsUseExpectedExitCodes)
{
    const std::string broken = write_temp_file("check_", ".json", R"({ "nodes": [ })");
    const CliResult syntax_json = run_cli({"check", "-f", broken, "--diagnostics", "json"});
    EXPECT_EQ(syntax_json.exit_code, 2);
    EXPECT_NE(find_diagnostic(parse_envelope(syntax_json.stdout_text), "E-SYN-001"), nullptr);

    const CliResult syntax_legacy = run_cli({"check", "-f", broken});
    EXPECT_EQ(syntax_legacy.exit_code, 1);

    const std::string invalid = write_temp_file("check_", ".json", R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "unknown_policy"},
    "nodes": [{"id": "a", "type": "task", "core": 5, "time": [[2, 1]]}],
    "edges": []
  })");
    const CliResult val_json = run_cli({"check", "-f", invalid, "--diagnostics", "json"});
    EXPECT_EQ(val_json.exit_code, 3);
    const nlohmann::json val_env = parse_envelope(val_json.stdout_text);
    EXPECT_NE(find_diagnostic(val_env, "E-VAL-034"), nullptr);
    EXPECT_NE(find_diagnostic(val_env, "E-VAL-006"), nullptr);
    EXPECT_NE(find_diagnostic(val_env, "E-VAL-016"), nullptr);

    const CliResult val_legacy = run_cli({"check", "-f", invalid});
    EXPECT_EQ(val_legacy.exit_code, 1);
    EXPECT_NE(val_legacy.stderr_text.find("TDG check: 1 tasks, 0 edges, failed"), std::string::npos);
}

TEST(CheckCliTest, MissingFileReportsOpenError)
{
    const std::string missing = test_artifact_name("missing_", ".json");
    const CliResult json_result = run_cli({"check", "-f", missing, "--diagnostics", "json"});
    EXPECT_EQ(json_result.exit_code, 2);
    EXPECT_NE(find_diagnostic(parse_envelope(json_result.stdout_text), "E-SYN-002"), nullptr);

    const CliResult legacy_result = run_cli({"check", "-f", missing});
    EXPECT_EQ(legacy_result.exit_code, 1);
    EXPECT_NE(legacy_result.stderr_text.find("Failed to parse JSON file"), std::string::npos);
}
