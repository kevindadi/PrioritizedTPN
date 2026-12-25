#include "engine/dbm/dbm.h"

#include <algorithm>
#include <atomic>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm_internal.h"
#include "engine/dbm/dbm_simd.h"

namespace ptpn::engine
{

namespace
{
std::atomic<std::size_t> g_dbm_minimize_calls{0};

bool minimize_raw_matrix(int *data, std::size_t n) noexcept
{
    for (std::size_t d = 0; d < n; ++d)
    {
        if (data[d * n + d] < 0)
        {
            return false;
        }
    }
    for (std::size_t k = 0; k < n; ++k)
    {
        const int *row_k = data + k * n;
        for (std::size_t i = 0; i < n; ++i)
        {
            if (i == k)
            {
                continue;
            }
            int *row_i = data + i * n;
            const int ik = row_i[k];
            if (ik == INF_TIME)
            {
                continue;
            }
            detail::relax_row(row_i, ik, row_k, n);
            if (row_i[i] < 0)
            {
                return false;
            }
        }
    }
    return true;
}

std::vector<std::size_t> normalize_frozen_clocks(std::size_t clock_count, const std::vector<std::size_t> &raw)
{
    std::vector<std::size_t> out;
    out.reserve(raw.size());
    for (const std::size_t c : raw)
    {
        if (c > 0 && c < clock_count)
        {
            out.push_back(c);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

} // namespace

void reset_dbm_instrumentation()
{
    g_dbm_minimize_calls.store(0, std::memory_order_relaxed);
}

DBMInstrumentation get_dbm_instrumentation()
{
    return {g_dbm_minimize_calls.load(std::memory_order_relaxed)};
}

DBM::DBM(std::size_t size) : matrix_(size * size, INF_TIME), clock_count_(size), canonical_(true)
{
    if (size > 0)
    {
        for (std::size_t i = 0; i < size; ++i)
        {
            matrix_[offset(i, i)] = 0;
        }
        if (size > 1)
        {
            for (std::size_t i = 1; i < size; ++i)
            {
                matrix_[offset(i, 0)] = INF_TIME;
                matrix_[offset(0, i)] = 0;
            }
        }
    }
}

DBM::DBM(const DBM &other)
    : matrix_(other.matrix_), clock_count_(other.clock_count_), frozen_clocks_(other.frozen_clocks_),
      canonical_(other.canonical_)
{
}

DBM &DBM::operator=(const DBM &other)
{
    if (this != &other)
    {
        matrix_ = other.matrix_;
        clock_count_ = other.clock_count_;
        frozen_clocks_ = other.frozen_clocks_;
        canonical_ = other.canonical_;
    }
    return *this;
}

void DBM::check_index(std::size_t i, std::size_t j) const
{
    if (i >= clock_count_ || j >= clock_count_)
    {
        throw std::out_of_range("DBM index out of range");
    }
}

void DBM::set_constraint(std::size_t i, std::size_t j, int bound)
{
    check_index(i, j);
    if (matrix_[offset(i, j)] != bound)
    {
        matrix_[offset(i, j)] = bound;
        canonical_ = false;
    }
}

int DBM::get_constraint(std::size_t i, std::size_t j) const
{
    check_index(i, j);
    return matrix_[offset(i, j)];
}

bool DBM::is_consistent() const
{
    if (clock_count_ == 0)
    {
        return true;
    }
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        if (matrix_[offset(i, i)] < 0)
        {
            return false;
        }
    }
    if (canonical_)
    {
        return true;
    }
    thread_local std::vector<int> scratch;
    scratch.assign(matrix_.begin(), matrix_.end());
    return minimize_raw_matrix(scratch.data(), clock_count_);
}

void DBM::minimize()
{
    g_dbm_minimize_calls.fetch_add(1, std::memory_order_relaxed);
    if (clock_count_ == 0)
    {
        canonical_ = true;
        return;
    }
    canonical_ = minimize_raw_matrix(matrix_.data(), clock_count_);
}

bool DBM::minimize_and_check()
{
    minimize();
    return canonical_;
}

bool DBM::tighten(std::size_t i, std::size_t j, int bound)
{
    check_index(i, j);
    for (std::size_t d = 0; d < clock_count_; ++d)
    {
        if (matrix_[offset(d, d)] < 0)
        {
            return false;
        }
    }
    if (!canonical_)
    {
        const std::size_t ij = offset(i, j);
        if (matrix_[ij] > bound)
        {
            matrix_[ij] = bound;
        }
        return minimize_and_check();
    }
    const std::size_t ij = offset(i, j);
    if (matrix_[ij] <= bound)
    {
        return true;
    }
    matrix_[ij] = bound;

    const int ji = matrix_[offset(j, i)];
    if (ji != INF_TIME)
    {
        const int cycle = detail::add_bound_exact(bound, ji);
        if (cycle < 0)
        {
            matrix_[offset(i, i)] = cycle;
            canonical_ = false;
            return false;
        }
    }

    const int *row_j = matrix_.data() + j * clock_count_;
    for (std::size_t a = 0; a < clock_count_; ++a)
    {
        int *row_a = matrix_.data() + a * clock_count_;
        const int ai = row_a[i];
        if (ai == INF_TIME)
        {
            continue;
        }
        const int a_via = detail::add_bound_exact(ai, bound);
        if (a_via == INF_TIME)
        {
            continue;
        }
        detail::relax_row(row_a, a_via, row_j, clock_count_);
    }

    for (std::size_t a = 0; a < clock_count_; ++a)
    {
        if (matrix_[offset(a, a)] < 0)
        {
            canonical_ = false;
            return false;
        }
    }
    return true;
}

std::size_t DBM::add_clock()
{
    const std::size_t new_idx = clock_count_;
    resize(clock_count_ + 1);
    return new_idx;
}

void DBM::resize(std::size_t new_size)
{
    if (new_size == clock_count_)
    {
        return;
    }
    if (new_size < clock_count_ && !canonical_)
    {
        minimize();
    }
    const std::size_t old_size = clock_count_;
    const std::vector<int> old_matrix = matrix_;
    clock_count_ = new_size;
    matrix_.assign(new_size * new_size, INF_TIME);

    for (std::size_t i = 0; i < new_size; ++i)
    {
        matrix_[offset(i, i)] = 0;
    }
    if (new_size > 1)
    {
        for (std::size_t i = 1; i < new_size; ++i)
        {
            matrix_[offset(i, 0)] = INF_TIME;
            matrix_[offset(0, i)] = 0;
        }
    }

    const std::size_t preserved = std::min(old_size, new_size);
    for (std::size_t i = 0; i < preserved; ++i)
    {
        for (std::size_t j = 0; j < preserved; ++j)
        {
            matrix_[offset(i, j)] = old_matrix[i * old_size + j];
        }
    }
    for (std::size_t i = old_size; i < new_size; ++i)
    {
        initialize_clock(i);
    }
    if (new_size < old_size)
    {
        std::erase_if(frozen_clocks_, [new_size](std::size_t idx) { return idx >= new_size; });
    }
    else if (old_size > 1)
    {
        // Existing upper bounds D[k, 0] tighten D[k, new_c] = D[k, 0] + D[0, new_c] = D[k, 0].
        if (canonical_)
        {
            for (std::size_t k = 1; k < old_size; ++k)
            {
                const int k0 = matrix_[offset(k, 0)];
                if (k0 != INF_TIME)
                {
                    for (std::size_t c = old_size; c < new_size; ++c)
                    {
                        matrix_[offset(k, c)] = k0;
                    }
                }
            }
        }
        else
        {
            canonical_ = false;
        }
    }
}

void DBM::initialize_clock(std::size_t clock_idx)
{
    if (clock_idx >= clock_count_)
    {
        return;
    }
    matrix_[offset(clock_idx, clock_idx)] = 0;
    if (clock_idx == 0)
    {
        for (std::size_t i = 1; i < clock_count_; ++i)
        {
            matrix_[offset(0, i)] = 0;
            matrix_[offset(i, 0)] = INF_TIME;
        }
    }
    else
    {
        matrix_[offset(clock_idx, 0)] = INF_TIME;
        matrix_[offset(0, clock_idx)] = 0;
        for (std::size_t i = 1; i < clock_count_; ++i)
        {
            if (i != clock_idx)
            {
                matrix_[offset(clock_idx, i)] = INF_TIME;
                matrix_[offset(i, clock_idx)] = INF_TIME;
            }
        }
    }
}

bool DBM::is_empty() const
{
    return !is_consistent();
}

void DBM::prune()
{
    minimize();
}

std::string DBM::to_string() const
{
    if (clock_count_ == 0)
    {
        return "DBM(empty)";
    }
    std::ostringstream oss;
    oss << "DBM(size=" << clock_count_ << "):\n";
    oss << "   ";
    for (std::size_t j = 0; j < clock_count_; ++j)
    {
        oss << std::setw(8) << "x" << j;
    }
    oss << "\n";
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        oss << "x" << i << " ";
        for (std::size_t j = 0; j < clock_count_; ++j)
        {
            const int value = matrix_[offset(i, j)];
            if (value == INF_TIME)
            {
                oss << std::setw(8) << "inf";
            }
            else
            {
                oss << std::setw(8) << value;
            }
        }
        oss << "\n";
    }
    return oss.str();
}

bool DBM::operator==(const DBM &other) const
{
    if (clock_count_ != other.clock_count_ || frozen_clocks_ != other.frozen_clocks_)
    {
        return false;
    }
    if (canonical_ && other.canonical_)
    {
        return matrix_ == other.matrix_;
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
    if (!lhs.canonical_ || !rhs.canonical_)
    {
        return !lhs.canonical_ && !rhs.canonical_;
    }
    return lhs.matrix_ == rhs.matrix_;
}

bool DBM::operator<(const DBM &other) const
{
    if (clock_count_ != other.clock_count_)
    {
        return clock_count_ < other.clock_count_;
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
        if (!lhs.canonical_ || !rhs.canonical_)
        {
            if (lhs.canonical_ != rhs.canonical_)
            {
                return !lhs.canonical_;
            }
            return lhs.frozen_clocks_ < rhs.frozen_clocks_;
        }
        return lhs < rhs;
    }
    for (std::size_t i = 0; i < matrix_.size(); ++i)
    {
        if (matrix_[i] != other.matrix_[i])
        {
            if (matrix_[i] == INF_TIME)
            {
                return false;
            }
            if (other.matrix_[i] == INF_TIME)
            {
                return true;
            }
            return matrix_[i] < other.matrix_[i];
        }
    }
    return frozen_clocks_ < other.frozen_clocks_;
}

DBM DBM::from_raw(std::size_t clock_count, const int *data, const std::vector<std::size_t> &frozen_clocks,
                  bool canonical)
{
    if (clock_count > 0 && data == nullptr)
    {
        throw std::invalid_argument("DBM::from_raw requires non-null data when clock_count > 0");
    }
    DBM dbm(0);
    dbm.clock_count_ = clock_count;
    const std::size_t total = clock_count * clock_count;
    if (total > 0)
    {
        dbm.matrix_.assign(data, data + total);
    }
    dbm.frozen_clocks_ = normalize_frozen_clocks(clock_count, frozen_clocks);
    dbm.canonical_ = canonical;
    return dbm;
}

std::vector<MinimalConstraint> DBM::minimal_constraints() const
{
    if (clock_count_ == 0)
    {
        return {};
    }
    const DBM *source = this;
    DBM minimized_copy;
    if (!canonical_)
    {
        minimized_copy = *this;
        minimized_copy.minimize();
        source = &minimized_copy;
    }

    std::vector<MinimalConstraint> out;
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        const int diag = source->matrix_[i * clock_count_ + i];
        if (diag < 0)
        {
            out.push_back(MinimalConstraint{static_cast<std::uint16_t>(i), static_cast<std::uint16_t>(i), diag});
            return out;
        }
    }

    std::vector<std::size_t> rep(clock_count_);
    std::vector<std::vector<std::size_t>> groups(clock_count_);
    std::vector<std::size_t> reps;
    for (std::size_t i = 0; i < clock_count_; ++i)
    {
        std::size_t found = i;
        for (std::size_t r : reps)
        {
            const int ir = source->matrix_[i * clock_count_ + r];
            const int ri = source->matrix_[r * clock_count_ + i];
            if (ir != INF_TIME && ri != INF_TIME && static_cast<int64_t>(ir) + ri == 0)
            {
                found = r;
                break;
            }
        }
        rep[i] = found;
        if (found == i)
        {
            reps.push_back(i);
        }
        groups[found].push_back(i);
    }

    for (std::size_t r : reps)
    {
        const auto &g = groups[r];
        if (g.size() <= 1)
        {
            continue;
        }
        for (std::size_t idx = 0; idx < g.size(); ++idx)
        {
            const std::size_t u = g[idx];
            const std::size_t v = g[(idx + 1) % g.size()];
            out.push_back(MinimalConstraint{static_cast<std::uint16_t>(u), static_cast<std::uint16_t>(v),
                                            source->matrix_[u * clock_count_ + v]});
        }
    }

    for (std::size_t u : reps)
    {
        for (std::size_t v : reps)
        {
            if (u == v)
            {
                continue;
            }
            const int uv = source->matrix_[u * clock_count_ + v];
            if (uv == INF_TIME)
            {
                continue;
            }
            bool redundant = false;
            for (std::size_t k : reps)
            {
                if (k == u || k == v)
                {
                    continue;
                }
                const int uk = source->matrix_[u * clock_count_ + k];
                const int kv = source->matrix_[k * clock_count_ + v];
                if (uk == INF_TIME || kv == INF_TIME)
                {
                    continue;
                }
                if (detail::add_bound_exact(uk, kv) <= uv)
                {
                    redundant = true;
                    break;
                }
            }
            if (!redundant)
            {
                out.push_back(MinimalConstraint{static_cast<std::uint16_t>(u), static_cast<std::uint16_t>(v), uv});
            }
        }
    }

    return out;
}

DBM DBM::from_minimal_constraints(std::size_t clock_count, const std::vector<MinimalConstraint> &constraints,
                                  const std::vector<std::size_t> &frozen_clocks)
{
    DBM dbm(0);
    dbm.clock_count_ = clock_count;
    dbm.matrix_.assign(clock_count * clock_count, INF_TIME);
    dbm.frozen_clocks_ = normalize_frozen_clocks(clock_count, frozen_clocks);
    for (std::size_t i = 0; i < clock_count; ++i)
    {
        dbm.matrix_[i * clock_count + i] = 0;
    }
    for (const MinimalConstraint &c : constraints)
    {
        if (c.i < clock_count && c.j < clock_count)
        {
            const std::size_t idx = static_cast<std::size_t>(c.i) * clock_count + c.j;
            if (c.bound < dbm.matrix_[idx])
            {
                dbm.matrix_[idx] = c.bound;
            }
        }
    }
    dbm.minimize();
    return dbm;
}

} // namespace ptpn::engine
