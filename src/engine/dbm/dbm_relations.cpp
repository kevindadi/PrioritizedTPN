#include "engine/dbm/dbm.h"

#include <algorithm>
#include <iterator>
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
    if (frozen_clocks_ == other.frozen_clocks_)
    {
        result.frozen_clocks_ = frozen_clocks_;
    }
    else
    {
        result.frozen_clocks_.reserve(frozen_clocks_.size() + other.frozen_clocks_.size());
        std::set_union(frozen_clocks_.begin(), frozen_clocks_.end(), other.frozen_clocks_.begin(),
                       other.frozen_clocks_.end(), std::back_inserter(result.frozen_clocks_));
    }
    result.canonical_ = false;
    result.minimize();
    return result;
}

void DBM::extrapolate(int k)
{
    if (clock_count_ == 0 || k < 0)
    {
        return;
    }
    if (!canonical_)
    {
        minimize();
        if (!canonical_)
        {
            return;
        }
    }
    bool changed = false;
    const auto is_fixed = [this](std::size_t idx) { return idx == 0 || is_frozen(idx); };
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            // Keep unary bounds of frozen clocks (0, f) / (f, 0) and frozen-to-frozen
            // differences (f1, f2) untouched, while still extrapolating any entry touching
            // an unfrozen clock (including unfrozen-vs-frozen diagonals) so unbounded running
            // clocks converge finitely in the presence of frozen stopwatches.
            if (i == j || (is_fixed(i) && is_fixed(j)))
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
        canonical_ = false;
        minimize();
    }
}

bool DBM::contains(const DBM &other) const
{
    if (clock_count_ != other.clock_count_ || frozen_clocks_ != other.frozen_clocks_)
    {
        return false;
    }
    return other.included_in(*this);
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
    if (clock_count_ != other.clock_count_ || frozen_clocks_ != other.frozen_clocks_)
    {
        return false;
    }
    if (!canonical_ || !other.canonical_)
    {
        DBM lhs = *this;
        DBM rhs = other;
        if (!lhs.canonical_)
        {
            lhs.minimize();
        }
        if (!rhs.canonical_)
        {
            rhs.minimize();
        }
        if (!lhs.canonical_)
        {
            return true;
        }
        if (!rhs.canonical_)
        {
            return false;
        }
        return lhs.included_in(rhs, relaxed_column);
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
