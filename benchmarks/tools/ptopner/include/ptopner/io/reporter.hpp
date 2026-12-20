#pragma once

#include <string>
#include <vector>

#include "ptopner/graph/state_graph.hpp"
#include "ptopner/verify/verifier.hpp"

namespace ptopner {

struct VerifyReport {
  std::string model_path;
  StateGraph graph;
  std::vector<FormulaVerdict> verdicts;
};

void print_verify_text(const VerifyReport& report);
void print_verify_json(const VerifyReport& report);
void print_graph_text(const StateGraph& graph, const PtopnModel& model);

}  // namespace ptopner
