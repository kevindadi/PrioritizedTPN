#include "engine/dbm/dbm.h"

#include <algorithm>
#include <limits>
#include <vector>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm_internal.h"

namespace ptpn::engine
{

void DBM::elapse_time(int delta)
{
    if (delta <= 0 || clock_count_ == 0)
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
    for (std::size_t i = 1; i < clock_count_; ++i)
    {
        if (is_frozen(i))
        {
            continue;
        }
        const int current_upper = matrix_[offset(i, 0)];
        if (current_upper != INF_TIME)
        {
            matrix_[offset(i, 0)] = detail::safe_add_bound(current_upper, delta);
            changed = true;
        }
        const int current_lower = matrix_[offset(0, i)];
        if (current_lower != INF_TIME)
        {
            matrix_[offset(0, i)] = detail::safe_add_bound(current_lower, -delta);
            changed = true;
        }
        for (const std::size_t j : frozen_clocks_)
        {
            if (j == 0 || j >= clock_count_)
            {
                continue;
            }
            const int ij = matrix_[offset(i, j)];
            if (ij != INF_TIME)
            {
                matrix_[offset(i, j)] = detail::safe_add_bound(ij, delta);
                changed = true;
            }
            const int ji = matrix_[offset(j, i)];
            if (ji != INF_TIME)
            {
                matrix_[offset(j, i)] = detail::safe_add_bound(ji, -delta);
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

void DBM::future()
{
    if (clock_count_ <= 1)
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
    for (std::size_t i = 1; i < clock_count_; ++i)
    {
        if (is_frozen(i))
        {
            continue;
        }
        const std::size_t upper_bound_offset = offset(i, 0);
        if (matrix_[upper_bound_offset] != INF_TIME)
        {
            matrix_[upper_bound_offset] = INF_TIME;
            changed = true;
        }
        for (const std::size_t j : frozen_clocks_)
        {
            if (j == 0 || j >= clock_count_)
            {
                continue;
            }
            const std::size_t ij = offset(i, j);
            if (matrix_[ij] != INF_TIME)
            {
                matrix_[ij] = INF_TIME;
                changed = true;
            }
        }
    }
    // On a consistent canonical DBM, setting D[i, 0] = INF and D[i, j] = INF for
    // running i and frozen j preserves canonical closure.
    (void)changed;
}

void DBM::reset_clock(std::size_t clock_idx)
{
    check_index(clock_idx, clock_idx);
    if (clock_idx == 0)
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
    matrix_[offset(0, clock_idx)] = 0;
    matrix_[offset(clock_idx, 0)] = 0;
    for (std::size_t k = 0; k < clock_count_; ++k)
    {
        if (k == clock_idx)
        {
            continue;
        }
        matrix_[offset(clock_idx, k)] = matrix_[offset(0, k)];
        matrix_[offset(k, clock_idx)] = matrix_[offset(k, 0)];
    }
    matrix_[offset(clock_idx, clock_idx)] = 0;
}

void DBM::forget_clock(std::size_t clock_idx)
{
    check_index(clock_idx, clock_idx);
    if (clock_idx == 0)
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
    for (std::size_t i = 1; i < clock_count_; ++i)
    {
        if (i != clock_idx)
        {
            matrix_[offset(clock_idx, i)] = INF_TIME;
            matrix_[offset(i, clock_idx)] = matrix_[offset(i, 0)];
        }
    }
    matrix_[offset(clock_idx, 0)] = INF_TIME;
    matrix_[offset(0, clock_idx)] = 0;
    matrix_[offset(clock_idx, clock_idx)] = 0;
    unfreeze_clock(clock_idx);
}

void DBM::remove_clock(std::size_t clock_idx)
{
    if (clock_idx >= clock_count_ || clock_idx == 0)
    {
        return;
    }
    if (!canonical_)
    {
        minimize();
    }
    unfreeze_clock(clock_idx);
    const std::size_t new_count = clock_count_ - 1;
    std::vector<int> new_matrix(new_count * new_count, INF_TIME);
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        if (i == clock_idx)
        {
            continue;
        }
        const std::size_t new_i = (i < clock_idx) ? i : i - 1;
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            if (j == clock_idx)
            {
                continue;
            }
            const std::size_t new_j = (j < clock_idx) ? j : j - 1;
            new_matrix[new_i * new_count + new_j] = matrix_[offset(i, j)];
        }
    }
    matrix_ = std::move(new_matrix);
    clock_count_ = new_count;

    std::vector<std::size_t> new_frozen;
    new_frozen.reserve(frozen_clocks_.size());
    for (std::size_t idx : frozen_clocks_)
    {
        if (idx < clock_idx)
        {
            new_frozen.push_back(idx);
        }
        else if (idx > clock_idx)
        {
            new_frozen.push_back(idx - 1);
        }
    }
    frozen_clocks_ = std::move(new_frozen);
}

DBM DBM::restrict_clock(std::size_t clock_idx, int alpha, int beta) const
{
    if (clock_idx >= clock_count_)
    {
        return *this;
    }
    DBM result(*this);
    if (alpha != std::numeric_limits<int>::min())
    {
        if (!result.tighten(0, clock_idx, -alpha))
        {
            return DBM(0);
        }
    }
    if (beta != INF_TIME)
    {
        if (!result.tighten(clock_idx, 0, beta))
        {
            return DBM(0);
        }
    }
    return result;
}

void DBM::constrain_upper_bound(std::size_t clock_idx, int beta)
{
    if (clock_idx >= clock_count_ || beta == INF_TIME)
    {
        return;
    }
    const std::size_t upper_bound_offset = offset(clock_idx, 0);
    const int current_upper = matrix_[upper_bound_offset];
    if (current_upper == INF_TIME || beta < current_upper)
    {
        (void)tighten(clock_idx, 0, beta);
    }
}

void DBM::synchronize_clocks(const std::vector<std::size_t> &clock_indices)
{
    if (clock_indices.size() < 2)
    {
        return;
    }
    bool changed = false;
    for (std::size_t left = 0; left < clock_indices.size(); ++left)
    {
        const std::size_t first = clock_indices[left];
        if (first >= clock_count_)
        {
            continue;
        }
        for (std::size_t right = left + 1; right < clock_indices.size(); ++right)
        {
            const std::size_t second = clock_indices[right];
            if (second >= clock_count_)
            {
                continue;
            }
            if (matrix_[offset(first, second)] > 0)
            {
                matrix_[offset(first, second)] = 0;
                changed = true;
            }
            if (matrix_[offset(second, first)] > 0)
            {
                matrix_[offset(second, first)] = 0;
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

DBM DBM::restrict_for_firing(std::size_t transition_id, int alpha, int beta) const
{
    return restrict_clock(transition_id + 1, alpha, beta);
}

void DBM::freeze_clock(std::size_t clock_idx)
{
    if (clock_idx >= clock_count_ || clock_idx == 0)
    {
        return;
    }
    const auto it = std::lower_bound(frozen_clocks_.begin(), frozen_clocks_.end(), clock_idx);
    if (it == frozen_clocks_.end() || *it != clock_idx)
    {
        frozen_clocks_.insert(it, clock_idx);
    }
}

void DBM::unfreeze_clock(std::size_t clock_idx)
{
    const auto it = std::lower_bound(frozen_clocks_.begin(), frozen_clocks_.end(), clock_idx);
    if (it != frozen_clocks_.end() && *it == clock_idx)
    {
        frozen_clocks_.erase(it);
    }
}

bool DBM::is_frozen(std::size_t clock_idx) const
{
    return std::binary_search(frozen_clocks_.begin(), frozen_clocks_.end(), clock_idx);
}

void DBM::copy_clock_constraints(std::size_t clock_idx, DBM &target) const
{
    if (clock_idx >= clock_count_)
    {
        return;
    }
    if (clock_idx >= target.size())
    {
        target.resize(clock_idx + 1);
    }
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        if (i < target.size())
        {
            target.set_constraint(clock_idx, i, matrix_[offset(clock_idx, i)]);
            target.set_constraint(i, clock_idx, matrix_[offset(i, clock_idx)]);
        }
    }
    if (is_frozen(clock_idx))
    {
        target.freeze_clock(clock_idx);
    }
}

} // namespace ptpn::engine
