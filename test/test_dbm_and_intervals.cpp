// ============================================================================
// File: test/test_dbm_and_intervals.cpp
// Role: Formal unit & regression tests for closed-integer DBM invariants,
//       empty-zone stickiness, k-extrapolation boundary separation, 64-bit
//       tightening, TimeInterval validation, and Net structural guards (#66).
// ============================================================================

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
#include "model/ptpn/net.h"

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
    // Closed-integer Extra_k maps strict `(-k, <)` to `-(k + 1) = -11` to prevent aliasing `x == k`.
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
        EXPECT_EQ(dbm.get_constraint(2, 1), -11);
        // Frozen clock x2 stays untouched.
        EXPECT_EQ(dbm.get_constraint(0, 2), -1);
        EXPECT_EQ(dbm.get_constraint(2, 0), 2);
    }

    // When x1 - x2 <= k, the diagonal remains intact (still sound: original ⊆ extrapolated)
    // and frozen clock x2 stays exact, while lower bound relaxes to `-(k + 1) = -11`.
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
        EXPECT_EQ(dbm.get_constraint(0, 1), -11);
        EXPECT_EQ(dbm.get_constraint(0, 2), -14);
        EXPECT_EQ(dbm.get_constraint(2, 0), 18);
    }

    // Boundary separation: `x == k` and `x > k` MUST remain disjoint under `extrapolate(k)`,
    // and frozen clocks exceeding `k` MUST NOT be extrapolated.
    {
        engine::DBM at_k(2);
        at_k.set_constraint(0, 1, -10);
        at_k.set_constraint(1, 0, 10);
        at_k.minimize();
        at_k.extrapolate(10);
        EXPECT_EQ(at_k.get_constraint(0, 1), -10);
        EXPECT_EQ(at_k.get_constraint(1, 0), 10);

        engine::DBM above_k(2);
        above_k.set_constraint(0, 1, -15);
        above_k.set_constraint(1, 0, 15);
        above_k.minimize();
        above_k.extrapolate(10);
        EXPECT_EQ(above_k.get_constraint(0, 1), -11);
        EXPECT_EQ(above_k.get_constraint(1, 0), engine::INF_TIME);
        EXPECT_FALSE(at_k.included_in(above_k));
        EXPECT_TRUE(above_k.intersection(at_k).is_empty());
        EXPECT_TRUE(above_k.restrict_clock(1, 0, 10).is_empty());

        engine::DBM frozen_large(2);
        frozen_large.set_constraint(0, 1, -25);
        frozen_large.set_constraint(1, 0, 30);
        frozen_large.minimize();
        frozen_large.freeze_clock(1);
        frozen_large.extrapolate(10);
        EXPECT_EQ(frozen_large.get_constraint(0, 1), -25);
        EXPECT_EQ(frozen_large.get_constraint(1, 0), 30);
    }
}

TEST(DbmTest, EmptyZoneExplicitRepresentationAndStickyPropagation)
{
    // DBM(0) is the valid 0-dimensional singleton zone; DBM::make_empty(0) is distinct and empty.
    const engine::DBM zero_dim(0);
    EXPECT_EQ(zero_dim.size(), 0u);
    EXPECT_FALSE(zero_dim.is_empty());
    EXPECT_TRUE(zero_dim.is_consistent());

    const engine::DBM empty0 = engine::DBM::make_empty(0);
    EXPECT_EQ(empty0.size(), 0u);
    EXPECT_TRUE(empty0.is_empty());
    EXPECT_FALSE(empty0.is_consistent());
    EXPECT_NE(zero_dim, empty0);

    const engine::DBM empty3 = engine::DBM::make_empty(3);
    EXPECT_EQ(empty3.size(), 3u);
    EXPECT_TRUE(empty3.is_empty());
    EXPECT_FALSE(empty3.is_consistent());
    EXPECT_EQ(empty3.to_string(), "DBM(empty)");

    // restrict_clock returns an explicit empty DBM of matching dimension when infeasible.
    engine::DBM zone(3);
    zone.set_constraint(0, 1, -2);
    zone.set_constraint(1, 0, 4);
    zone.minimize();
    const engine::DBM empty_restrict = zone.restrict_clock(1, 6, 8);
    EXPECT_EQ(empty_restrict.size(), 3u);
    EXPECT_TRUE(empty_restrict.is_empty());
    EXPECT_FALSE(empty_restrict.is_consistent());

    const engine::DBM inf_lower = zone.restrict_clock(1, engine::INF_TIME, engine::INF_TIME);
    EXPECT_EQ(inf_lower.size(), 3u);
    EXPECT_TRUE(inf_lower.is_empty());

    // Dropping the offending clock via resize() or remove_clock() MUST preserve empty_ (never resurrect).
    {
        engine::DBM bad(3);
        bad.set_constraint(0, 2, -5);
        bad.set_constraint(2, 0, 2); // inconsistent strictly on clock 2
        bad.resize(2);               // shrinks past clock 2
        EXPECT_EQ(bad.size(), 2u);
        EXPECT_TRUE(bad.is_empty());
        EXPECT_FALSE(bad.is_consistent());
        bad.resize(4);
        EXPECT_EQ(bad.size(), 4u);
        EXPECT_TRUE(bad.is_empty());
        EXPECT_FALSE(bad.minimize_and_check());
    }
    {
        engine::DBM bad(3);
        bad.set_constraint(2, 2, -1); // negative diagonal witness on clock 2
        bad.remove_clock(2);
        EXPECT_EQ(bad.size(), 2u);
        EXPECT_TRUE(bad.is_empty());
        EXPECT_FALSE(bad.is_consistent());
        EXPECT_FALSE(bad.minimize_and_check());
    }
}

TEST(DbmTest, MinimizeClampsPositiveDiagonalAndRejectsNegativeDiagonal)
{
    // Positive diagonal entry d[1][1] > 0 is normalized to 0 by minimize_raw_matrix.
    const std::vector<int> pos_diag = {
        0, -2, 0, //
        5, 7,  3, // d[1][1] == 7 > 0
        4, 2,  9  // d[2][2] == 9 > 0
    };
    engine::DBM dbm = engine::DBM::from_raw(3, pos_diag.data(), {}, /*canonical=*/false);
    ASSERT_TRUE(dbm.minimize_and_check());
    EXPECT_FALSE(dbm.is_empty());
    EXPECT_EQ(dbm.get_constraint(0, 0), 0);
    EXPECT_EQ(dbm.get_constraint(1, 1), 0);
    EXPECT_EQ(dbm.get_constraint(2, 2), 0);

    // Negative diagonal entry d[1][1] < 0 remains empty/inconsistent.
    const std::vector<int> neg_diag = {
        0, 0,  //
        5, -1  // d[1][1] == -1 < 0
    };
    engine::DBM bad = engine::DBM::from_raw(2, neg_diag.data(), {}, /*canonical=*/false);
    EXPECT_TRUE(bad.is_empty());
    EXPECT_FALSE(bad.minimize_and_check());
    EXPECT_TRUE(bad.is_empty());
}

TEST(DbmTest, TightenUses64BitArithmeticNearInfTime)
{
    // Positive 3-term tightening: D[1,2] = 1.5e9, bound(2,0) = 1.0e9 (32-bit sum 2.5e9 > INF_TIME),
    // D[0,3] = -1.6e9 -> exact 64-bit 3-term relaxation D[1,3] = 2.5e9 - 1.6e9 = 900'000'000.
    {
        engine::DBM dbm(4);
        dbm.set_constraint(1, 2, 1500000000);
        dbm.set_constraint(0, 3, -1600000000);
        dbm.set_constraint(3, 0, 1600000000);
        ASSERT_TRUE(dbm.minimize_and_check());
        ASSERT_EQ(dbm.get_constraint(1, 3), engine::INF_TIME);

        ASSERT_TRUE(dbm.tighten(2, 0, 1000000000));
        EXPECT_EQ(dbm.get_constraint(1, 3), 900000000);
        engine::DBM check = dbm;
        ASSERT_TRUE(check.minimize_and_check());
        EXPECT_EQ(check.raw_matrix(), dbm.raw_matrix());
    }

    // Negative 3-term negative-cycle detection: D[1,2] = -1.2e9, bound(2,3) = -1.0e9
    // (32-bit sum -2.2e9 < INT_MIN), D[3,1] = 1.5e9 -> cycle = -0.7e9 < 0 (infeasible!).
    {
        engine::DBM dbm(4);
        dbm.set_constraint(1, 2, -1200000000);
        dbm.set_constraint(3, 1, 1500000000);
        ASSERT_TRUE(dbm.minimize_and_check());
        EXPECT_FALSE(dbm.tighten(2, 3, -1000000000));
        EXPECT_TRUE(dbm.is_empty());
    }
}

TEST(DbmTest, ElapseTimeInfDelegatesToFutureAndRejectsNegative)
{
    engine::DBM base(3);
    base.set_constraint(0, 1, -2);
    base.set_constraint(1, 0, 5);
    base.set_constraint(0, 2, -4);
    base.set_constraint(2, 0, 7);
    ASSERT_TRUE(base.minimize_and_check());
    base.freeze_clock(2);

    engine::DBM via_future = base;
    via_future.future();

    engine::DBM via_inf_elapse = base;
    via_inf_elapse.elapse_time(engine::INF_TIME);

    EXPECT_FALSE(via_inf_elapse.is_empty());
    EXPECT_TRUE(via_inf_elapse.is_consistent());
    EXPECT_EQ(via_inf_elapse, via_future);
    EXPECT_THROW(base.elapse_time(-1), std::invalid_argument);
}

TEST(TimeIntervalTest, RejectsInfiniteEarliestAndNetDetectsOpenIntervalsAndInvalidParallelism)
{
    EXPECT_THROW(petri::TimeInterval(kInfTime, kInfTime), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(kInfTime, kInfTime, false, false), std::invalid_argument);

    const petri::TimeInterval closed(2, 5);
    const petri::TimeInterval left_open(2, 5, true, false);
    const petri::TimeInterval right_open(2, 5, false, true);
    const petri::TimeInterval both_open(2, 5, true, true);
    EXPECT_FALSE(closed.has_open_endpoint());
    EXPECT_TRUE(left_open.has_open_endpoint());
    EXPECT_TRUE(right_open.has_open_endpoint());
    EXPECT_TRUE(both_open.has_open_endpoint());

    petri::Net net;
    (void)net.add_transition("t_closed", closed, 1, 0);
    EXPECT_FALSE(net.has_open_intervals());
    (void)net.add_transition("t_open", left_open, 1, 0);
    EXPECT_TRUE(net.has_open_intervals());

    // Real cores (>= 0) reject non-positive parallelism; kControlCore allows 0.
    EXPECT_THROW(net.set_core_parallelism(0, 0), std::invalid_argument);
    EXPECT_THROW(net.set_core_parallelism(0, -1), std::invalid_argument);
    EXPECT_NO_THROW(net.set_core_parallelism(kControlCore, 0));

    petri::NetBuilder builder;
    EXPECT_THROW(builder.set_core_parallelism(0, 0), std::invalid_argument);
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
