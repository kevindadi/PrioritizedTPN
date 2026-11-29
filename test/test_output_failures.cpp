#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "cli_test_helpers.h"

namespace {

std::string missing_parent_path(const std::string& suffix) {
  const std::string directory = ptpn_test::test_artifact_name("out_dir_", "");
  std::filesystem::remove_all(directory);
  return directory + "/nested/out" + suffix;
}

bool mentions_success_log(const std::string& stderr_text, const std::string& kind) {
  return stderr_text.find(kind + " exported to") != std::string::npos ||
         stderr_text.find("[DOT] Exported") != std::string::npos ||
         stderr_text.find("[PETRI_EXPORT] DOT file saved to:") != std::string::npos;
}

}  // namespace

TEST(OutputFailures, TdgMermaidMissingParentDiagnosticsMode) {
  const std::string path = missing_parent_path(".mmd");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-tdg", path, "--diagnostics", "json"});

  ASSERT_EQ(result.exit_code, 1) << result.stderr_text;
  const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
  EXPECT_EQ(envelope.at("exit_code"), 1);
  const nlohmann::json* diagnostic = ptpn_test::find_diagnostic(envelope, "E-INT-002");
  ASSERT_NE(diagnostic, nullptr);
  EXPECT_EQ(diagnostic->at("category"), "internal");
  EXPECT_EQ(diagnostic->at("subject"), "output:" + path);
  EXPECT_EQ(ptpn_test::find_diagnostic(envelope, "E-INT-001"), nullptr);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "TDG Mermaid"));
}

TEST(OutputFailures, TdgMermaidMissingParentLegacyMode) {
  const std::string path = missing_parent_path(".mmd");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-tdg", path});

  EXPECT_EQ(result.exit_code, 1);
  EXPECT_EQ(result.stdout_text.find("\"protocol\""), std::string::npos);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "TDG Mermaid"));
}

TEST(OutputFailures, WcetMissingParentDiagnosticsMode) {
  const std::string path = missing_parent_path(".json");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-wcet", path, "--diagnostics", "json"});

  ASSERT_EQ(result.exit_code, 1) << result.stderr_text;
  const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
  EXPECT_EQ(envelope.at("exit_code"), 1);
  const nlohmann::json* diagnostic = ptpn_test::find_diagnostic(envelope, "E-INT-002");
  ASSERT_NE(diagnostic, nullptr);
  EXPECT_EQ(diagnostic->at("subject"), "output:" + path);
  EXPECT_EQ(ptpn_test::find_diagnostic(envelope, "E-INT-001"), nullptr);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "WCET JSON"));
}

TEST(OutputFailures, WcetMissingParentLegacyMode) {
  const std::string path = missing_parent_path(".json");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-wcet", path});

  EXPECT_EQ(result.exit_code, 1);
  EXPECT_EQ(result.stdout_text.find("\"protocol\""), std::string::npos);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "WCET JSON"));
}

TEST(OutputFailures, PtpnDotMissingParentDiagnosticsMode) {
  const std::string path = missing_parent_path(".dot");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-ptpn", path, "--diagnostics", "json"});

  ASSERT_EQ(result.exit_code, 1) << result.stderr_text;
  const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
  EXPECT_EQ(envelope.at("exit_code"), 1);
  const nlohmann::json* diagnostic = ptpn_test::find_diagnostic(envelope, "E-INT-002");
  ASSERT_NE(diagnostic, nullptr);
  EXPECT_EQ(diagnostic->at("subject"), "output:" + path);
  EXPECT_EQ(ptpn_test::find_diagnostic(envelope, "E-INT-001"), nullptr);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "PTPN DOT"));
}

TEST(OutputFailures, PtpnDotMissingParentLegacyMode) {
  const std::string path = missing_parent_path(".dot");
  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-ptpn", path});

  EXPECT_EQ(result.exit_code, 1);
  EXPECT_EQ(result.stdout_text.find("\"protocol\""), std::string::npos);
  EXPECT_FALSE(mentions_success_log(result.stderr_text, "PTPN DOT"));
}

TEST(OutputFailures, SuccessfulExportsKeepTheirContent) {
  const std::string mmd_path = ptpn_test::test_artifact_name("out_ok_", ".mmd");
  const ptpn_test::CliResult mmd =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-tdg", mmd_path});
  ASSERT_EQ(mmd.exit_code, 0) << mmd.stderr_text;
  const std::string mmd_text = ptpn_test::read_file(mmd_path);
  EXPECT_EQ(mmd_text.find("flowchart LR"), 0U);
  EXPECT_NE(mmd_text.find("A["), std::string::npos);
  EXPECT_NE(mmd_text.find("A -- \"0,0\" --> B"), std::string::npos);

  const std::string wcet_path = ptpn_test::test_artifact_name("out_ok_", ".json");
  const ptpn_test::CliResult wcet =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-wcet", wcet_path});
  ASSERT_EQ(wcet.exit_code, 0) << wcet.stderr_text;
  const nlohmann::json wcet_json =
      nlohmann::json::parse(ptpn_test::read_file(wcet_path), nullptr, false);
  ASSERT_FALSE(wcet_json.is_discarded());
  ASSERT_TRUE(wcet_json.contains("tasks"));
  EXPECT_FALSE(wcet_json.at("tasks").empty());
  EXPECT_TRUE(wcet_json.at("tasks").at(0).contains("name"));
  EXPECT_TRUE(wcet_json.at("tasks").at(0).contains("wcet"));
  EXPECT_TRUE(wcet_json.at("all_certified").is_boolean());
}

TEST(OutputFailures, DevFullReportsDelayedWriteFailures) {
#if defined(__linux__)
  if (!std::filesystem::exists("/dev/full")) {
    GTEST_SKIP() << "/dev/full is not available";
  }

  const ptpn_test::CliResult mmd =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-tdg", "/dev/full", "--diagnostics", "json"});
  ASSERT_EQ(mmd.exit_code, 1) << mmd.stderr_text;
  const nlohmann::json mmd_envelope = ptpn_test::parse_envelope(mmd.stdout_text);
  const nlohmann::json* mmd_diagnostic =
      ptpn_test::find_diagnostic(mmd_envelope, "E-INT-002");
  ASSERT_NE(mmd_diagnostic, nullptr);
  EXPECT_EQ(mmd_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(mmd.stderr_text, "TDG Mermaid"));

  const ptpn_test::CliResult wcet =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-wcet", "/dev/full", "--diagnostics", "json"});
  ASSERT_EQ(wcet.exit_code, 1) << wcet.stderr_text;
  const nlohmann::json wcet_envelope = ptpn_test::parse_envelope(wcet.stdout_text);
  const nlohmann::json* wcet_diagnostic =
      ptpn_test::find_diagnostic(wcet_envelope, "E-INT-002");
  ASSERT_NE(wcet_diagnostic, nullptr);
  EXPECT_EQ(wcet_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(wcet.stderr_text, "WCET JSON"));

  const ptpn_test::CliResult tdg_json = ptpn_test::run_cli(
      {"rtsl", "-f", "test/fixtures/introduction/locked.rtsl", "--export-tdg", "/dev/full",
       "--no-analysis", "--diagnostics", "json"});
  ASSERT_EQ(tdg_json.exit_code, 1) << tdg_json.stderr_text;
  const nlohmann::json tdg_json_envelope = ptpn_test::parse_envelope(tdg_json.stdout_text);
  const nlohmann::json* tdg_json_diagnostic =
      ptpn_test::find_diagnostic(tdg_json_envelope, "E-INT-002");
  ASSERT_NE(tdg_json_diagnostic, nullptr);
  EXPECT_EQ(tdg_json_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(tdg_json.stderr_text, "TDG JSON"));

  const ptpn_test::CliResult metrics =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--max-states", "1000",
                          "--export-metrics", "/dev/full", "--diagnostics", "json"});
  ASSERT_EQ(metrics.exit_code, 1) << metrics.stderr_text;
  const nlohmann::json metrics_envelope = ptpn_test::parse_envelope(metrics.stdout_text);
  const nlohmann::json* metrics_diagnostic =
      ptpn_test::find_diagnostic(metrics_envelope, "E-INT-002");
  ASSERT_NE(metrics_diagnostic, nullptr);
  EXPECT_EQ(metrics_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(metrics.stderr_text, "Metrics"));

  const ptpn_test::CliResult ptpn_dot =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--no-analysis",
                          "--export-ptpn", "/dev/full", "--diagnostics", "json"});
  ASSERT_EQ(ptpn_dot.exit_code, 1) << ptpn_dot.stderr_text;
  const nlohmann::json ptpn_dot_envelope = ptpn_test::parse_envelope(ptpn_dot.stdout_text);
  const nlohmann::json* ptpn_dot_diagnostic =
      ptpn_test::find_diagnostic(ptpn_dot_envelope, "E-INT-002");
  ASSERT_NE(ptpn_dot_diagnostic, nullptr);
  EXPECT_EQ(ptpn_dot_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(ptpn_dot.stderr_text, "PTPN DOT"));

  const ptpn_test::CliResult scg_dot =
      ptpn_test::run_cli({"tdg", "-f", "test/fixtures/p-bench/initial.json", "--max-states", "1000",
                          "--export-scg", "/dev/full", "--diagnostics", "json"});
  ASSERT_EQ(scg_dot.exit_code, 1) << scg_dot.stderr_text;
  const nlohmann::json scg_dot_envelope = ptpn_test::parse_envelope(scg_dot.stdout_text);
  const nlohmann::json* scg_dot_diagnostic =
      ptpn_test::find_diagnostic(scg_dot_envelope, "E-INT-002");
  ASSERT_NE(scg_dot_diagnostic, nullptr);
  EXPECT_EQ(scg_dot_diagnostic->at("subject"), "output:/dev/full");
  EXPECT_FALSE(mentions_success_log(scg_dot.stderr_text, "State class graph"));
#else
  GTEST_SKIP() << "/dev/full is a Linux-only test";
#endif
}

TEST(OutputFailures, DiagnosticsFileDevFullIsReportedInStdoutEnvelope) {
#if defined(__linux__)
  if (!std::filesystem::exists("/dev/full")) {
    GTEST_SKIP() << "/dev/full is not available";
  }

  const ptpn_test::CliResult result =
      ptpn_test::run_cli({"check", "-f", "test/fixtures/introduction/locked.rtsl", "--diagnostics",
                          "json", "--diagnostics-file", "/dev/full"});

  ASSERT_EQ(result.exit_code, 1) << result.stderr_text;
  EXPECT_NE(result.stderr_text.find("Failed to write diagnostics file"), std::string::npos);
  const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
  EXPECT_EQ(envelope.at("exit_code"), 1);
  const nlohmann::json* diagnostic = ptpn_test::find_diagnostic(envelope, "E-INT-002");
  ASSERT_NE(diagnostic, nullptr);
  EXPECT_EQ(diagnostic->at("subject"), "output:/dev/full");
#else
  GTEST_SKIP() << "/dev/full is a Linux-only test";
#endif
}
