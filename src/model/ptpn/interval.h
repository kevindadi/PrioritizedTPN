// =============================================================================
// file: src/model/ptpn/interval.h
// Static firing time intervals for Priority Time Petri Net (PTPN) transitions.
//
// Mathematical Model & Invariants:
//   A transition firing interval I = <earliest, latest> defines the permissible
//   clock age range in R_{>= 0} for firing once enabled:
//     - earliest in [0, kInfTime)  (finite non-negative lower bound; no transition
//       can become enabled to fire at t = +infinity in R_{>= 0})
//     - latest == kInfTime (unbounded upper bound) OR latest >= earliest
//     - non-empty integer domain under the symbolic engine's closed-integer DBM
//       projection (see limitation below).
//
// Closed-Integer DBM Projection Limitation:
//   The symbolic state-class engine represents zones with closed integer
//   difference constraints (x_i - x_j <= c, c in Z) without a strictness bit.
//   Consequently, finite open endpoints are contracted onto their tightest
//   contained integer bounds:
//     (e, l] -> [e + 1, l],   [e, l) -> [e, l - 1],   (e, l) -> [e + 1, l - 1].
//   Under dense-time (R_{>= 0}) semantics this integer contraction under-
//   approximates fractional firing instants inside (e, e + 1) and (l - 1, l).
//   Use `has_open_endpoint()` (and `Net::has_open_intervals()`) to detect models
//   containing open intervals when exact dense-time soundness is required.
//
//   Future architectural strategy to lift this limitation:
//     Encode each DBM entry as a (value, strict_bit) pair (e.g., UPPAAL-style
//     `(bound << 1) | strict_bit` with `<=` = 1 and `<` = 0, or a dedicated
//     64-bit bound struct) and propagate strictness across Floyd-Warshall
//     addition `(c1, p1) + (c2, p2) = (c1 + c2, min(p1, p2))`, `tighten()`,
//     `extrapolate()`, and LP witness extraction.
// =============================================================================
#ifndef PTPN_MODEL_PTPN_INTERVAL_H
#define PTPN_MODEL_PTPN_INTERVAL_H

#include <compare>
#include <limits>
#include <stdexcept>
#include <string>

#include "common/ids.h"

namespace ptpn::petri
{

/// Static firing time interval `<earliest, latest>` over R_{>= 0} (with
/// `latest == kInfTime` denoting an unbounded upper bound).
///
/// Invariant: every constructed `TimeInterval` satisfies `is_valid()`:
///   `0 <= earliest < kInfTime`, `latest == kInfTime || latest >= earliest`,
///   and `has_non_empty_integer_domain()`.
struct TimeInterval
{
    int earliest = 0;
    int latest = kInfTime;
    bool left_open = false;
    bool right_open = false;

    TimeInterval() = default;

    /// Constructs a validated static firing interval.
    /// Throws `std::invalid_argument` if `earliest < 0`, `earliest >= kInfTime`,
    /// `latest < earliest` (when finite), or the projected integer domain is empty.
    TimeInterval(int e, int l, bool left_open = false, bool right_open = false)
        : earliest(e), latest(l), left_open(left_open), right_open(right_open)
    {
        if (earliest < 0)
        {
            throw std::invalid_argument("earliest time must be non-negative");
        }
        if (earliest >= kInfTime)
        {
            throw std::invalid_argument("earliest time must be finite (< kInfTime)");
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

    /// Returns true if either endpoint is declared open (`left_open || right_open`).
    /// Downstream verifiers use this predicate to flag models subject to the
    /// closed-integer DBM open-endpoint contraction.
    [[nodiscard]] constexpr bool has_open_endpoint() const noexcept
    {
        return left_open || right_open;
    }

    /// Smallest integer time satisfying the lower bound (`kInfTime` if unreachable).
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
        if (right_open)
        {
            return latest == std::numeric_limits<int>::min() ? latest : latest - 1;
        }
        return latest;
    }

    /// Returns true when at least one finite non-negative integer valuation lies
    /// inside the interval (`0 <= earliest < kInfTime` and `eff_e <= eff_l`).
    [[nodiscard]] constexpr bool has_non_empty_integer_domain() const noexcept
    {
        if (earliest < 0 || earliest >= kInfTime)
        {
            return false;
        }
        if (latest != kInfTime && latest < earliest)
        {
            return false;
        }
        if (left_open && earliest >= kInfTime - 1)
        {
            return false;
        }
        const int eff_e = effective_earliest();
        const int eff_l = effective_latest();
        if (eff_e >= kInfTime)
        {
            return false;
        }
        return eff_l == kInfTime || eff_e <= eff_l;
    }

    /// Validates finiteness of `earliest`, non-negativity, endpoint ordering,
    /// and non-empty integer domain.
    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return earliest >= 0 && earliest < kInfTime && (latest == kInfTime || latest >= earliest) &&
               has_non_empty_integer_domain();
    }

    /// Returns true if finite integer `time` lies within the effective interval bounds.
    [[nodiscard]] constexpr bool contains(int time) const noexcept
    {
        if (!is_valid() || time == kInfTime)
        {
            return false;
        }
        const int eff_l = effective_latest();
        return time >= effective_earliest() && (eff_l == kInfTime || time <= eff_l);
    }

    /// Formats the interval using standard bracket/parenthesis notation (e.g., `[2, 5]`, `(2, ∞)`).
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const TimeInterval &) const = default;
};

} // namespace ptpn::petri

#endif // PTPN_MODEL_PTPN_INTERVAL_H
