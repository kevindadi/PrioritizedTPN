#ifndef PTPN_MODEL_PTPN_INTERVAL_H
#define PTPN_MODEL_PTPN_INTERVAL_H

#include <compare>
#include <stdexcept>
#include <string>

#include "common/ids.h"

namespace ptpn::petri
{

/// Static firing time interval `[earliest, latest]` (with `kInfTime` for an
/// unbounded upper bound). Note: the symbolic DBM uses closed integer inequalities
/// (`x_i - x_j <= c`), so open endpoints (`left_open`/`right_open`) are projected
/// onto their tightest integer bounds `[earliest + 1, latest - 1]`.
struct TimeInterval
{
    int earliest = 0;
    int latest = kInfTime;
    bool left_open = false;
    bool right_open = false;

    TimeInterval() = default;

    TimeInterval(int e, int l, bool left_open = false, bool right_open = false)
        : earliest(e), latest(l), left_open(left_open), right_open(right_open)
    {
        if (earliest < 0)
        {
            throw std::invalid_argument("earliest time must be non-negative");
        }
        if (latest != kInfTime && latest < earliest)
        {
            throw std::invalid_argument("latest time must be >= earliest time");
        }
        if (!has_non_empty_integer_domain())
        {
            throw std::invalid_argument("time interval has an empty integer domain");
        }
    }

    /// Smallest integer time satisfying the lower bound.
    [[nodiscard]] constexpr int effective_earliest() const noexcept
    {
        if (earliest >= kInfTime)
        {
            return kInfTime;
        }
        if (left_open)
        {
            return earliest >= kInfTime - 1 ? kInfTime : earliest + 1;
        }
        return earliest;
    }

    /// Largest integer time satisfying the upper bound (`kInfTime` if unbounded).
    [[nodiscard]] constexpr int effective_latest() const noexcept
    {
        if (latest == kInfTime)
        {
            return kInfTime;
        }
        return right_open ? latest - 1 : latest;
    }

    /// Returns true when at least one integer valuation lies inside the interval.
    [[nodiscard]] constexpr bool has_non_empty_integer_domain() const noexcept
    {
        if (left_open && earliest >= kInfTime - 1)
        {
            return false;
        }
        return effective_latest() == kInfTime || effective_earliest() <= effective_latest();
    }

    /// Validates non-negativity, ordering, and non-empty integer domain.
    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return earliest >= 0 && (latest == kInfTime || latest >= earliest) && has_non_empty_integer_domain();
    }

    /// Returns true if integer `time` lies within the effective interval bounds.
    [[nodiscard]] constexpr bool contains(int time) const noexcept
    {
        return time >= effective_earliest() && (effective_latest() == kInfTime || time <= effective_latest());
    }

    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const TimeInterval &) const = default;
};

} // namespace ptpn::petri

#endif // PTPN_MODEL_PTPN_INTERVAL_H
