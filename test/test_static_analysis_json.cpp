#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "common/diagnostics.h"
#include "io/json_writers.h"
#include "io/static_analysis_json.h"
#include "io/tdg_json_reader.h"
#include "tdg_test_helpers.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

std::string read_text(const std::string &path)
{
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> object_keys(const nlohmann::ordered_json &obj)
{
    std::vector<std::string> keys;
    keys.reserve(obj.size());
    for (auto it = obj.begin(); it != obj.end(); ++it)
    {
        keys.push_back(it.key());
    }
    return keys;
}

TEST(StaticAnalysisJsonTest, SchemaV1FullReportStructureAndKeyOrder)
{
    const std::string json_text = R"({
      "graph": { "name": "StaticAnalysisShowcase" },
      "configuration": {
        "policy": "fixed",
        "time_unit": "us",
        "cores": [
          { "id": 0, "type": "rt", "speed": 1.0, "preemption_cost": 1 },
          { "id": 1, "type": "app", "speed": 2.0, "preemption_cost": 0 }
        ],
        "resources": [
          { "id": "mutex_shared", "kind": "mutex" }
        ],
        "start": ["Producer", "Consumer"],
        "periodic": [
          { "task": "Producer", "period": 10 },
          { "task": "Consumer", "period": 15 }
        ]
      },
      "nodes": [
        {
          "id": "Producer",
          "type": "task",
          "core": 0,
          "priority": 10,
          "deadline": 10,
          "max_response_jitter": 6,
          "locks": ["mutex_shared"],
          "time": [[1, 1], [1, 1], [0, 0]]
        },
        {
          "id": "Consumer",
          "type": "task",
          "core": 1,
          "priority": 10,
          "deadline": 15,
          "time": [[4, 6]]
        }
      ],
      "interrupts": [
        {
          "id": "IRQ_Tick",
          "core": 0,
          "irq_priority": 5,
          "maskable": true,
          "nested": false,
          "period": 20,
          "offset": 1,
          "time": [[1, 1]],
          "deadline": 2
        }
      ],
      "edges": [
        { "source": "Producer", "target": "Consumer", "kind": "dataflow", "payload_bytes": 32 }
      ],
      "chains": [
        { "id": "e2e_age", "semantics": "data_age", "tasks": ["Producer", "Consumer"], "deadline": 20 }
      ]
    })";

    Diagnostics diag;
    auto loaded = io::read_tdg_json_string(json_text, "showcase.json", {}, &diag);
    ASSERT_TRUE(loaded.ok()) << loaded.error();

    verify::AnalysisOptions opts;
    opts.check_max_suspension = true;
    auto wf = verify::run_analysis_workflow(loaded.value(), opts, &diag);
    ASSERT_TRUE(wf.ok()) << wf.error();
    ASSERT_TRUE(wf.value().report.has_value());

    const io::OrderedJson report_json = io::build_static_analysis_report_json(wf.value(), &diag);

    // Deterministic top-level key ordering.
    const std::vector<std::string> expected_top = {
        "schema", "version", "summary", "tasks", "chains", "channels", "locks", "cores", "diagnostics",
    };
    EXPECT_EQ(object_keys(report_json), expected_top);
    EXPECT_EQ(report_json.at("schema"), std::string(io::kStaticAnalysisSchema));
    EXPECT_EQ(report_json.at("version"), io::kStaticAnalysisSchemaVersion);

    // Summary must include static-analysis verdicts and omit internal telemetry/memory noise.
    const auto &summary = report_json.at("summary");
    EXPECT_EQ(summary.at("schedulable"), true);
    EXPECT_EQ(summary.at("schedulability"), "schedulable");
    EXPECT_EQ(summary.at("bounded"), true);
    EXPECT_EQ(summary.at("exact"), true);
    EXPECT_EQ(summary.at("time_unit"), "us");
    EXPECT_EQ(summary.at("hyperperiod"), 60);
    EXPECT_TRUE(summary.at("counterexample").is_null());
    EXPECT_FALSE(summary.contains("peak_memory_kb"));
    EXPECT_FALSE(summary.contains("lowering_ms"));
    EXPECT_FALSE(summary.contains("exploration_ms"));
    EXPECT_FALSE(summary.contains("metrics_ms"));
    EXPECT_FALSE(summary.contains("scg_table_bytes"));

    // Tasks include both normal tasks and ISRs with structured sub-objects.
    const auto &tasks = report_json.at("tasks");
    ASSERT_EQ(tasks.size(), 3u);
    bool found_producer = false;
    bool found_isr = false;
    for (const auto &t : tasks)
    {
        if (t.at("name") == "Producer")
        {
            found_producer = true;
            EXPECT_EQ(t.at("kind"), "task");
            EXPECT_FALSE(t.contains("isr"));
            EXPECT_TRUE(t.at("timing").is_object());
            EXPECT_TRUE(t.at("verdict").is_object());
            EXPECT_TRUE(t.at("interference").is_object());
            EXPECT_TRUE(t.contains("jitter_check"));
            EXPECT_EQ(t.at("jitter_check").at("bound"), 6);
            EXPECT_EQ(t.at("jitter_check").at("verdict"), "meets");
            EXPECT_TRUE(t.contains("suspension"));
            EXPECT_TRUE(t.contains("wcrt_decomposition"));
            EXPECT_TRUE(t.contains("witness"));
        }
        else if (t.at("name") == "IRQ_Tick")
        {
            found_isr = true;
            EXPECT_EQ(t.at("kind"), "isr");
            ASSERT_TRUE(t.contains("isr"));
            EXPECT_EQ(t.at("isr").at("irq_priority"), 5);
            EXPECT_EQ(t.at("isr").at("maskable"), true);
            EXPECT_EQ(t.at("isr").at("nested"), false);
            EXPECT_EQ(t.at("timing").at("wcrt"), 1);
            EXPECT_EQ(t.at("verdict").at("deadline"), "meets");
        }
    }
    EXPECT_TRUE(found_producer);
    EXPECT_TRUE(found_isr);

    // Chains, channels, locks, cores, diagnostics all present with clean schema.
    ASSERT_EQ(report_json.at("chains").size(), 1u);
    EXPECT_EQ(report_json.at("chains")[0].at("id"), "e2e_age");
    EXPECT_EQ(report_json.at("chains")[0].at("semantics"), "data_age");
    EXPECT_EQ(report_json.at("chains")[0].at("verdict").at("deadline"), "meets");

    EXPECT_TRUE(report_json.at("channels").is_array());
    EXPECT_TRUE(report_json.at("channels").empty());

    ASSERT_EQ(report_json.at("locks").size(), 1u);
    EXPECT_EQ(report_json.at("locks")[0].at("name"), "mutex_shared");

    ASSERT_EQ(report_json.at("cores").size(), 2u);
    EXPECT_EQ(report_json.at("cores")[0].at("core_type"), "rt");
    EXPECT_DOUBLE_EQ(report_json.at("cores")[1].at("speed").get<double>(), 2.0);
    EXPECT_EQ(report_json.at("cores")[1].at("core_type"), "app");

    const auto &diag_json = report_json.at("diagnostics");
    EXPECT_EQ(diag_json.at("ok"), true);
    EXPECT_EQ(diag_json.at("exit_code"), 0);
    EXPECT_TRUE(diag_json.at("entries").is_array());
}

TEST(StaticAnalysisJsonTest, AdlToJsonWorksForOrderedAndUnorderedJsonAndNormalizesNegativeZero)
{
    const verify::TimeValue finite_tv{42, false};
    const verify::TimeValue inf_tv{99, true};
    const nlohmann::ordered_json o_fin = finite_tv;
    const nlohmann::json u_inf = inf_tv;
    EXPECT_EQ(o_fin, 42);
    EXPECT_TRUE(u_inf.is_null());

    const verify::WitnessStep neg_zero_step{"T_zero", -0.0};
    const nlohmann::ordered_json o_step = neg_zero_step;
    const nlohmann::json u_step = neg_zero_step;
    EXPECT_EQ(o_step.dump().find("-0"), std::string::npos);
    EXPECT_EQ(u_step.dump().find("-0"), std::string::npos);

    const std::string json_text = R"({
      "configuration": { "num_cpus": 1, "policy": "fixed", "start": ["A"] },
      "nodes": [{ "id": "A", "type": "task", "core": 0, "priority": 10, "time": [[3, 3]], "deadline": 5 }]
    })";
    auto loaded = io::read_tdg_json_string(json_text, "adl.json");
    ASSERT_TRUE(loaded.ok());
    auto wf = verify::run_analysis_workflow(loaded.value());
    ASSERT_TRUE(wf.ok());
    ASSERT_TRUE(wf.value().report.has_value());

    const nlohmann::ordered_json from_report_ord = *wf.value().report;
    const nlohmann::json from_report_unord = *wf.value().report;
    const nlohmann::ordered_json from_wf_ord = wf.value();
    const nlohmann::json from_wf_unord = wf.value();

    EXPECT_EQ(from_report_ord.at("schema"), std::string(io::kStaticAnalysisSchema));
    EXPECT_EQ(from_report_unord.at("schema"), std::string(io::kStaticAnalysisSchema));
    EXPECT_EQ(from_wf_ord.at("summary").at("max_states"), wf.value().max_states);
    EXPECT_EQ(from_wf_unord.at("tasks")[0].at("timing").at("wcrt"), 3);
}

TEST(StaticAnalysisJsonTest, OptionsControlWitnessesCertificatesDiagnosticsAndCompactDump)
{
    const std::string json_text = R"({
      "configuration": {
        "num_cpus": 1,
        "policy": "fixed",
        "start": ["H", "L"],
        "periodic": [{ "task": "H", "period": 2 }]
      },
      "nodes": [
        { "id": "H", "type": "task", "core": 0, "priority": 20, "time": [[2, 2]] },
        { "id": "L", "type": "task", "core": 0, "priority": 5, "deadline": 10, "time": [[3, 3]] }
      ]
    })";
    Diagnostics diag;
    auto loaded = io::read_tdg_json_string(json_text, "starve.json", {}, &diag);
    ASSERT_TRUE(loaded.ok());
    auto wf = verify::run_analysis_workflow(loaded.value(), {}, &diag);
    ASSERT_TRUE(wf.ok());
    ASSERT_TRUE(wf.value().report.has_value());

    // Default options include certificate & diagnostics & witness.
    const io::OrderedJson full = io::build_static_analysis_report_json(wf.value(), &diag);
    EXPECT_EQ(full.at("summary").at("schedulability"), "unschedulable");
    EXPECT_TRUE(full.contains("diagnostics"));
    bool found_l_cert = false;
    for (const auto &t : full.at("tasks"))
    {
        if (t.at("name") == "L")
        {
            EXPECT_TRUE(t.at("verdict").at("non_completion_certified").get<bool>());
            ASSERT_TRUE(t.contains("witness"));
            found_l_cert = t.at("witness").contains("non_completion_certificate");
        }
    }
    EXPECT_TRUE(found_l_cert);

    // Stripped compact options omit witness/certificates/diagnostics and produce single-line JSON.
    io::StaticAnalysisJsonOptions compact_opts;
    compact_opts.indent = -1;
    compact_opts.include_witness_traces = false;
    compact_opts.include_certificates = false;
    compact_opts.include_diagnostics = false;
    const std::string compact = io::format_static_analysis_json(wf.value(), &diag, compact_opts);
    // Single trailing newline only.
    const auto nl_pos = compact.find('\n');
    EXPECT_EQ(nl_pos, compact.size() - 1);

    const auto parsed = nlohmann::json::parse(compact);
    EXPECT_FALSE(parsed.contains("diagnostics"));
    for (const auto &t : parsed.at("tasks"))
    {
        EXPECT_FALSE(t.contains("witness"));
        if (t.contains("wcrt_decomposition"))
        {
            EXPECT_FALSE(t.at("wcrt_decomposition").contains("events"));
        }
    }
}

TEST(StaticAnalysisJsonTest, CliExportReportWorksAndHandlesWriteFailure)
{
    const std::string model = R"({
      "graph": { "name": "CliReportChannelOverflow" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["P", "C"],
        "periodic": [
          { "task": "P", "period": 4 },
          { "task": "C", "period": 12 }
        ]
      },
      "nodes": [
        { "id": "P", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]] },
        { "id": "C", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
      ],
      "edges": [
        { "source": "P", "target": "C", "kind": "channel", "buffer_size": 2, "payload_bytes": 64 }
      ]
    })";

    const std::string input_path = ptpn_test::write_temp_file("static_report_in_", ".json", model);
    const std::string report_path = testing::TempDir() + "ptpn_static_analysis_report_test.json";
    std::filesystem::remove(report_path);

    // Run without --diagnostics json: --export-report must STILL include diagnostics & channel overflow!
    const auto cli = ptpn_test::run_cli({"analyze", "-f", input_path, "--export-report", report_path});
    EXPECT_EQ(cli.exit_code, 0) << cli.stderr_text;
    ASSERT_TRUE(std::filesystem::exists(report_path));

    const auto rep = nlohmann::json::parse(read_text(report_path));
    EXPECT_EQ(rep.at("schema"), "ptpn.static-analysis");
    EXPECT_EQ(rep.at("version"), 1);
    EXPECT_EQ(rep.at("summary").at("schedulable"), false);
    EXPECT_EQ(rep.at("summary").at("counterexample"), "channel-overflow");
    ASSERT_EQ(rep.at("channels").size(), 1u);
    EXPECT_EQ(rep.at("channels")[0].at("overflow"), true);
    EXPECT_EQ(rep.at("channels")[0].at("payload_bytes"), 64);

    ASSERT_TRUE(rep.contains("diagnostics"));
    bool has_r_ana_007 = false;
    for (const auto &entry : rep.at("diagnostics").at("entries"))
    {
        if (entry.at("code") == "R-ANA-007")
        {
            has_r_ana_007 = true;
        }
    }
    EXPECT_TRUE(has_r_ana_007);

    // Unwritable report path must emit E-INT-002.
    const std::string bad_path = "/nonexistent-ptpn-report-dir/static_report.json";
    const auto bad_cli =
        ptpn_test::run_cli({"analyze", "-f", input_path, "--export-report", bad_path, "--diagnostics", "json"});
    EXPECT_NE(bad_cli.exit_code, 0);
    const auto env = ptpn_test::parse_envelope(bad_cli.stdout_text);
    EXPECT_NE(ptpn_test::find_diagnostic(env, "E-INT-002"), nullptr);

    std::filesystem::remove(input_path);
    std::filesystem::remove(report_path);
}

TEST(StaticAnalysisJsonTest, LegacyMetricsJsonMatchesGoldenSemanticallyWithoutNegativeZero)
{
    // Exact semantic match on hw.json (all fractions are dyadic: 0.2, 0.3, 0.375).
    {
        const lower::LoweredSystem sys = ptpn_test::lower_tdg_file("benchmarks/fixtures/motivating-examples/hw.json");
        auto explorer = ptpn_test::make_explorer(sys);
        explorer.build(10000);
        auto analyzer = ptpn_test::make_metrics_analyzer(explorer, sys, /*exact=*/true);
        verify::MetricsReport report = analyzer.analyze();
        report.peak_memory_kb = 0;
        report.lowering_ms = 0.0;
        report.exploration_ms = 0.0;
        report.metrics_ms = 0.0;

        const std::string rendered = io::format_metrics_json(report);
        EXPECT_EQ(rendered.find("-0"), std::string::npos);

        const nlohmann::json actual = nlohmann::json::parse(rendered);
        const nlohmann::json expected = nlohmann::json::parse(read_text("test/golden/hw.metrics.json"));
        EXPECT_EQ(actual, expected);
    }

    // Structural, integer-metric, and float-tolerance match on a.json (full IEEE double precision
    // in nlohmann::ordered_json replaces std::ostringstream's 6-digit truncation and eliminates -0).
    {
        const lower::LoweredSystem sys = ptpn_test::lower_tdg_file("benchmarks/fixtures/s-bench/a.json");
        auto explorer = ptpn_test::make_explorer(sys);
        explorer.build(10000);
        auto analyzer = ptpn_test::make_metrics_analyzer(explorer, sys, /*exact=*/true);
        verify::MetricsReport report = analyzer.analyze();
        report.peak_memory_kb = 0;
        report.lowering_ms = 0.0;
        report.exploration_ms = 0.0;
        report.metrics_ms = 0.0;

        const std::string rendered = io::format_metrics_json(report);
        EXPECT_EQ(rendered.find("-0"), std::string::npos);

        const nlohmann::json actual = nlohmann::json::parse(rendered);
        const nlohmann::json expected = nlohmann::json::parse(read_text("test/golden/a.metrics.json"));
        EXPECT_EQ(actual.at("states"), expected.at("states"));
        EXPECT_EQ(actual.at("transitions"), expected.at("transitions"));
        EXPECT_EQ(actual.at("schedulability"), expected.at("schedulability"));
        EXPECT_EQ(actual.at("hyperperiod"), expected.at("hyperperiod"));
        ASSERT_EQ(actual.at("tasks").size(), expected.at("tasks").size());
        for (std::size_t i = 0; i < actual.at("tasks").size(); ++i)
        {
            const auto &at = actual.at("tasks")[i];
            const auto &et = expected.at("tasks")[i];
            EXPECT_EQ(at.at("name"), et.at("name"));
            EXPECT_EQ(at.at("wcrt"), et.at("wcrt"));
            EXPECT_EQ(at.at("wcrt_lb"), et.at("wcrt_lb"));
            EXPECT_EQ(at.at("bcrt"), et.at("bcrt"));
            EXPECT_EQ(at.at("wcrt_evidence"), et.at("wcrt_evidence"));
        }
        ASSERT_EQ(actual.at("cores").size(), expected.at("cores").size());
        for (std::size_t i = 0; i < actual.at("cores").size(); ++i)
        {
            EXPECT_EQ(actual.at("cores")[i].at("core"), expected.at("cores")[i].at("core"));
            EXPECT_NEAR(actual.at("cores")[i].at("graph_busy_fraction").get<double>(),
                        expected.at("cores")[i].at("graph_busy_fraction").get<double>(), 1e-5);
        }
    }
}

} // namespace
