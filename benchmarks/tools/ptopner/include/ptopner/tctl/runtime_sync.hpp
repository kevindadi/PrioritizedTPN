#pragma once

#include "ptopner/graph/state_graph.hpp"
#include "ptopner/model/ptopn_model.hpp"

namespace ptopner {

// Copies model, state graph, and formulas into global TCTL runtime state (state.hpp).
void prepare_tctl_runtime(const StateGraph& graph, const PtopnModel& model);

}  // namespace ptopner
