// ============================================================================
// File: test/test_io_and_diagnostics.cpp
// Role: Formal unit & regression tests for severity-preserving Diagnostics
//       eviction, untruncated exit-code tracking, clear() state reset (#78),
//       strict TDG JSON parsing/validation, Graphviz DOT formatting, Mermaid
//       deterministic ID/edge rendering, and LIFO multi-lock JSON/inspect
//       serialization (#79).
// ============================================================================

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "common/diagnostics.h"
#include "engine/dbm/clock_state.h"
#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "io/dot_writers.h"
#include "io/json_writers.h"
#include "io/mermaid_writer.h"
#include "io/static_analysis_json.h"
#include "io/tdg_json_reader.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "test_helpers.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

// ============================================================================
// 1. Diagnostics Collector Invariants (Issue #78)
// ============================================================================

TEST(DiagnosticsTest, SeverityPriorityEvictionRetainsHighSeverityAndTracksUntruncatedExitCode)
{
    Diagnostics diags;
    for (std::size_t i = 0; i < Diagnostics::kMaxDiagnostics; ++i)
    {
        diags.add_warning("E-VAL-030", "warning " + std::to_string(i), "task:W" + std::to_string(i));
    }
    EXPECT_EQ(diags.size(), Diagnostics::kMaxDiagnostics);
    EXPECT_FALSE(diags.truncated());
    EXPECT_TRUE(diags.ok());
    EXPECT_EQ(diags.exit_code(), 0);

    // Adding high-severity error + internal diagnostics past kMaxDiagnostics MUST evict
    // lower-severity warnings, retain both errors, mark truncated, and preserve exit code.
    diags.add("E-VAL-007", "invalid deadline", "task:Bad");
    diags.add("E-INT-001", "internal failure", "system:internal");
    EXPECT_EQ(diags.size(), Diagnostics::kMaxDiagnostics);
    EXPECT_TRUE(diags.truncated());
    EXPECT_FALSE(diags.ok());
    EXPECT_EQ(diags.exit_code(), 1); // internal (1) outranks validation (3)
    EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-007", "task:Bad"));
    EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-INT-001", "system:internal"));

    // Even when display capacity is already full of equal-retention-priority errors
    // (10 validation errors), a subsequent higher-precedence syntax error (exit code 2 < 3)
    // MUST still update untruncated exit_code() / !ok().
    Diagnostics cap_errors;
    for (std::size_t i = 0; i < Diagnostics::kMaxDiagnostics; ++i)
    {
        cap_errors.add("E-VAL-007", "val error " + std::to_string(i), "task:V" + std::to_string(i));
    }
    EXPECT_EQ(cap_errors.exit_code(), 3);
    cap_errors.add("E-SYN-001", "syntax error beyond cap", "file:x.json");
    EXPECT_TRUE(cap_errors.truncated());
    EXPECT_FALSE(cap_errors.ok());
    EXPECT_EQ(cap_errors.exit_code(), 2); // syntax (2) outranks validation (3)
}

TEST(DiagnosticsTest, ClearResetsTaintedExitCountsTruncationAndResultJson)
{
    Diagnostics diags;
    diags.mark_tainted("task:Tainted");
    EXPECT_TRUE(diags.is_tainted("task:Tainted"));
    diags.add("E-VAL-007", "suppressed", "task:Tainted");
    EXPECT_TRUE(diags.empty());

    for (std::size_t i = 0; i < Diagnostics::kMaxDiagnostics + 2; ++i)
    {
        diags.add("E-VAL-007", "err " + std::to_string(i), "task:E" + std::to_string(i));
    }
    diags.set_result_json("{\"ok\":false}");
    ASSERT_TRUE(diags.truncated());
    ASSERT_FALSE(diags.ok());
    ASSERT_TRUE(diags.result_json().has_value());

    diags.clear();
    EXPECT_TRUE(diags.empty());
    EXPECT_EQ(diags.size(), 0u);
    EXPECT_FALSE(diags.truncated());
    EXPECT_FALSE(diags.is_tainted("task:Tainted"));
    EXPECT_TRUE(diags.ok());
    EXPECT_EQ(diags.exit_code(), 0);
    EXPECT_FALSE(diags.result_json().has_value());

    // Previously tainted subject is accepted cleanly after clear().
    diags.add("E-VAL-007", "now accepted", "task:Tainted");
    EXPECT_EQ(diags.size(), 1u);
    EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-007", "task:Tainted"));
}

// ============================================================================
// 2. TDG JSON Reader Strict Validation (Issue #79)
// ============================================================================

TEST(IoReaderTest, TdgJsonReaderStrictValidationRejectsMalformedTypesAndConflictingAliases)
{
    // Syntax error -> E-SYN-001 with line/column.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string("{ \"nodes\": [ }", "bad.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-SYN-001"));
        ASSERT_FALSE(diags.entries().empty());
        ASSERT_TRUE(diags.entries()[0].location.has_value());
        EXPECT_GT(diags.entries()[0].location->line, 0);
    }

    // Non-object top level -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string("[]", "arr.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033"));
    }

    // Malformed configuration field type (`num_cpus` string instead of int) -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":"two"},"nodes":[]})", "cfg.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "config:num_cpus"));
    }

    // Malformed node time field (string instead of array) -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":1},"nodes":[{"id":"A","type":"task","time":"fast"}]})",
            "node.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033"));
    }

    // Malformed edge endpoint type (int instead of string) -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":1},"nodes":[{"id":"A","type":"task","time":[[1,1]]}],)"
            R"("edges":[{"source":123,"target":"A"}]})",
            "edge.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033"));
    }

    // Malformed resource lock capacity type -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":1,"resources":[{"id":"m1","kind":"mutex","capacity":"one"}]},"nodes":[]})",
            "lock.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033"));
    }

    // Conflicting alias keys on sporadic binding (`min_inter_arrival` vs `period`) -> E-VAL-033.
    {
        Diagnostics diags;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":1,"sporadic":[{"task":"A","min_inter_arrival":10,"period":20}]},)"
            R"("nodes":[{"id":"A","type":"task","time":[[1,1]]}]})",
            "alias.json", {}, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-033", "config:sporadic"));
    }

    // Invalid policy is STILL rejected even when `policy_override` is supplied!
    {
        Diagnostics diags;
        io::TdgReadOptions opts;
        opts.policy_override = tdg::SchedulePolicy::Fixed;
        const auto res = io::read_tdg_json_string(
            R"({"configuration":{"num_cpus":1,"policy":"not_a_real_policy"},)"
            R"("nodes":[{"id":"A","type":"task","time":[[1,1]]}]})",
            "pol.json", opts, &diags);
        EXPECT_FALSE(res.ok());
        EXPECT_TRUE(ptpn_test::has_diagnostic(diags, "E-VAL-034", "config:policy"));
    }
}

// ============================================================================
// 3. DOT, Mermaid, and JSON/Inspect Writers (Issue #79)
// ============================================================================

TEST(IoWritersTest, DotWritersFormatIntervalNewlinesDisjointIdsAndSignedLaxity)
{
    // Part A: P-TPN DOT uses disjoint `p_<i>` / `t_<i>` node IDs even when place and transition
    // share identical names, emits `I=[2, 5]`, and uses single `\n` (never double-escaped `\\n`).
    petri::Net net;
    const PlaceId p = net.add_place("dup", 1);
    net.set_initial_marking(p, 1);
    const TransitionId t = net.add_transition("dup", petri::TimeInterval(2, 5), 7, 0, true);
    net.set_pre_arc(p, t, 1);
    net.set_core_parallelism(0, 1);

    const std::string ptpn_dot = io::format_ptpn_dot(net);
    EXPECT_NE(ptpn_dot.find("p_0"), std::string::npos);
    EXPECT_NE(ptpn_dot.find("t_0"), std::string::npos);
    EXPECT_NE(ptpn_dot.find("p_0 -> t_0"), std::string::npos);
    EXPECT_NE(ptpn_dot.find("I=[2, 5]"), std::string::npos);
    EXPECT_NE(ptpn_dot.find("\\n"), std::string::npos);
    EXPECT_EQ(ptpn_dot.find("\\\\n"), std::string::npos);

    // Part B: SCG DOT renders signed negative and unbounded (`-∞`) ClockKind::Laxity lower bounds
    // without clamping to 0, and formats edge labels with single `\n` (not `\\n`).
    engine::ZoneGraph zg;
    engine::StateClass s0;
    s0.id = 0;
    s0.marking = {1};
    s0.struct_enabled = {0};
    s0.priority_enabled = {0};
    s0.clock_vars = {
        {engine::ClockKind::Zero, engine::NO_TRANSITION, engine::NO_TASK},
        {engine::ClockKind::Laxity, engine::NO_TRANSITION, 0},
        {engine::ClockKind::Laxity, engine::NO_TRANSITION, 1},
    };
    s0.exec_clock_of_transition = {-1};
    s0.zone = engine::DBM(3);
    // l(K0) in [-3, -1]: 0 - l0 <= 3 (=> l0 >= -3) and l0 - 0 <= -1 (=> l0 <= -1).
    s0.zone.set_constraint(0, 1, 3);
    s0.zone.set_constraint(1, 0, -1);
    // l(K1) in (-inf, 4]: 0 - l1 <= INF_TIME (unbounded below!) and l1 - 0 <= 4.
    s0.zone.set_constraint(0, 2, engine::INF_TIME);
    s0.zone.set_constraint(2, 0, 4);
    ASSERT_TRUE(s0.zone.minimize_and_check());

    const engine::SCVertex v0 = zg.add_vertex(s0);
    zg.add_edge(v0, v0, engine::FiringEdge(0, 2, 5));

    const std::string scg_dot = io::format_scg_dot(zg, net);
    EXPECT_NE(scg_dot.find("-3"), std::string::npos);
    EXPECT_NE(scg_dot.find("-\xE2\x88\x9E"), std::string::npos); // UTF-8 "-∞"
    EXPECT_NE(scg_dot.find("\\n@"), std::string::npos);
    EXPECT_EQ(scg_dot.find("\\\\n@"), std::string::npos);
}

TEST(IoWritersTest, MermaidWriterUniqueSanitizedIdsXorBranchesAndSporadicLabels)
{
    tdg::Graph g;
    g.platform.num_cpus = 2;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.start_bindings = {{"A-1", 1}};
    g.periodic_bindings.push_back(ptpn_test::make_periodic("A_1", 15, /*offset=*/2, /*jitter=*/1, /*sporadic=*/true));
    g.add_task(ptpn_test::make_task("A-1", 0, 10, {ptpn_test::seg(1, 1)}, 10));
    g.add_task(ptpn_test::make_task("A_1", 0, 5, {ptpn_test::seg(2, 2)}, 15));
    g.add_task(ptpn_test::make_task("B", 1, 5, {ptpn_test::seg(1, 1)}, 10));
    g.edges.push_back(ptpn_test::make_edge("A-1", "A_1", tdg::EdgeKind::Branch));
    g.edges.push_back(ptpn_test::make_edge("A-1", "B", tdg::EdgeKind::Branch));

    auto note_edge = ptpn_test::make_edge("A_1", "B", tdg::EdgeKind::Precedence);
    note_edge.style = "dashed";
    g.edges.push_back(std::move(note_edge));

    const std::string mmd = io::format_tdg_mermaid(g);
    const std::string mmd2 = io::format_tdg_mermaid(g);
    EXPECT_EQ(mmd, mmd2); // 100% deterministic

    // Distinct sanitized IDs for "A-1" and "A_1" (`n_A_1` and `n_A_1_2`).
    EXPECT_NE(mmd.find("n_A_1["), std::string::npos);
    EXPECT_NE(mmd.find("n_A_1_2["), std::string::npos);

    // Sporadic label, XOR branch rendering, and dashed annotation arrow.
    EXPECT_NE(mmd.find("sporadic>=15"), std::string::npos);
    EXPECT_NE(mmd.find("-->|\"xor\"|"), std::string::npos);
    EXPECT_NE(mmd.find("-.->"), std::string::npos);
}

TEST(IoWritersTest, JsonWritersLifoMultiLockDescribeSegmentsAndStaticAnalysisJson)
{
    // Part A: Legacy 2-lock task LIFO nesting in `format_tdg_description` (`describe_segments`).
    tdg::Graph g;
    g.platform.num_cpus = 1;
    g.policy = tdg::SchedulePolicy::Fixed;
    g.shared_locks = {"mutex_a", "mutex_b"};
    g.start_bindings = {{"T", 1}};
    g.add_task(ptpn_test::make_task(
        "T", 0, 10,
        {ptpn_test::seg(1, 1), ptpn_test::seg(2, 2), ptpn_test::seg(3, 3), ptpn_test::seg(4, 4), ptpn_test::seg(5, 5)},
        30, {"mutex_a", "mutex_b"}));
    g.add_task(ptpn_test::make_task("Unobs", 0, 1, {ptpn_test::seg(1, 1)}, 10));

    Diagnostics val_diags;
    const std::string desc = io::format_tdg_description(g, val_diags);
    EXPECT_NE(desc.find("pre-critical [1, 1]"), std::string::npos);
    EXPECT_NE(desc.find("holding {mutex_a} [2, 2]"), std::string::npos);
    EXPECT_NE(desc.find("holding {mutex_a, mutex_b} [3, 3]"), std::string::npos);
    EXPECT_NE(desc.find("holding {mutex_a} (after releasing mutex_b) [4, 4]"), std::string::npos);
    EXPECT_NE(desc.find("post-critical [5, 5]"), std::string::npos);

    // Part B: Static analysis JSON schema + unobserved task emits `null` rather than synthetic `0`.
    const auto wf = ptpn_test::run_workflow(g);
    ASSERT_TRUE(wf.report.has_value());
    const std::string json_text = io::format_static_analysis_json(wf);
    const auto parsed = nlohmann::json::parse(json_text);
    EXPECT_EQ(parsed.at("schema").get<std::string>(), std::string(io::kStaticAnalysisSchema));
    EXPECT_EQ(parsed.at("version").get<int>(), io::kStaticAnalysisSchemaVersion);
    ASSERT_TRUE(parsed.contains("tasks"));

    bool checked_t = false;
    bool checked_unobs = false;
    for (const auto &tj : parsed.at("tasks"))
    {
        if (tj.at("name") == "T")
        {
            checked_t = true;
            EXPECT_TRUE(tj.at("observed").get<bool>());
            EXPECT_EQ(tj.at("timing").at("wcrt").get<int>(), 15);
        }
        else if (tj.at("name") == "Unobs")
        {
            checked_unobs = true;
            EXPECT_FALSE(tj.at("observed").get<bool>());
            EXPECT_TRUE(tj.at("timing").at("wcrt").is_null());
            EXPECT_TRUE(tj.at("timing").at("bcrt").is_null());
        }
    }
    EXPECT_TRUE(checked_t);
    EXPECT_TRUE(checked_unobs);
}

} // namespace
