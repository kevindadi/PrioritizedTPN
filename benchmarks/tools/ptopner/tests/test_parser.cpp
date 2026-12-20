#include <catch2/catch_test_macros.hpp>

#include <string>

#include "ptopner/io/parser.hpp"

using namespace ptopner;

TEST_CASE("Parser reads RT-System.ppn") {
  const std::string path = std::string(PTOPNER_SOURCE_DIR) + "/examples/RT-System.ppn";
  const auto model = parse_ppn_file(path);
  REQUIRE(model.has_value());

  REQUIRE(model->transition_count() == 12);
  REQUIRE(model->place_count() == 13);
  REQUIRE(model->formulas().size() == 3);

  REQUIRE(model->transitions()[0].name == "t1");
  REQUIRE(model->places()[0].name == "c1");
  REQUIRE(model->places()[0].token == 2);

  const auto& root = model->formulas()[0];
  REQUIRE(root.root_index == 5);
  REQUIRE(root.root_node() != nullptr);
  REQUIRE(std::string(root.root_node()->operators) == "AG");

  const auto& second = model->formulas()[1];
  REQUIRE(second.node_at(2) != nullptr);
  REQUIRE(second.node_at(2)->time == 25);
  REQUIRE(std::string(second.node_at(2)->operators) == "AF");
}
