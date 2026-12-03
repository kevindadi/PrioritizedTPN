#ifndef PTPN_ENGINE_DBM_INTERNAL_H
#define PTPN_ENGINE_DBM_INTERNAL_H

#include <limits>

#include "engine/dbm/clock_state.h"

namespace ptpn::engine::detail
{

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
