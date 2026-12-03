#include "engine/dbm/dbm.h"

#include <algorithm>
#include <stdexcept>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm_simd.h"

namespace ptpn::engine
{

DBM DBM::intersection(const DBM &other) const
{
    if (clock_count_ != other.clock_count_)
    {
        throw std::invalid_argument("DBM sizes must match for intersection");
    }
    DBM result(clock_count_);
    const std::size_t total = matrix_.size();
    for (std::size_t idx = 0; idx < total; ++idx)
    {
        result.matrix_[idx] = std::min(matrix_[idx], other.matrix_[idx]);
    }
    result.minimize();
    return result;
}

void DBM::extrapolate(int k)
{
    if (clock_count_ == 0 || k < 0)
    {
        return;
    }
    bool changed = false;
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        if (is_frozen(i))
        {
            continue;
        }
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            if (i == j || is_frozen(j))
            {
                continue;
            }
            const std::size_t ij = offset(i, j);
            const int bound = matrix_[ij];
            if (bound == INF_TIME)
            {
                continue;
            }
            if (bound > k)
            {
                matrix_[ij] = INF_TIME;
                changed = true;
            }
            else if (bound < -k)
            {
                matrix_[ij] = -k;
                changed = true;
            }
        }
    }
    if (changed)
    {
        minimize();
    }
}

bool DBM::contains(const DBM &other) const
{
    if (clock_count_ != other.clock_count_)
    {
        return false;
    }
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            const int this_bound = matrix_[offset(i, j)];
            const int other_bound = other.matrix_[other.offset(i, j)];
            if (other_bound != INF_TIME && (this_bound == INF_TIME || other_bound < this_bound))
            {
                return false;
            }
        }
    }
    return frozen_clocks_ == other.frozen_clocks_;
}

bool DBM::included_in(const DBM &other) const
{
    return included_in(other, clock_count_);
}

bool DBM::included_in_downward_closure(const DBM &other, std::size_t clock) const
{
    return clock > 0 && clock < clock_count_ && included_in(other, clock);
}

bool DBM::included_in(const DBM &other, std::size_t relaxed_column) const
{
    if (clock_count_ != other.clock_count_)
    {
        return false;
    }
    if (relaxed_column >= clock_count_)
    {
        return detail::zone_included_in(matrix_.data(), other.matrix_.data(), matrix_.size());
    }
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            const int this_bound = matrix_[offset(i, j)];
            const int other_bound = other.matrix_[other.offset(i, j)];
            if (j == relaxed_column || other_bound == INF_TIME)
            {
                continue;
            }
            if (this_bound == INF_TIME || this_bound > other_bound)
            {
                return false;
            }
        }
    }
    return true;
}

} // namespace ptpn::engine
