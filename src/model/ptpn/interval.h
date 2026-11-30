#ifndef PTPN_MODEL_PTPN_INTERVAL_H
#define PTPN_MODEL_PTPN_INTERVAL_H

#include <compare>
#include <stdexcept>
#include <string>

#include "common/ids.h"

namespace ptpn::petri {

struct TimeInterval {
  int earliest = 0;
  int latest = kInfTime;
  bool left_open = false;
  bool right_open = false;

  TimeInterval() = default;

  TimeInterval(int e, int l, bool left_open = false, bool right_open = false)
      : earliest(e), latest(l), left_open(left_open), right_open(right_open) {
    if (earliest < 0) {
      throw std::invalid_argument("earliest time must be non-negative");
    }
    if (latest != kInfTime && latest < earliest) {
      throw std::invalid_argument("latest time must be >= earliest time");
    }
  }

  [[nodiscard]] constexpr int effective_earliest() const noexcept {
    return left_open ? earliest + 1 : earliest;
  }

  [[nodiscard]] constexpr int effective_latest() const noexcept {
    if (latest == kInfTime) {
      return kInfTime;
    }
    return right_open ? latest - 1 : latest;
  }

  [[nodiscard]] constexpr bool has_non_empty_integer_domain() const noexcept {
    return effective_latest() == kInfTime || effective_earliest() <= effective_latest();
  }

  [[nodiscard]] constexpr bool is_valid() const noexcept {
    return earliest >= 0 && (latest == kInfTime || latest >= earliest) &&
           has_non_empty_integer_domain();
  }

  [[nodiscard]] constexpr bool contains(int time) const noexcept {
    return time >= effective_earliest() &&
           (effective_latest() == kInfTime || time <= effective_latest());
  }

  [[nodiscard]] std::string to_string() const;

  auto operator<=>(const TimeInterval&) const = default;
};

}  // namespace ptpn::petri

#endif  // PTPN_MODEL_PTPN_INTERVAL_H
