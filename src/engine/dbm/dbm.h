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
/// `x_i - x_j <= matrix[i * n + j]` with reference clock `x_0 == 0` and
/// optional frozen stopwatch clocks (`dot{x_i} = 0` during `future()` / `elapse_time()`).
class DBM
{
  public:
    explicit DBM(std::size_t size = 0);

    DBM(const DBM &other);
    DBM &operator=(const DBM &other);
    DBM(DBM &&other) noexcept = default;
    DBM &operator=(DBM &&other) noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return clock_count_;
    }

    void set_constraint(std::size_t i, std::size_t j, int bound);
    [[nodiscard]] int get_constraint(std::size_t i, std::size_t j) const;
    [[nodiscard]] bool is_consistent() const;
    void minimize();
    bool minimize_and_check();
    bool tighten(std::size_t i, std::size_t j, int bound);
    std::size_t add_clock();
    void resize(std::size_t new_size);
    void elapse_time(int delta);
    void future();
    void reset_clock(std::size_t clock_idx);
    void forget_clock(std::size_t clock_idx);
    void remove_clock(std::size_t clock_idx);
    [[nodiscard]] DBM restrict_clock(std::size_t clock_idx, int alpha, int beta) const;
    void constrain_upper_bound(std::size_t clock_idx, int beta);
    void synchronize_clocks(const std::vector<std::size_t> &clock_indices);
    [[nodiscard]] DBM restrict_for_firing(std::size_t transition_id, int alpha, int beta) const;
    void freeze_clock(std::size_t clock_idx);
    void unfreeze_clock(std::size_t clock_idx);
    [[nodiscard]] bool is_frozen(std::size_t clock_idx) const;
    void copy_clock_constraints(std::size_t clock_idx, DBM &target) const;
    [[nodiscard]] DBM intersection(const DBM &other) const;
    void extrapolate(int k);
    [[nodiscard]] bool is_empty() const;
    void prune();
    [[nodiscard]] bool contains(const DBM &other) const;
    [[nodiscard]] bool included_in(const DBM &other) const;
    [[nodiscard]] bool included_in_downward_closure(const DBM &other, std::size_t clock) const;
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] const std::vector<int> &raw_matrix() const noexcept
    {
        return matrix_;
    }

    [[nodiscard]] static DBM from_raw(std::size_t clock_count, const int *data,
                                      const std::vector<std::size_t> &frozen_clocks = {}, bool canonical = true);

    [[nodiscard]] std::vector<MinimalConstraint> minimal_constraints() const;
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

    bool operator==(const DBM &other) const;
    bool operator<(const DBM &other) const;

  private:
    std::vector<int> matrix_;
    std::size_t clock_count_ = 0;
    std::vector<std::size_t> frozen_clocks_;
    bool canonical_ = true;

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
