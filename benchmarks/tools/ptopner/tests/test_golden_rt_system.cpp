#include <catch2/catch_test_macros.hpp>

#include <string>

#include "ptopner/graph/state_graph.hpp"
#include "ptopner/io/parser.hpp"
#include "ptopner/tctl/runtime_sync.hpp"
#include "ptopner/state.hpp"
#include "ptopner/tctl/sat.hpp"
#include "ptopner/verify/verifier.hpp"

using namespace ptopner;

TEST_CASE("RT-System state graph golden") {
  const std::string path = std::string(PTOPNER_SOURCE_DIR) + "/examples/RT-System.ppn";
  const auto model = parse_ppn_file(path);
  REQUIRE(model.has_value());

  const StateGraph graph = StateGraph::build(*model);
  REQUIRE(graph.state_count() == 11);
  REQUIRE_FALSE(graph.hit_marking_limit());
}

TEST_CASE("RT-System synced formula Sat count") {
  const std::string path = std::string(PTOPNER_SOURCE_DIR) + "/examples/RT-System.ppn";
  const auto model = parse_ppn_file(path);
  REQUIRE(model.has_value());
  const StateGraph graph = StateGraph::build(*model);

  reset_model_state();
  prepare_tctl_runtime(graph, *model);

  marking_to_marking* universe = nullptr;
  marking_to_marking* tail = nullptr;
  for (int i = 0; i < graph.state_count(); i++) {
    auto* node = static_cast<marking_to_marking*>(std::malloc(sizeof(marking_to_marking)));
    node->marking_num = i;
    node->next = nullptr;
    if (universe == nullptr) {
      universe = tail = node;
    } else {
      tail->next = node;
      tail = node;
    }
  }

  for (int i = 0; i < kMaxMarkings; i++) {
    min_TCTL_time[i] = initial_TCTL_time[i];
    max_TCTL_time[i] = initial_TCTL_time[i];
  }

  marking_to_marking* result = Sat(universe, TCTL[1]);
  int count = 0;
  for (marking_to_marking* node = result; node != nullptr; node = node->next) {
    count++;
  }
  REQUIRE(count == 11);
}

TEST_CASE("RT-System TCTL golden verdicts") {
  const std::string path = std::string(PTOPNER_SOURCE_DIR) + "/examples/RT-System.ppn";
  const auto model = parse_ppn_file(path);
  REQUIRE(model.has_value());
  const StateGraph graph = StateGraph::build(*model);
  const auto verdicts = verify_model(path, *model, graph);
  REQUIRE(verdicts.size() == 3);
  REQUIRE_FALSE(verdicts[0].initial_valid);
  REQUIRE(verdicts[0].satisfying_count == 9);
  REQUIRE(verdicts[1].satisfying_count == 11);
  REQUIRE(verdicts[1].initial_valid);
  REQUIRE(verdicts[2].satisfying_count == 11);
  REQUIRE(verdicts[2].initial_valid);
}
