#include <climits>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>

#include "engine/explorer.h"
#include "io/dot_writers.h"
#include "io/json_writers.h"
#include "lower/lower.h"
#include "model/tdg/graph.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;
using ptpn_test::load_tdg;

bool json_approx_equal(const nlohmann::json &lhs, const nlohmann::json &rhs, double tol = 1e-5)
{
    if (lhs.is_number() && rhs.is_number())
    {
        return std::fabs(lhs.get<double>() - rhs.get<double>()) <= tol;
    }
    if (lhs.type() != rhs.type())
    {
        return false;
    }
    if (lhs.is_array())
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < lhs.size(); ++i)
        {
            if (!json_approx_equal(lhs[i], rhs[i], tol))
            {
                return false;
            }
        }
        return true;
    }
    if (lhs.is_object())
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }
        for (auto it = lhs.begin(); it != lhs.end(); ++it)
        {
            if (!rhs.contains(it.key()) || !json_approx_equal(it.value(), rhs.at(it.key()), tol))
            {
                return false;
            }
        }
        return true;
    }
    return lhs == rhs;
}

std::string read_text(const std::string &path)
{
    std::ifstream in(path);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

struct BenchmarkCounts
{
    const char *input;
    std::size_t places;
    std::size_t transitions;
    std::size_t states;
    std::size_t edges;
    std::size_t dedup_hits;
};

constexpr BenchmarkCounts kBenchmarks[] = {
    {"benchmarks/fixtures/s-bench/a.json", 8, 8, 33, 38, 6},
    {"benchmarks/fixtures/s-bench/b.json", 8, 8, 23, 27, 5},
    {"benchmarks/fixtures/motivating-examples/hw.json", 5, 5, 9, 9, 1},
    {"benchmarks/fixtures/p-bench/initial.json", 8, 8, 22, 25, 4},
    {"benchmarks/fixtures/p-bench/same-priority.json", 8, 8, 18, 21, 4},
    {"benchmarks/fixtures/p-bench/no-period.json", 6, 6, 9, 9, 1},
};

TEST(PipelineGolden, TdgPipelineMatchesBaselineCounts)
{
    for (const auto &test_case : kBenchmarks)
    {
        SCOPED_TRACE(test_case.input);
        const lower::LoweredSystem sys = ptpn_test::lower_tdg_file(test_case.input);
        EXPECT_EQ(sys.net.num_places(), test_case.places);
        EXPECT_EQ(sys.net.num_transitions(), test_case.transitions);

        auto graph = ptpn_test::make_explorer(sys);
        graph.build(5000);
        EXPECT_FALSE(graph.statistics().truncated);
        EXPECT_EQ(graph.statistics().total_states, test_case.states);
        EXPECT_EQ(graph.statistics().total_transitions, test_case.edges);
        EXPECT_EQ(graph.statistics().dedup_hits, test_case.dedup_hits);
    }
}

TEST(PipelineGolden, TieModesAgreeOnBaselineCounts)
{
    const lower::LoweredSystem fifo_sys =
        ptpn_test::lower_tdg_file("benchmarks/fixtures/p-bench/same-core.json", petri::TieMode::Fifo);
    auto fifo_graph = ptpn_test::make_explorer(fifo_sys);
    fifo_graph.build(5000);
    EXPECT_EQ(fifo_graph.statistics().total_states, 2979u);
    EXPECT_FALSE(fifo_graph.statistics().truncated);

    const lower::LoweredSystem arbitrary_sys =
        ptpn_test::lower_tdg_file("benchmarks/fixtures/p-bench/same-core.json", petri::TieMode::Arbitrary);
    auto arbitrary_graph = ptpn_test::make_explorer(arbitrary_sys);
    arbitrary_graph.build(5000);
    EXPECT_EQ(arbitrary_graph.statistics().total_states, 3408u);
    EXPECT_FALSE(arbitrary_graph.statistics().truncated);
}

TEST(PipelineGolden, PtpnDotMatchesGolden)
{
#if defined(_WIN32)
    GTEST_SKIP() << "Platform line endings / historical unordered_map golden on Windows";
#else
    for (const auto &test_case :
         {std::make_pair("benchmarks/fixtures/motivating-examples/hw.json", "test/golden/hw.ptpn.dot"),
          std::make_pair("benchmarks/fixtures/s-bench/a.json", "test/golden/a.ptpn.dot")})
    {
        SCOPED_TRACE(test_case.first);
        const lower::LoweredSystem sys = ptpn_test::lower_tdg_file(test_case.first);
        const std::string out = testing::TempDir() + "ptpn_test_ptpn.dot";
        ASSERT_TRUE(io::write_ptpn_dot(sys.net, out, &sys.trace));
        EXPECT_EQ(read_text(out), read_text(test_case.second));
    }
#endif
}

TEST(PipelineGolden, ScgDotMatchesGolden)
{
#if defined(_WIN32)
    GTEST_SKIP() << "Platform line endings / historical unordered_map golden on Windows";
#else
    const lower::LoweredSystem sys = ptpn_test::lower_tdg_file("benchmarks/fixtures/motivating-examples/hw.json");
    auto graph = ptpn_test::make_explorer(sys);
    graph.build(10000);
    const std::string out = testing::TempDir() + "ptpn_test_scg.dot";
    ASSERT_TRUE(io::write_scg_dot(graph.graph(), sys.net, out));
    EXPECT_EQ(read_text(out), read_text("test/golden/hw.scg.dot"));
#endif
}

TEST(PipelineGolden, MetricsJsonMatchesGolden)
{
#if defined(_WIN32)
    GTEST_SKIP() << "Platform line endings / historical unordered_map golden on Windows";
#else
    for (const auto &test_case :
         {std::make_pair("benchmarks/fixtures/motivating-examples/hw.json", "test/golden/hw.metrics.json"),
          std::make_pair("benchmarks/fixtures/s-bench/a.json", "test/golden/a.metrics.json")})
    {
        SCOPED_TRACE(test_case.first);
        const lower::LoweredSystem sys = ptpn_test::lower_tdg_file(test_case.first);
        auto graph = ptpn_test::make_explorer(sys);
        graph.build(10000);
        auto analyzer = ptpn_test::make_metrics_analyzer(graph, sys, /*exact=*/true);
        verify::MetricsReport report = analyzer.analyze();
        // Zero out non-deterministic OS memory and wall-clock telemetry before golden comparison.
        report.peak_memory_kb = 0;
        report.lowering_ms = 0.0;
        report.exploration_ms = 0.0;
        report.metrics_ms = 0.0;
        const std::string out = testing::TempDir() + "ptpn_test_metrics.json";
        ASSERT_TRUE(io::write_metrics_json(report, out));
        EXPECT_TRUE(json_approx_equal(nlohmann::json::parse(read_text(out)),
                                      nlohmann::json::parse(read_text(test_case.second))));
    }
#endif
}

TEST(PipelineGolden, WcetJsonSumsLargeIntervalsWithoutOverflow)
{
    tdg::Graph graph;
    graph.platform.num_cpus = 1;
    graph.platform.cores_per_cpu = 1;
    tdg::TaskSpec big;
    big.id = "BigTask";
    big.time = {{INT_MAX, INT_MAX}, {INT_MAX, INT_MAX}};
    graph.add_task(big);

    const std::string out = testing::TempDir() + "ptpn_test_wcet_overflow.json";
    ASSERT_TRUE(io::write_wcet_json(graph, out));

    nlohmann::json exported;
    {
        std::ifstream in(out);
        ASSERT_TRUE(in.is_open());
        in >> exported;
    }
    EXPECT_EQ(exported["tasks"][0]["wcet"].get<long long>(), 2LL * INT_MAX);
    EXPECT_EQ(exported["tasks"][0]["interval"][0].get<long long>(), 2LL * INT_MAX);
    EXPECT_EQ(exported["tasks"][0]["interval"][1].get<long long>(), 2LL * INT_MAX);
}

TEST(PipelineGolden, WcetJsonReportsIntervalsProvenanceAndCertification)
{
    tdg::Graph graph;
    graph.platform.num_cpus = 1;
    graph.platform.cores_per_cpu = 2;

    tdg::TaskSpec certified;
    certified.id = "Certified";
    certified.time = {{2, 4}, {1, 3}};
    certified.wcet = {"certified", "OTAWA", "sha256:abc"};
    graph.add_task(certified);

    tdg::TaskSpec modeled;
    modeled.id = "Modeled";
    modeled.time = {{5, 7}};
    graph.add_task(modeled);

    const std::string out = testing::TempDir() + "ptpn_test_wcet.json";
    ASSERT_TRUE(io::write_wcet_json(graph, out));

    nlohmann::json exported;
    {
        std::ifstream in(out);
        ASSERT_TRUE(in.is_open());
        in >> exported;
    }

    EXPECT_FALSE(exported["all_certified"].get<bool>());
    ASSERT_EQ(exported["tasks"].size(), 2u);

    const auto &certified_json = exported["tasks"][0];
    EXPECT_EQ(certified_json["name"], "Certified");
    EXPECT_EQ(certified_json["wcet"], 7);
    EXPECT_EQ(certified_json["interval"][0], 3);
    EXPECT_EQ(certified_json["interval"][1], 7);
    EXPECT_EQ(certified_json["segments"], 2);
    EXPECT_EQ(certified_json["wcet_kind"], "certified");
    EXPECT_EQ(certified_json["wcet_method"], "OTAWA");
    EXPECT_EQ(certified_json["wcet_artifact"], "sha256:abc");

    const auto &modeled_json = exported["tasks"][1];
    EXPECT_EQ(modeled_json["name"], "Modeled");
    EXPECT_EQ(modeled_json["wcet"], 7);
    EXPECT_EQ(modeled_json["segments"], 1);
    EXPECT_EQ(modeled_json["wcet_kind"], "model");
    EXPECT_EQ(modeled_json["wcet_method"], "");
    EXPECT_EQ(modeled_json["wcet_artifact"], "");

    graph.find_task("Modeled")->wcet = {"certified", "OTAWA", "sha256:def"};
    const std::string all_certified_path = testing::TempDir() + "ptpn_test_wcet_certified.json";
    ASSERT_TRUE(io::write_wcet_json(graph, all_certified_path));
    std::ifstream in(all_certified_path);
    ASSERT_TRUE(in.is_open());
    nlohmann::json all_certified;
    in >> all_certified;
    EXPECT_TRUE(all_certified["all_certified"].get<bool>());
}

} // namespace
