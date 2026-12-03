#ifndef PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H
#define PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes::ext {

void inherit_priorities(std::vector<int>& effective,
                        const std::vector<std::pair<int, int>>& edges, std::size_t task_count);

struct ReleaseClassOptions {
  const char* label = "EDF";
  bool require_deadline = true;
  bool use_cpu_places = false;
  bool require_deterministic_segments = false;
  bool require_single_core = false;
  bool allow_dependencies = false;
};

struct ReleaseTaskIndex {
  std::vector<lower::TaskTrace> tasks;
  std::vector<int> task_of_transition;
  std::vector<int> task_of_periodic_transition;
  std::vector<int> task_of_release_transition;
};

[[nodiscard]] std::size_t count_task_tokens(const lower::TaskTrace& task,
                                            std::span<const int> marking);
[[nodiscard]] bool task_is_in_flight(const lower::TaskTrace& task, std::span<const int> marking);
[[nodiscard]] std::string task_name_or_ordinal(const std::vector<lower::TaskTrace>& tasks,
                                               std::size_t ordinal);

ReleaseTaskIndex build_release_task_index(const petri::Net& net,
                                          const lower::LoweringTrace& trace,
                                          const ReleaseClassOptions& options);

}  // namespace ptpn::passes::ext

#endif  // PTPN_PASSES_EXT_SCHEDULERS_POLICY_COMMON_H
