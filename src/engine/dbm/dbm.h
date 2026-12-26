// =============================================================================
// file: src/engine/dbm/dbm.h
// Closed-integer Difference Bound Matrix (DBM) representing convex clock zones
// with frozen stopwatches for Priority Time Petri Net (PTPN) state classes.
//
// Mathematical Representation:
//   For clock count `n`, a DBM stores an `n x n` matrix `D` encoding the convex
//   clock zone over variables `x_0, x_1, ..., x_{n-1}`:
//     - `x_0 == 0` is the reference zero clock (when `n >= 1`).
//     - Each entry `D[i, j]` encodes the non-strict constraint `x_i - x_j <= D[i, j]`,
//       with `D[i, j] == INF_TIME` denoting an unbounded difference (`< +infinity`).
//     - `frozen_clocks_` stores sorted unique clock indices in `(0, n)` whose
//       stopwatch derivative is `dot{x_f} = 0` during `future()` / `elapse_time()`.
//
// Core Class Invariants:
//   1. Storage layout: `matrix_.size() == clock_count_ * clock_count_` always.
//   2. Frozen clocks: `frozen_clocks_` is strictly sorted, duplicate-free, and
//      contains only indices `0 < c < clock_count_`.
//   3. Explicit emptiness (`empty_`):
//      - `DBM(0)` represents the valid, non-empty 0-dimensional singleton zone `{()}`
//        (`empty_ == false`, `canonical_ == true`, `is_empty() == false`).
//      - `DBM::make_empty(n)` (including `n == 0`) represents the empty zone
//        `emptyset` of dimension `n` (`empty_ == true`, `canonical_ == false`,
//        `is_empty() == true`). When `n > 0`, `matrix_[0] = -1` is also maintained
//        as a raw negative-diagonal witness.
//      - Emptiness is sticky across all zone operations (`minimize`, `tighten`,
//        `resize`, `remove_clock`, `elapse_time`, `future`, `reset_clock`,
//        `forget_clock`, `extrapolate`, `restrict_clock`, `intersection`, etc.):
//        dropping a clock that carried a negative diagonal can NEVER resurrect an
//        inconsistent DBM into a consistent one.
//   4. Canonical normal form (`canonical_ == true`):
//      - Implies `!empty_` (non-empty, consistent zone).
//      - All diagonal entries satisfy `D[i, i] == 0`.
//      - All triples satisfy shortest-path closure `D[i, j] <= D[i, k] + D[k, j]`.
//
// Closed-Integer DBM Limitation & Future Strict-Bound Strategy:
//   Entries store plain signed 32-bit integers (`<= c`) without a strictness bit
//   (`< c`). This yields exact closed-zone semantics for integer-endpoint guards
//   and invariants, while:
//     - Open firing interval endpoints `(e, l)` are contracted to `[e + 1, l - 1]`
//       (see `model/ptpn/interval.h`).
//     - `extrapolate(k)` represents Behrmann-Bouyer-Larsen strict lower bounds
//       `(-k, <)` as `<= -(k + 1)` to prevent boundary aliasing (`x > k` vs `x = k`).
//   Future strict-bound architecture: replace raw `int` entries with an encoded
//   `(value, strict_bit)` representation (e.g., `(value << 1) | is_weak` in
//   `int32_t`/`int64_t`) so `< c` and `<= c` compose directly in Floyd-Warshall,
//   `tighten()`, `extrapolate()`, and dense-time open-interval guards.
// =============================================================================
#ifndef PTPN_ENGINE_DBM_DBM_H
#define PTPN_ENGINE_DBM_DBM_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ptpn::engine
{

/// Diagnostic counters for DBM canonicalization operations.
struct DBMInstrumentation
{
    std::size_t minimize_calls = 0;
};

/// Sparse difference constraint `x_i - x_j <= bound` serialized from a DBM.
struct MinimalConstraint
{
    std::uint16_t i = 0;
    std::uint16_t j = 0;
    int bound = 0;

    bool operator==(const MinimalConstraint &other) const noexcept = default;
};

void reset_dbm_instrumentation();
[[nodiscard]] DBMInstrumentation get_dbm_instrumentation();

/// Difference Bound Matrix (DBM) representing a convex clock zone
/// `x_i - x_j <= matrix[i * n + j]` with reference clock `x_0 == 0`,
/// optional frozen stopwatch clocks (`dot{x_i} = 0`), and explicit emptiness state.
class DBM
{
  public:
    /// Constructs a canonical non-empty zone of dimension `size`:
    ///   - `size == 0`: valid 0-dimensional singleton zone `{()}`.
    ///   - `size >= 1`: unconstrained non-negative clock cone `R_{>= 0}^{size - 1}`.
    explicit DBM(std::size_t size = 0);

    /// Constructs an explicit empty zone (`is_empty() == true`, `is_consistent() == false`)
    /// with clock dimension `num_clocks` (distinct from valid `DBM(0)` when `num_clocks == 0`).
    [[nodiscard]] static DBM make_empty(std::size_t num_clocks = 0);

    DBM(const DBM &other);
    DBM &operator=(const DBM &other);
    DBM(DBM &&other) noexcept = default;
    DBM &operator=(DBM &&other) noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return clock_count_;
    }

    /// Directly assigns matrix entry `D[i, j] = bound`, invalidating `canonical_`.
    /// Does not clear `empty_` on an already-empty DBM.
    void set_constraint(std::size_t i, std::size_t j, int bound);

    /// Reads matrix entry `D[i, j]` with bounds checking.
    [[nodiscard]] int get_constraint(std::size_t i, std::size_t j) const;

    /// Returns true iff the zone has at least one satisfying clock valuation
    /// (`!empty_` and no negative cycle in the difference graph).
    [[nodiscard]] bool is_consistent() const;

    /// Computes all-pairs shortest-path canonical closure in-place (enforcing `D[i, i] == 0`).
    /// Marks `empty_ = true` and `canonical_ = false` if a negative cycle is detected.
    void minimize();

    /// Canonicalizes in-place and returns true iff the resulting zone is consistent and non-empty.
    bool minimize_and_check();

    /// Intersects the zone with `x_i - x_j <= bound` in O(N^2) when canonical
    /// (evaluating 3-term sums in 64-bit arithmetic to avoid 32-bit saturation).
    /// Marks `empty_ = true` and returns false if the zone becomes empty.
    bool tighten(std::size_t i, std::size_t j, int bound);

    /// Appends an unconstrained non-negative clock and returns its new index.
    std::size_t add_clock();

    /// Resizes the clock dimension to `new_size`. When shrinking, canonicalizes first
    /// so transitive constraints are preserved and an inconsistent/empty zone can never
    /// be resurrected by dropping the clock carrying a negative diagonal entry.
    void resize(std::size_t new_size);

    /// Advances all unfrozen clocks by `delta >= 0` (`dot{x_f} = 0` for frozen clocks).
    /// Delegates `delta == INF_TIME` to `future()`; throws `std::invalid_argument` if `delta < 0`.
    void elapse_time(int delta);

    /// Unbounded delay closure (`Z^up`): removes upper bounds on unfrozen clocks relative
    /// to `x_0` and frozen clocks while preserving canonical form in O(N * |F|).
    void future();

    /// Resets `clock_idx` to `0` (`x_clock == x_0`), preserving canonical form.
    void reset_clock(std::size_t clock_idx);

    /// Existentially quantifies out `clock_idx` and re-initializes it to `x_clock >= 0`,
    /// unfreezing it and preserving canonical form.
    void forget_clock(std::size_t clock_idx);

    /// Projects out and removes `clock_idx` (`clock_idx > 0`), shifting higher indices
    /// and `frozen_clocks_`. Preserves `empty_ = true` if the zone is inconsistent/empty.
    void remove_clock(std::size_t clock_idx);

    /// Returns a copy restricted to `alpha <= x_clock <= beta` (`INT_MIN` / `INF_TIME`
    /// denote unbounded ends), or `DBM::make_empty(clock_count_)` when infeasible.
    [[nodiscard]] DBM restrict_clock(std::size_t clock_idx, int alpha, int beta) const;

    /// Tightens `x_clock <= beta` when `beta` is finite and strictly tighter than `D[clock, 0]`.
    void constrain_upper_bound(std::size_t clock_idx, int beta);

    /// Enforces pairwise equality `x_a == x_b` across all valid indices in `clock_indices`,
    /// marking the DBM empty if no valuation satisfies the synchronization.
    void synchronize_clocks(const std::vector<std::size_t> &clock_indices);

    /// Convenience wrapper calling `restrict_clock(transition_id + 1, alpha, beta)`.
    [[nodiscard]] DBM restrict_for_firing(std::size_t transition_id, int alpha, int beta) const;

    void freeze_clock(std::size_t clock_idx);
    void unfreeze_clock(std::size_t clock_idx);
    [[nodiscard]] bool is_frozen(std::size_t clock_idx) const;
    void copy_clock_constraints(std::size_t clock_idx, DBM &target) const;

    /// Computes the zone intersection `Z1 cap Z2`, returning an empty DBM of matching
    /// dimension if the intersection is unsatisfiable.
    [[nodiscard]] DBM intersection(const DBM &other) const;

    /// Applies Behrmann-Bouyer-Larsen k-extrapolation adapted to closed integer DBMs
    /// with frozen stopwatch preservation (see `dbm_relations.cpp` for theorem details).
    void extrapolate(int k);

    /// Returns true iff the zone is empty (`empty_ || !is_consistent()`).
    [[nodiscard]] bool is_empty() const;

    /// Alias for `minimize()`.
    void prune();

    /// Returns true iff `other` is included in `*this` (`other <= *this`).
    [[nodiscard]] bool contains(const DBM &other) const;

    /// Returns true iff `*this` is included in `other` (`*this <= other`).
    /// For equal clock dimensions, `emptyset <= Z` is true and non-empty `Z <= emptyset` is false.
    [[nodiscard]] bool included_in(const DBM &other) const;

    /// Returns true iff `*this` is included in the downward closure of `other` along `clock`.
    [[nodiscard]] bool included_in_downward_closure(const DBM &other, std::size_t clock) const;

    /// Returns `"DBM(empty)"` for empty zones, `"DBM(0-dim)"` for valid 0-clock zones,
    /// or a formatted tabular dump of the difference matrix.
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] const std::vector<int> &raw_matrix() const noexcept
    {
        return matrix_;
    }

    /// Reconstructs a DBM from a dense row-major matrix of `clock_count * clock_count` entries.
    /// Automatically marks `empty_ = true` and `canonical_ = false` if any diagonal entry is `< 0`.
    [[nodiscard]] static DBM from_raw(std::size_t clock_count, const int *data,
                                      const std::vector<std::size_t> &frozen_clocks = {}, bool canonical = true);

    /// Extracts a minimal irredundant set of difference constraints equivalent to this DBM
    /// (or a single negative diagonal witness `{i, i, neg}` when empty with `clock_count_ > 0`).
    [[nodiscard]] std::vector<MinimalConstraint> minimal_constraints() const;

    /// Reconstructs and canonicalizes a DBM from a sparse constraint list.
    [[nodiscard]] static DBM from_minimal_constraints(std::size_t clock_count,
                                                      const std::vector<MinimalConstraint> &constraints,
                                                      const std::vector<std::size_t> &frozen_clocks = {});

    [[nodiscard]] const std::vector<std::size_t> &frozen_clocks() const noexcept
    {
        return frozen_clocks_;
    }

    [[nodiscard]] bool is_canonical() const noexcept
    {
        return canonical_;
    }

    /// Semantic zone equality (comparing canonical form; all empty zones of equal dimension are equal).
    bool operator==(const DBM &other) const;

    /// Strict weak ordering consistent with `operator==` (empty zones sort before non-empty zones).
    bool operator<(const DBM &other) const;

  private:
    std::vector<int> matrix_;
    std::size_t clock_count_ = 0;
    std::vector<std::size_t> frozen_clocks_;
    bool canonical_ = true;
    bool empty_ = false;

    [[nodiscard]] std::size_t offset(std::size_t i, std::size_t j) const noexcept
    {
        return i * clock_count_ + j;
    }
    void check_index(std::size_t i, std::size_t j) const;
    void initialize_clock(std::size_t clock_idx);
    [[nodiscard]] bool included_in(const DBM &other, std::size_t relaxed_column) const;
};

} // namespace ptpn::engine

#endif // PTPN_ENGINE_DBM_DBM_H
