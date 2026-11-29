#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "cli_test_helpers.h"

namespace {

TEST(ScreenReductionTest, CertifiesSchedulablePipelineMatchingExactVerdict) {
  const auto exact = ptpn_test::run_cli(
      {"tdg", "-f", "test/fixtures/l-bench/pipeline-20t-4c.json", "--diagnostics", "json"});
  ASSERT_EQ(exact.exit_code, 0) << exact.stdout_text << exact.stderr_text;

  const auto screened = ptpn_test::run_cli({"tdg", "-f",
                                            "test/fixtures/l-bench/pipeline-20t-4c.json",
                                            "--reduction", "screen", "--diagnostics", "json"});
  ASSERT_EQ(screened.exit_code, 0) << screened.stdout_text << screened.stderr_text;

  const auto exact_env = nlohmann::json::parse(exact.stdout_text);
  const auto screen_env = nlohmann::json::parse(screened.stdout_text);
  EXPECT_EQ(screen_env.at("result").at("analysis").at("schedulability"),
            exact_env.at("result").at("analysis").at("schedulability"));
  EXPECT_TRUE(screen_env.at("result").at("analysis").at("schedulable").get<bool>());
}

TEST(ScreenReductionTest, RefinesBorderlineAndDetectsDeadlineMiss) {
  const auto exact = ptpn_test::run_cli(
      {"tdg", "-f", "test/fixtures/diagnostics/deadline-miss.json", "--diagnostics", "json"});
  ASSERT_EQ(exact.exit_code, 6) << exact.stdout_text << exact.stderr_text;

  const auto screened = ptpn_test::run_cli({"tdg", "-f",
                                            "test/fixtures/diagnostics/deadline-miss.json",
                                            "--reduction", "screen", "--diagnostics", "json"});
  ASSERT_EQ(screened.exit_code, 6) << screened.stdout_text << screened.stderr_text;

  const auto screen_env = nlohmann::json::parse(screened.stdout_text);
  EXPECT_EQ(screen_env.at("result").at("analysis").at("schedulability"), "unschedulable");
  EXPECT_FALSE(screen_env.at("result").at("analysis").at("schedulable").get<bool>());
}

}  // namespace
