#include "ptopner/io/reporter.hpp"

#include <cstdio>

#include "ptopner/model/ptopn_model.hpp"

namespace ptopner {

void print_verify_text(const VerifyReport& report) {
  std::printf("Model: %s\n", report.model_path.c_str());
  std::printf("States: %d (markings=%d, truncated=%d)\n", report.graph.state_count(),
              report.graph.marking_count(), report.graph.hit_marking_limit() ? 1 : 0);

  for (std::size_t i = 0; i < report.verdicts.size(); i++) {
    const auto& verdict = report.verdicts[i];
    std::printf("TCTL%zu: satisfying=%d initial_valid=%d all_states_valid=%d\n", i + 1,
                verdict.satisfying_count, verdict.initial_valid ? 1 : 0,
                verdict.all_states_valid ? 1 : 0);
  }
}

void print_verify_json(const VerifyReport& report) {
  std::printf("{\n");
  std::printf("  \"model\": \"%s\",\n", report.model_path.c_str());
  std::printf("  \"state_count\": %d,\n", report.graph.state_count());
  std::printf("  \"marking_count\": %d,\n", report.graph.marking_count());
  std::printf("  \"truncated\": %s,\n", report.graph.hit_marking_limit() ? "true" : "false");
  std::printf("  \"formulas\": [\n");
  for (std::size_t i = 0; i < report.verdicts.size(); i++) {
    const auto& verdict = report.verdicts[i];
    std::printf(
        "    {\"index\": %zu, \"satisfying_count\": %d, \"initial_valid\": %s, "
        "\"all_states_valid\": %s}%s\n",
        i + 1, verdict.satisfying_count, verdict.initial_valid ? "true" : "false",
        verdict.all_states_valid ? "true" : "false",
        i + 1 == report.verdicts.size() ? "" : ",");
  }
  std::printf("  ]\n");
  std::printf("}\n");
}

void print_graph_text(const StateGraph& graph, const PtopnModel& model) {
  std::printf("GRAPH states=%d markings=%d truncated=%d\n", graph.state_count(),
              graph.marking_count(), graph.hit_marking_limit() ? 1 : 0);
  for (int i = 0; i < graph.state_count(); i++) {
    const auto& marking = graph.markings()[static_cast<std::size_t>(i)];
    std::printf("STATE %d PLACES", i);
    for (int p = 0; marking.place[static_cast<std::size_t>(p)] != -1; p++) {
      const int place_index = marking.place[static_cast<std::size_t>(p)];
      std::printf(" %s=%d", model.places()[static_cast<std::size_t>(place_index)].name.c_str(),
                  marking.place_token[static_cast<std::size_t>(p)]);
    }
    std::printf(" ENABLED");
    for (int e = 0; marking.enable_t[static_cast<std::size_t>(e)] != -1; e++) {
      const int transition_index = marking.enable_t[static_cast<std::size_t>(e)];
      std::printf(" %s@%d",
                  model.transitions()[static_cast<std::size_t>(transition_index)].name.c_str(),
                  marking.h[static_cast<std::size_t>(e)]);
    }
    std::printf("\n");
    const auto& edges = graph.edges()[static_cast<std::size_t>(i)];
    for (int n = 0; edges.next[static_cast<std::size_t>(n)] != -1; n++) {
      std::printf("EDGE %d %d %d\n", i, edges.next[static_cast<std::size_t>(n)],
                  edges.time[static_cast<std::size_t>(n)]);
    }
  }
}

}  // namespace ptopner
