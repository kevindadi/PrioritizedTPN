#pragma once

#include <vector>

#include "ptopner/graph/state_graph.hpp"
#include "ptopner/model/ptopn_model.hpp"

namespace ptopner {

struct FormulaVerdict {
  bool initial_valid = false;
  bool all_states_valid = false;
  bool some_states_only = false;
  int satisfying_count = 0;
};

std::vector<FormulaVerdict> verify_model(const std::string& model_path,
                                         const PtopnModel& model, const StateGraph& graph);

}  // namespace ptopner
