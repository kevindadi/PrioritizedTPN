#include <gtest/gtest.h>
#include <limits>
#include <random>
#include <vector>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "engine/dbm/dbm_simd.h"

namespace
{

namespace state_class = ptpn::engine;

TEST(DbmSimdTest, RelaxRowMatchesScalarAcrossExtremeBounds)
{
    std::mt19937 rng(0x5EED1234u);
    const std::vector<int> special_vals = {
        0,
        1,
        -1,
        7,
        -9,
        state_class::INF_TIME,
        state_class::INF_TIME - 1,
        state_class::INF_TIME - 5,
        std::numeric_limits<int>::min(),
        std::numeric_limits<int>::min() + 1,
        std::numeric_limits<int>::min() + 7,
    };
    std::uniform_int_distribution<int> val_dist(-50, 50);
    std::uniform_int_distribution<size_t> pick_special(0, special_vals.size() - 1);

    for (size_t n : {size_t{1}, size_t{3}, size_t{7}, size_t{8}, size_t{15}, size_t{16}, size_t{29}, size_t{37}})
    {
        for (int trial = 0; trial < 200; ++trial)
        {
            std::vector<int> row_simd(n);
            std::vector<int> row_ref(n);
            std::vector<int> row_k(n);
            for (size_t j = 0; j < n; ++j)
            {
                const int a = (trial % 3 == 0) ? special_vals[pick_special(rng)] : val_dist(rng);
                const int b = (trial % 4 == 0) ? special_vals[pick_special(rng)] : val_dist(rng);
                row_simd[j] = a;
                row_ref[j] = a;
                row_k[j] = b;
            }

            int ik = 0;
            if (trial % 7 == 0)
            {
                ik = 0;
            }
            else if (trial % 5 == 0)
            {
                ik = special_vals[pick_special(rng)];
                if (ik == state_class::INF_TIME)
                {
                    ik = 17;
                }
            }
            else
            {
                ik = val_dist(rng);
            }

            state_class::detail::relax_row(row_simd.data(), ik, row_k.data(), n);
            state_class::detail::relax_row_scalar(row_ref.data(), ik, row_k.data(), n);
            EXPECT_EQ(row_simd, row_ref) << "n=" << n << " ik=" << ik << " trial=" << trial;
        }
    }
}

TEST(DbmSimdTest, CanonicalTrackingAndMinimalConstraintsRoundTripRandomZones)
{
    std::mt19937 rng(20261130u);
    for (int trial = 0; trial < 600; ++trial)
    {
        const size_t dim = static_cast<size_t>(2 + (trial % 15));
        state_class::DBM zone(dim);

        // Build varied feasible zones including equalities (zero-cycles), lower bounds, and diffs.
        const int num_ops = static_cast<int>(dim * 3);
        for (int op = 0; op < num_ops; ++op)
        {
            const size_t i = rng() % dim;
            const size_t j = rng() % dim;
            if (i == j)
            {
                continue;
            }
            int bound = static_cast<int>((rng() % 41)) - 10;
            if (j == 0 && bound < 0)
            {
                bound = -bound;
            }
            if (i == 0 && bound > 0)
            {
                bound = -bound;
            }
            zone.set_constraint(i, j, bound);
        }

        // Exercise non-canonical is_consistent() before minimize().
        const bool expected_consistent = [&]() {
            state_class::DBM copy = zone;
            return copy.minimize_and_check();
        }();
        EXPECT_EQ(zone.is_consistent(), expected_consistent);

        zone.minimize();
        EXPECT_EQ(zone.is_consistent(), expected_consistent);
        if (!expected_consistent)
        {
            const auto minimal = zone.minimal_constraints();
            const auto reconstructed = state_class::DBM::from_minimal_constraints(dim, minimal);
            EXPECT_FALSE(reconstructed.is_consistent());
            continue;
        }

        const auto minimal = zone.minimal_constraints();
        EXPECT_LE(minimal.size(), dim * (dim - 1));
        const auto reconstructed = state_class::DBM::from_minimal_constraints(dim, minimal);
        EXPECT_EQ(reconstructed.raw_matrix(), zone.raw_matrix()) << "trial=" << trial;

        // Exercise SIMD zone inclusion against a relaxed copy.
        state_class::DBM relaxed = zone;
        if (dim > 2)
        {
            relaxed.set_constraint(1, 2, state_class::INF_TIME);
            relaxed.minimize();
            EXPECT_TRUE(zone.included_in(relaxed));
        }
    }
}

TEST(DbmSimdTest, MinimalConstraintsHandleZeroEquivalenceCyclesAndNegativeLaxity)
{
    state_class::DBM zone(5);
    // x1 == x2 (zero cycle), x3 == x4 - 4 (offset cycle), x0 - x4 <= -3 (negative laxity).
    zone.set_constraint(1, 2, 0);
    zone.set_constraint(2, 1, 0);
    zone.set_constraint(3, 4, -4);
    zone.set_constraint(4, 3, 4);
    zone.set_constraint(0, 3, -5);
    zone.set_constraint(3, 0, 12);
    zone.set_constraint(1, 0, 20);
    zone.set_constraint(0, 1, -2);
    zone.minimize();
    ASSERT_TRUE(zone.is_consistent());

    const auto minimal = zone.minimal_constraints();
    EXPECT_LT(minimal.size(), 5u * 4u);
    const auto round_trip = state_class::DBM::from_minimal_constraints(5, minimal);
    EXPECT_EQ(round_trip.raw_matrix(), zone.raw_matrix());
}

} // namespace
