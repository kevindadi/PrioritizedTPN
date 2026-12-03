#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "cli_test_helpers.h"
#include "common/diagnostics.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"

namespace
{

const char *const kEdfOverlap = R"({
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "edf",
    "periodic": [{"task": "a", "period": 2}]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 4, "time": [[3, 3]]}
  ],
  "edges": []
})";

const char *const kFifoOverlap = R"({
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "fifo",
    "periodic": [{"task": "a", "period": 2}]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 4, "time": [[3, 3]]}
  ],
  "edges": []
})";

const char *const kLlfOverlap = R"({
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "llf",
    "periodic": [{"task": "a", "period": 2}]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 4, "time": [[3, 3]]}
  ],
  "edges": []
})";

const char *const kEdfSupported = R"({
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "edf",
    "periodic": [{"task": "a", "period": 10}]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 10, "time": [[1, 1]]}
  ],
  "edges": []
})";

const char *const kEdfSymmetryApplied = R"({
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "start": ["a", "b"]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 10, "time": [[1, 1]]},
    {"id": "b", "type": "task", "core": 1, "deadline": 10, "time": [[1, 1]]}
  ],
  "edges": []
})";

const char *const kEdfSymmetryNotApplied = R"({
  "configuration": {
    "num_cpus": 2,
    "cores_per_cpu": 1,
    "policy": "edf",
    "periodic": [{"task": "a", "period": 10}, {"task": "b", "period": 20}]
  },
  "nodes": [
    {"id": "a", "type": "task", "core": 0, "deadline": 10, "time": [[1, 1]]},
    {"id": "b", "type": "task", "core": 1, "deadline": 20, "time": [[1, 1]]}
  ],
  "edges": []
})";

void expect_unsupported(const ptpn_test::CliResult &result)
{
    ASSERT_EQ(result.exit_code, 4) << result.stderr_text;
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    EXPECT_EQ(envelope.at("exit_code"), 4);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("category"), "unsupported");
    EXPECT_EQ(diagnostic->at("severity"), "error");
}

} // namespace

TEST(UnsupportedClass, EdfOverlapIsTypedUnsupported)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfOverlap);
    const ptpn_test::CliResult result = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});

    expect_unsupported(result);
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("subject"), "task:a");
}

TEST(UnsupportedClass, FifoOverlapIsTypedUnsupported)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kFifoOverlap);
    const ptpn_test::CliResult result = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});

    expect_unsupported(result);
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("subject"), "task:a");
}

TEST(UnsupportedClass, LlfOverlapIsTypedUnsupported)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kLlfOverlap);
    const ptpn_test::CliResult result = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});

    expect_unsupported(result);
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("subject"), "task:a");
}

TEST(UnsupportedClass, JobClockExtrapolationIsTypedUnsupported)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfSupported);
    const ptpn_test::CliResult result =
        ptpn_test::run_cli({"tdg", "-f", path, "--extrapolation", "--diagnostics", "json"});

    expect_unsupported(result);
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("subject"), "option:extrapolation");
}

TEST(UnsupportedClass, JobClockSymmetryAppliedIsTypedUnsupported)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfSymmetryApplied);
    const ptpn_test::CliResult result =
        ptpn_test::run_cli({"tdg", "-f", path, "--reduction", "symmetry", "--diagnostics", "json"});

    expect_unsupported(result);
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    const nlohmann::json *diagnostic = ptpn_test::find_diagnostic(envelope, "E-UNS-001");
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_EQ(diagnostic->at("subject"), "option:symmetry");
}

TEST(UnsupportedClass, JobClockSymmetryNotAppliedKeepsExistingBehavior)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfSymmetryNotApplied);
    const ptpn_test::CliResult result =
        ptpn_test::run_cli({"tdg", "-f", path, "--reduction", "symmetry", "--diagnostics", "json"});

    ASSERT_EQ(result.exit_code, 0) << result.stderr_text;
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    EXPECT_TRUE(ptpn_test::diagnostics_with_code(envelope, "E-UNS-001").empty());
    EXPECT_NE(result.stderr_text.find("no verified task permutation applies"), std::string::npos);
}

TEST(UnsupportedClass, SupportedJobClockModelStillSucceeds)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfSupported);
    const ptpn_test::CliResult result = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});

    ASSERT_EQ(result.exit_code, 0) << result.stderr_text;
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    EXPECT_TRUE(envelope.at("ok").get<bool>());
    EXPECT_TRUE(ptpn_test::diagnostics_with_code(envelope, "E-UNS-001").empty());
}

TEST(UnsupportedClass, LegacyModeStillUsesExitCodeOne)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfOverlap);
    const ptpn_test::CliResult result = ptpn_test::run_cli({"tdg", "-f", path});

    EXPECT_EQ(result.exit_code, 1);
    EXPECT_EQ(result.stdout_text.find("\"protocol\""), std::string::npos);
    const std::string combined = result.stdout_text + result.stderr_text;
    EXPECT_NE(combined.find("Unsupported model or option"), std::string::npos);
    EXPECT_EQ(combined.find("E-UNS-001"), std::string::npos);
}

TEST(UnsupportedClass, AllocationKeepsCandidateLevelRejection)
{
    const std::string path = ptpn_test::write_temp_file("unsupported_", ".json", kEdfOverlap);
    const std::string report_path = ptpn_test::test_artifact_name("unsupported_", ".alloc.json");
    const ptpn_test::CliResult result =
        ptpn_test::run_cli({"allocate", "-f", path, "-o", report_path, "--diagnostics", "json"});

    ASSERT_EQ(result.exit_code, 0) << result.stderr_text;
    const nlohmann::json envelope = ptpn_test::parse_envelope(result.stdout_text);
    EXPECT_TRUE(envelope.at("ok").get<bool>());
    EXPECT_TRUE(ptpn_test::diagnostics_with_code(envelope, "E-UNS-001").empty());

    const nlohmann::json report = nlohmann::json::parse(ptpn_test::read_file(report_path), nullptr, false);
    ASSERT_FALSE(report.is_discarded());
    EXPECT_TRUE(report.at("best").is_null());
    EXPECT_EQ(report.at("search").at("feasible_count"), 0);
    EXPECT_TRUE(report.at("search").at("complete").get<bool>());
}

TEST(UnsupportedClass, InternalLoweringFailureStaysInternal)
{
    ptpn::tdg::Graph graph;
    graph.platform.num_cpus = 1;
    graph.platform.cores_per_cpu = 1;
    ptpn::tdg::TaskSpec task;
    task.id = "broken";
    task.core = 0;
    task.priority = 100;
    task.time.clear();
    graph.add_task(task);
    graph.start_bindings.push_back({"broken", 1});

    ptpn::Diagnostics diagnostics;
    EXPECT_FALSE(ptpn::lower::try_lower_tdg(graph, {}, &diagnostics).ok());
    bool saw_internal = false;
    bool saw_unsupported = false;
    for (const ptpn::Diagnostic &diagnostic : diagnostics.entries())
    {
        saw_internal = saw_internal || diagnostic.code == "E-INT-003";
        saw_unsupported = saw_unsupported || diagnostic.code == "E-UNS-001";
    }
    EXPECT_TRUE(saw_internal);
    EXPECT_FALSE(saw_unsupported);
}
