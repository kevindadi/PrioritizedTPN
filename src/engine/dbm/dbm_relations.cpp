// =============================================================================
// file: src/engine/dbm/dbm_relations.cpp
// Binary zone relations and sound k-extrapolation on `ptpn::engine::DBM`:
//   - Intersection (`intersection`) with explicit empty-zone propagation
//   - Region-preserving k-extrapolation (`extrapolate`) with stopwatch support
//   - Inclusion (`included_in`), containment (`contains`), and downward-closure
//     inclusion (`included_in_downward_closure`).
//
// Sound k-Extrapolation Theory (Behrmann-Bouyer-Larsen Extra_M):
//   In classical timed-automata abstraction with maximum finite constant M = k,
//   Behrmann, Bouyer, Fleury & Larsen's `Extra_M` operator replaces each entry
//   `D[i, j] = (c, < / <=)` (`i != j`) by:
//     - `(inf, <)` if `c > k`
//     - `(-k, <)`  if `c < -k`   (i.e. `x_j - x_i > k`, strictly above boundary `k`)
//     - unchanged  otherwise.
//   Why the strict inequality `(-k, <)` is mandatory:
//     Under Alur-Dill region equivalence, `{x = k}` and `{x > k}` are distinct
//     regions: a guard `x <= k` is satisfied at `x = k` and falsified for `x > k`.
//     Relaxing `x_j - x_i >= k + 1` (i.e. `D[i, j] <= -(k + 1)`) to `-k` merges
//     `{x > k}` into `{x >= k}`, causing boundary aliasing where guards `x <= k`
//     become spuriously fireable on a point zone `x = k + 1`.
//   Closed-Integer DBM Adaptation:
//     Because this DBM encodes only non-strict integer inequalities (`<= c`, no
//     strict `<` bit), the tightest integer representation of strict `(-k, <)`
//     is `<= -(k + 1)`. Relaxing `bound < -(k + 1)` to `-(k + 1)` guarantees:
//       1. Sound over-approximation: `Z <= Extra_k(Z)` always.
//       2. No boundary aliasing on guards `<= k`: `x >= k + 1` stays disjoint
//          from `x <= k` (`x > k` does NOT contain `k`).
//       3. Finite convergence: unfrozen bounds take values in `[-(k+1), k] U {inf}`.
//     Note: dense-time open strips `k < x_j - x_i < k + 1` require an explicit
//     strictness bit `(value, strict_bit)` in future dense-time DBM extensions.
// =============================================================================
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
    if (empty_ || other.empty_)
    {
        return DBM::make_empty(clock_count_);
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
    if (empty_ || clock_count_ == 0 || k < 0)
    {
        return;
    }
    if (!canonical_)
    {
        minimize();
        if (empty_ || !canonical_)
        {
            return;
        }
    }
    // Behrmann-Bouyer-Larsen Extra_M lower-bound ceiling in closed integer DBMs:
    // strict `(-k, <)` (x_j - x_i > k) maps to `<= -(k + 1)` so the extrapolated
    // zone never aliases the boundary `x_j - x_i == k` (guarding `k < INF_TIME - 1`
    // against signed overflow).
    const int neg_strict_k = (k < INF_TIME - 1) ? -(k + 1) : -k;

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
            else if (bound < neg_strict_k)
            {
                matrix_[ij] = neg_strict_k;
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
    if (clock_count_ != other.clock_count_)
    {
        return false;
    }
    if (canonical_ && other.canonical_)
    {
        // Both zones are canonical => both are guaranteed non-empty.
        if (frozen_clocks_ != other.frozen_clocks_)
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
    if (empty_)
    {
        // Mathematically, emptyset <= Z holds for every zone Z of matching dimension.
        return true;
    }
    if (other.empty_)
    {
        // Non-empty Z <= emptyset is false; lazily inconsistent lhs <= emptyset is true.
        return is_empty();
    }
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
    if (lhs.empty_)
    {
        return true;
    }
    if (rhs.empty_)
    {
        return false;
    }
    return lhs.included_in(rhs, relaxed_column);
}

} // namespace ptpn::engine
