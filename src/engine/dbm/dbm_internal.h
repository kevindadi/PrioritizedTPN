// =============================================================================
// file: src/engine/dbm/dbm_internal.h
// Internal saturating 32-bit bound arithmetic helpers for DBM operations.
//
// 32-bit `int` Saturation Boundary (~10^9):
//   DBM entries are signed 32-bit integers with `INF_TIME = INT_MAX = 2,147,483,647`
//   (`~2.147e9`). For pairwise sums `lhs + rhs`:
//     - Any finite operands with `|lhs|, |rhs| <= 10^9` sum within `[-2e9, 2e9]`,
//       strictly inside `(INT_MIN, INF_TIME)` with zero saturation.
//     - Operands exceeding `~10^9` in magnitude may saturate positive sums to
//       `INF_TIME` (sound over-approximation for upper bounds, losing tightness)
//       or negative sums to `INT_MIN`.
//     - Multi-term sums such as the 3-term tightening relaxation
//       `D[a, i] + bound + D[j, b]` MUST NOT chain two saturating 32-bit adds,
//       because saturating `D[a, i] + bound` to `INF_TIME` would discard a valid
//       finite or negative-cycle relaxation when `D[j, b]` is strongly negative.
//       `DBM::tighten()` therefore evaluates 3-term sums in 64-bit `int64_t`.
// =============================================================================
#ifndef PTPN_ENGINE_DBM_INTERNAL_H
#define PTPN_ENGINE_DBM_INTERNAL_H

#include <limits>

#include "engine/dbm/clock_state.h"

namespace ptpn::engine::detail
{

/// Computes `lhs + rhs` in the extended integer domain `Z U {+infinity}`:
///   - `INF_TIME` acts as absorbing `+infinity`.
///   - Finite sums overflowing `INT_MAX` saturate to `INF_TIME`.
///   - Finite sums underflowing `INT_MIN` saturate to `INT_MIN`.
/// Safe without saturation whenever `|lhs|, |rhs| <= 10^9`.
inline int safe_add_bound(int lhs, int rhs) noexcept
{
    if (lhs == INF_TIME || rhs == INF_TIME)
    {
        return INF_TIME;
    }
    if ((rhs > 0 && lhs > std::numeric_limits<int>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<int>::min() - rhs))
    {
        return rhs > 0 ? INF_TIME : std::numeric_limits<int>::min();
    }
    return lhs + rhs;
}

} // namespace ptpn::engine::detail

#endif // PTPN_ENGINE_DBM_INTERNAL_H
