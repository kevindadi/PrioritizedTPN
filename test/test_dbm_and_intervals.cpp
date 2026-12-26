#include <gtest/gtest.h>
#include <limits>
#include <random>
#include <stdexcept>
#include <vector>

#include "common/ids.h"
#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "engine/dbm/dbm_simd.h"
#include "model/ptpn/interval.h"

namespace
{

using namespace ptpn;

TEST(TimeIntervalTest, ClosedAndOpenIntegerDomainBounds)
{
    const petri::TimeInterval closed(2, 5);
    EXPECT_EQ(closed.effective_earliest(), 2);
    EXPECT_EQ(closed.effective_latest(), 5);
    EXPECT_TRUE(closed.contains(2));
    EXPECT_TRUE(closed.contains(5));
    EXPECT_FALSE(closed.contains(1));
    EXPECT_FALSE(closed.contains(6));

    const petri::TimeInterval unbounded(3, kInfTime);
    EXPECT_EQ(unbounded.effective_earliest(), 3);
    EXPECT_EQ(unbounded.effective_latest(), kInfTime);
    EXPECT_TRUE(unbounded.contains(100000));

    const petri::TimeInterval open(2, 5, true, true);
    EXPECT_EQ(open.effective_earliest(), 3);
    EXPECT_EQ(open.effective_latest(), 4);
    EXPECT_FALSE(open.contains(2));
    EXPECT_TRUE(open.contains(3));
    EXPECT_TRUE(open.contains(4));
    EXPECT_FALSE(open.contains(5));

    EXPECT_THROW(petri::TimeInterval(-1, 2), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(5, 3), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(2, 3, true, true), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(kInfTime - 1, kInfTime, true, false), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(kInfTime, kInfTime, true, false), std::invalid_argument);
}

TEST(DbmTest, FutureAndElapseTimeRespectFrozenStopwatches)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, -2);
    dbm.set_constraint(1, 0, 5);
    dbm.set_constraint(0, 2, -4);
    dbm.set_constraint(2, 0, 7);
    dbm.minimize();
    dbm.freeze_clock(2);

    engine::DBM elapse_copy = dbm;
    elapse_copy.elapse_time(3);
    // Unfrozen x1 shifts [2, 5] -> [5, 8]; frozen x2 stays [4, 7].
    EXPECT_EQ(elapse_copy.get_constraint(0, 1), -5);
    EXPECT_EQ(elapse_copy.get_constraint(1, 0), 8);
    EXPECT_EQ(elapse_copy.get_constraint(0, 2), -4);
    EXPECT_EQ(elapse_copy.get_constraint(2, 0), 7);
    EXPECT_EQ(elapse_copy.get_constraint(1, 2), 4);
    EXPECT_EQ(elapse_copy.get_constraint(2, 1), 2);

    engine::reset_dbm_instrumentation();
    dbm.future();
    EXPECT_EQ(engine::get_dbm_instrumentation().minimize_calls, 0u);
    EXPECT_EQ(dbm.get_constraint(1, 0), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(0, 1), -2);
    EXPECT_EQ(dbm.get_constraint(2, 0), 7);
    EXPECT_EQ(dbm.get_constraint(0, 2), -4);
    EXPECT_EQ(dbm.get_constraint(1, 2), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(2, 1), 5);

    engine::DBM minimized = dbm;
    minimized.minimize();
    EXPECT_EQ(dbm, minimized);
}

TEST(DbmTest, ResetForgetRemoveResizeAndTightenPreserveCanonicalForm)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, -2);
    dbm.set_constraint(1, 0, 4);
    dbm.set_constraint(0, 2, -3);
    dbm.set_constraint(2, 0, 6);
    dbm.minimize();

    engine::DBM r = dbm;
    r.reset_clock(1);
    EXPECT_EQ(r.get_constraint(0, 1), 0);
    EXPECT_EQ(r.get_constraint(1, 0), 0);
    EXPECT_EQ(r.get_constraint(2, 1), 6);
    EXPECT_EQ(r.get_constraint(1, 2), -3);

    engine::DBM f = dbm;
    f.freeze_clock(1);
    f.forget_clock(1);
    EXPECT_FALSE(f.is_frozen(1));
    EXPECT_EQ(f.get_constraint(0, 1), 0);
    EXPECT_EQ(f.get_constraint(1, 0), engine::INF_TIME);
    EXPECT_EQ(f.get_constraint(2, 1), 6);

    engine::DBM rem = dbm;
    rem.freeze_clock(2);
    rem.remove_clock(1);
    ASSERT_EQ(rem.size(), 2u);
    EXPECT_TRUE(rem.is_frozen(1));
    EXPECT_EQ(rem.get_constraint(0, 1), -3);
    EXPECT_EQ(rem.get_constraint(1, 0), 6);

    engine::DBM res = dbm;
    res.freeze_clock(2);
    res.resize(2);
    EXPECT_TRUE(res.frozen_clocks().empty());
    res.resize(3);
    EXPECT_EQ(res.get_constraint(1, 2), 4);
    EXPECT_EQ(res.get_constraint(2, 1), engine::INF_TIME);

    engine::DBM bad(2);
    bad.set_constraint(0, 1, -5);
    bad.set_constraint(1, 0, 5);
    bad.minimize();
    ASSERT_FALSE(bad.tighten(1, 0, 2));
    EXPECT_TRUE(bad.is_empty());
    EXPECT_FALSE(bad.tighten(1, 0, 10));
}

TEST(DbmTest, SynchronizeIntersectionContainmentAndDownwardClosure)
{
    engine::DBM disj(3);
    disj.set_constraint(0, 1, 0);
    disj.set_constraint(1, 0, 1);
    disj.set_constraint(0, 2, -3);
    disj.set_constraint(2, 0, 5);
    disj.minimize();
    disj.synchronize_clocks({1, 2});
    EXPECT_FALSE(disj.is_consistent());

    engine::DBM tight(2);
    tight.set_constraint(0, 1, -2);
    tight.set_constraint(1, 0, 4);
    tight.minimize();

    engine::DBM loose(2);
    loose.set_constraint(0, 1, -1);
    loose.set_constraint(1, 0, 6);
    loose.minimize();

    EXPECT_TRUE(loose.contains(tight));
    EXPECT_TRUE(tight.included_in(loose));
    EXPECT_FALSE(tight.contains(loose));

    const engine::DBM inter = tight.intersection(loose);
    EXPECT_EQ(inter, tight);

    auto history = [](int offset, int progress_max) {
        engine::DBM zone(3);
        zone.set_constraint(2, 0, progress_max);
        zone.set_constraint(1, 2, offset);
        zone.set_constraint(2, 1, -offset);
        zone.minimize();
        return zone;
    };
    EXPECT_TRUE(history(2, 4).included_in_downward_closure(history(3, 4), 1));
    EXPECT_FALSE(history(3, 4).included_in_downward_closure(history(2, 4), 1));
    EXPECT_FALSE(history(2, 4).included_in_downward_closure(history(10, 3), 1));
}

TEST(DbmTest, ExtrapolationRelaxesUnfrozenAndPreservesFrozenBounds)
{
    // Unfrozen clock x1 far above k and frozen stopwatch x2 <= k: diagonal (1,2)/(2,1) must
    // also extrapolate so x1's upper bound relaxes to INF_TIME while frozen x2 stays exact.
    {
        engine::DBM dbm(3);
        dbm.set_constraint(0, 1, -14);
        dbm.set_constraint(1, 0, 16);
        dbm.set_constraint(0, 2, -1);
        dbm.set_constraint(2, 0, 2);
        dbm.minimize();
        dbm.freeze_clock(2);

        const engine::DBM original = dbm;
        dbm.extrapolate(10);
        EXPECT_TRUE(original.included_in(dbm));
        EXPECT_EQ(dbm.get_constraint(1, 0), engine::INF_TIME);
        EXPECT_EQ(dbm.get_constraint(1, 2), engine::INF_TIME);
        EXPECT_EQ(dbm.get_constraint(2, 1), -10);
        // Frozen clock x2 stays untouched.
        EXPECT_EQ(dbm.get_constraint(0, 2), -1);
        EXPECT_EQ(dbm.get_constraint(2, 0), 2);
    }

    // When x1 - x2 <= k, the diagonal remains intact (still sound: original ⊆ extrapolated)
    // and frozen clock x2 stays exact.
    {
        engine::DBM dbm(3);
        dbm.set_constraint(0, 1, -12);
        dbm.set_constraint(1, 0, 15);
        dbm.set_constraint(0, 2, -14);
        dbm.set_constraint(2, 0, 18);
        dbm.minimize();
        dbm.freeze_clock(2);

        const engine::DBM original = dbm;
        dbm.extrapolate(10);
        EXPECT_TRUE(original.included_in(dbm));
        EXPECT_EQ(dbm.get_constraint(1, 0), 19);
        EXPECT_EQ(dbm.get_constraint(0, 1), -10);
        EXPECT_EQ(dbm.get_constraint(0, 2), -14);
        EXPECT_EQ(dbm.get_constraint(2, 0), 18);
    }
}

TEST(DbmTest, SimdRelaxRowAndMinimalConstraintsRoundTrip)
{
    constexpr int kMin = std::numeric_limits<int>::min();
    const std::vector<int> row_k = {0, 1, -1, 100, -100, engine::INF_TIME, engine::INF_TIME - 5, kMin + 5, kMin, 42};
    for (int ik : {0, 1, 7, -1, -7, engine::INF_TIME, engine::INF_TIME - 3, kMin + 3, kMin})
    {
        std::vector<int> a = {5, 10, -3, 200, -50, 0, 999, -999, 12, 34};
        std::vector<int> b = a;
        engine::detail::relax_row(a.data(), ik, row_k.data(), a.size());
        if (ik != engine::INF_TIME)
        {
            engine::detail::relax_row_scalar(b.data(), ik, row_k.data(), b.size());
        }
        EXPECT_EQ(a, b) << "mismatch for ik=" << ik;
    }

    std::mt19937 rng(20261226u);
    for (int trial = 0; trial < 20; ++trial)
    {
        const std::size_t n = 6;
        std::vector<int> point(n, 0);
        for (std::size_t i = 1; i < n; ++i)
        {
            point[i] = static_cast<int>(rng() % 20) - 5;
        }
        engine::DBM zone(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            for (std::size_t j = 0; j < n; ++j)
            {
                if (i != j)
                {
                    zone.set_constraint(i, j, point[i] - point[j] + static_cast<int>(rng() % 5));
                }
            }
        }
        ASSERT_TRUE(zone.minimize_and_check());
        const auto minimal = zone.minimal_constraints();
        const engine::DBM rebuilt = engine::DBM::from_minimal_constraints(n, minimal, zone.frozen_clocks());
        EXPECT_EQ(rebuilt, zone);
    }
}

} // namespace
