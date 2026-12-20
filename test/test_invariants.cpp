#include <algorithm>
#include <cstddef>
#include <gtest/gtest.h>
#include <string>

#include "engine/dbm/dbm.h"
#include "engine/explorer.h"
#include "engine/state_class.h"
#include "io/dot_writers.h"
#include "lower/lower.h"
#include "model/ptpn/net.h"
#include "tdg_test_helpers.h"

namespace
{

using namespace ptpn;

const char *kExamples[] = {
    "benchmarks/fixtures/motivating-examples/hw.json", "benchmarks/fixtures/s-bench/a.json",
    "benchmarks/fixtures/p-bench/initial.json",        "benchmarks/fixtures/p-bench/same-core.json",
    "benchmarks/fixtures/p-bench/no-period.json",
};

bool is_sorted_subset(const engine::TransitionSet &subset, const engine::TransitionSet &superset)
{
    return std::includes(superset.begin(), superset.end(), subset.begin(), subset.end());
}

bool are_disjoint(const engine::TransitionSet &left, const engine::TransitionSet &right)
{
    for (std::size_t value : left)
    {
        if (engine::contains(right, value))
        {
            return false;
        }
    }
    return true;
}

TEST(InvariantsTest, NetStructureIsConsistent)
{
    for (const char *path : kExamples)
    {
        SCOPED_TRACE(path);
        const auto sys = ptpn_test::lower_tdg_file(path);
        const petri::Net &net = sys.net;

        ASSERT_TRUE(net.verify_structure());
        EXPECT_EQ(net.initial_marking().size(), net.num_places());

        for (std::size_t t = 0; t < net.num_transitions(); ++t)
        {
            std::size_t pre_sparse = 0;
            for (const auto &arc : net.pre_arcs(TransitionId{t}))
            {
                EXPECT_EQ(net.pre_weight(arc.place, TransitionId{t}), arc.weight);
                ++pre_sparse;
            }
            std::size_t pre_weight_nonzero = 0;
            for (std::size_t p = 0; p < net.num_places(); ++p)
            {
                pre_weight_nonzero += net.pre_weight(PlaceId{p}, TransitionId{t}) > 0 ? 1 : 0;
            }
            EXPECT_EQ(pre_sparse, pre_weight_nonzero);

            std::size_t post_sparse = 0;
            for (const auto &arc : net.post_arcs(TransitionId{t}))
            {
                EXPECT_EQ(net.post_weight(TransitionId{t}, arc.place), arc.weight);
                ++post_sparse;
            }
            std::size_t post_weight_nonzero = 0;
            for (std::size_t p = 0; p < net.num_places(); ++p)
            {
                post_weight_nonzero += net.post_weight(TransitionId{t}, PlaceId{p}) > 0 ? 1 : 0;
            }
            EXPECT_EQ(post_sparse, post_weight_nonzero);
        }
    }
}

TEST(InvariantsTest, StateClassSetsLayoutAndZoneAreConsistent)
{
    for (const char *path : kExamples)
    {
        SCOPED_TRACE(path);
        const auto sys = ptpn_test::lower_tdg_file(path);
        auto graph = ptpn_test::make_explorer(sys);
        graph.build(5000);
        const auto &scg = graph.graph();

        const std::size_t vertex_count = scg.num_vertices();
        for (engine::SCVertex vi = 0; vi < vertex_count; ++vi)
        {
            const engine::StateClass state = scg.vertex(vi);

            std::size_t enabled_count = 0;
            for (std::size_t t = 0; t < sys.net.num_transitions(); ++t)
            {
                if (sys.net.is_enabled(state.marking, TransitionId{t}))
                {
                    ++enabled_count;
                    EXPECT_TRUE(engine::contains(state.struct_enabled, t));
                }
            }
            EXPECT_EQ(enabled_count, state.struct_enabled.size());

            EXPECT_TRUE(is_sorted_subset(state.priority_enabled, state.struct_enabled));
            EXPECT_TRUE(is_sorted_subset(state.suspended, state.struct_enabled));
            EXPECT_TRUE(are_disjoint(state.priority_enabled, state.suspended));

            EXPECT_EQ(state.exec_clock_of_transition.size(), sys.net.num_transitions());
            EXPECT_EQ(state.susp_clock_of_transition.size(), sys.net.num_transitions());
            EXPECT_EQ(state.clock_vars.size(), state.zone.size());
            ASSERT_FALSE(state.clock_vars.empty());
            EXPECT_EQ(state.clock_vars[0].kind, engine::ClockKind::Zero);

            EXPECT_FALSE(state.zone.is_empty());
            EXPECT_TRUE(state.zone.is_consistent());
            engine::DBM copy = state.zone;
            ASSERT_TRUE(copy.minimize_and_check());
            EXPECT_EQ(copy.raw_matrix(), state.zone.raw_matrix());
        }

        std::size_t edge_count = 0;
        for (engine::SCVertex source = 0; source < scg.num_vertices(); ++source)
        {
            const engine::StateClass state = scg.vertex(source);
            for (const auto &rec : scg.out_edges(source))
            {
                ++edge_count;
                const auto &edge = rec.weight;
                EXPECT_TRUE(engine::contains(state.priority_enabled, static_cast<std::size_t>(edge.transition_id)));
            }
        }

        EXPECT_EQ(graph.statistics().total_states, vertex_count);
        EXPECT_EQ(graph.statistics().total_transitions, edge_count);
    }
}

TEST(InvariantsTest, ReachabilityBuildIsDeterministic)
{
    for (const char *path : kExamples)
    {
        SCOPED_TRACE(path);
        const auto first_sys = ptpn_test::lower_tdg_file(path);
        auto first = ptpn_test::make_explorer(first_sys);
        first.build(5000);

        const auto second_sys = ptpn_test::lower_tdg_file(path);
        auto second = ptpn_test::make_explorer(second_sys);
        second.build(5000);

        EXPECT_EQ(first.statistics().total_states, second.statistics().total_states);
        EXPECT_EQ(first.statistics().total_transitions, second.statistics().total_transitions);
        EXPECT_EQ(first.statistics().dedup_hits, second.statistics().dedup_hits);

        EXPECT_EQ(io::format_scg_dot(first.graph(), first_sys.net), io::format_scg_dot(second.graph(), second_sys.net));
    }
}

} // namespace
