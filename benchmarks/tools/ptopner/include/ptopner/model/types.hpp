#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>

#include "ptopner/core/config.hpp"

namespace ptopner {

struct Place {
  std::string name;
  short token = -1;
};

struct Transition {
  std::string name;
  std::array<short, kDefaultMaxPlaces> preset{};
  std::array<short, kDefaultMaxPlaces> postset{};
  int time = -1;
  float prior = -1.0F;
  bool is_suspend = false;
};

struct FormulaNode {
  char math[2] = {};
  int time = 0;
  char operators[8] = {};
  int former_index = 0;
  int latter_index = 0;
};

struct FormulaRoot {
  int root_index = 0;
  std::vector<FormulaNode> nodes;

  const FormulaNode* root_node() const;
  const FormulaNode* node_at(int index) const;
};

struct Marking {
  std::array<short, kDefaultMaxPlaces> place{};
  std::array<short, kDefaultMaxPlaces> place_token{};
  std::array<short, kDefaultMaxPlaces> enable_t{};
  std::array<int, kDefaultMaxPlaces> h{};
  std::array<int, kDefaultMaxPlaces> suspend_t{};
  std::array<int, kDefaultMaxPlaces> H{};
};

struct MarkingEdges {
  std::array<int, kDefaultMaxPlaces> next{};
  std::array<int, kDefaultMaxPlaces> time{};
};

void reset_marking(Marking& marking);

}  // namespace ptopner
