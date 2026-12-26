// =============================================================================
// file: src/engine/dbm/clock_state.h
// Shared clock-bound sentinel constants for the DBM engine.
//
// Invariants:
//   - `INF_TIME` equals `kInfTime` (`INT_MAX = 2,147,483,647`) and represents
//     unbounded difference constraints (`x_i - x_j < +infinity`).
//   - Finite model timing bounds should remain well below `~10^9` so pairwise
//     32-bit DBM sums (`a + b`) do not saturate prematurely to `INF_TIME` or
//     `INT_MIN` during Floyd-Warshall closure (see `dbm_internal.h`).
// =============================================================================
#ifndef PTPN_ENGINE_DBM_CLOCK_STATE_H
#define PTPN_ENGINE_DBM_CLOCK_STATE_H

#include "common/ids.h"

namespace ptpn::engine
{

/// Sentinel representing an unbounded (`+infinity`) DBM difference entry.
inline constexpr int INF_TIME = kInfTime;

} // namespace ptpn::engine

#endif // PTPN_ENGINE_DBM_CLOCK_STATE_H
