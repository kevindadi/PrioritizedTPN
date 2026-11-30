#ifndef PTPN_MODEL_TDG_VALIDATE_H
#define PTPN_MODEL_TDG_VALIDATE_H

#include <string>
#include <vector>

#include "common/diagnostics.h"
#include "model/tdg/graph.h"

namespace ptpn::tdg {

struct ValidationResult {
  bool success = true;
  std::vector<std::string> errors;
  std::vector<std::string> warnings;

  void add_error(std::string err) {
    success = false;
    errors.push_back(std::move(err));
  }

  void add_warning(std::string warn) {
    warnings.push_back(std::move(warn));
  }
};

struct PendingMeasurement {
  std::string task;
  int expected_segments = 1;
  std::vector<std::string> locks;
  std::string wcet_method;
  std::string wcet_artifact;
};

[[nodiscard]] constexpr int expected_time_segment_count(std::size_t lock_count) noexcept {
  return static_cast<int>(2 * lock_count + 1);
}

ValidationResult validate_graph(const Graph& graph, bool allow_pending_time = false,
                                Diagnostics* diagnostics = nullptr);

std::vector<PendingMeasurement> collect_pending_measurements(const Graph& graph);

}  // namespace ptpn::tdg

#endif  // PTPN_MODEL_TDG_VALIDATE_H
