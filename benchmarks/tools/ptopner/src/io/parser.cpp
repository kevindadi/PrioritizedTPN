#include "ptopner/io/parser.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace ptopner {

namespace {

void read_preset_or_postset(std::ifstream& input, std::array<short, kDefaultMaxPlaces>& set,
                            char first_char) {
  char delimiter = first_char;
  if (delimiter == '.') {
    return;
  }
  input.seekg(-1, std::ios::cur);
  for (int j = 0; j < kDefaultMaxPlaces && delimiter != '.'; j++) {
    input >> set[static_cast<std::size_t>(j)];
    input >> delimiter;
  }
}

bool read_formula_block(std::ifstream& input, FormulaRoot& root, char& terminator) {
  char token[20] = {};
  bool found_formula_block = false;
  while (input >> token) {
    if (std::strcmp(token, "latter_formula") == 0) {
      found_formula_block = true;
      break;
    }
  }
  if (!found_formula_block) {
    terminator = '\0';
    return false;
  }

  while (true) {
    char marker = '\0';
    input >> marker;
    if (!input) {
      terminator = '\0';
      break;
    }
    if (marker == '#' || marker == '@') {
      terminator = marker;
      break;
    }
    input.seekg(-1, std::ios::cur);

    int index = 0;
    input >> index;
    if (static_cast<std::size_t>(index) >= root.nodes.size()) {
      root.nodes.resize(static_cast<std::size_t>(index) + 1);
    }

        FormulaNode node;
        std::string math_token;
        std::string operator_token;
        input >> math_token;
        input >> node.time;
        input >> operator_token;
        // Legacy formula::math[2] stores one- or two-character relation ops (e.g. "<=").
        std::memset(node.math, 0, sizeof(node.math));
        const std::size_t math_len = std::min(math_token.size(), sizeof(node.math));
        for (std::size_t i = 0; i < math_len; ++i) {
          node.math[i] = math_token[i];
        }
        std::strncpy(node.operators, operator_token.c_str(), sizeof(node.operators) - 1);
        node.operators[sizeof(node.operators) - 1] = '\0';
    input >> node.former_index;
    input >> node.latter_index;
    root.nodes[static_cast<std::size_t>(index)] = node;
    root.root_index = index;
  }

  return root.root_index > 0 && root.root_node() != nullptr;
}

}  // namespace

std::optional<PtopnModel> parse_ppn_file(const std::string& path,
                                         const RuntimeConfig& config) {
  std::ifstream input(path);
  if (!input) {
    return std::nullopt;
  }

  PtopnModel model(config);

  char token[20] = {};
  while (std::strcmp(token, "is_suspend") != 0) {
    input >> token;
    if (!input) {
      return std::nullopt;
    }
  }

  for (int i = 0; i < config.max_places; i++) {
    char marker = '\0';
    input >> marker;
    if (!input || marker == '@') {
      break;
    }
    input.seekg(-1, std::ios::cur);

        Transition transition;
        transition.preset.fill(-1);
        transition.postset.fill(-1);
        input >> transition.name;

    char delimiter = '\0';
    input >> delimiter;
    read_preset_or_postset(input, transition.preset, delimiter);

    input >> delimiter;
    read_preset_or_postset(input, transition.postset, delimiter);

    input >> transition.time;
    input >> transition.prior;
    input >> transition.is_suspend;
    model.set_transition(i, std::move(transition));
  }

  token[0] = '\0';
  while (std::strcmp(token, "tokens") != 0) {
    input >> token;
    if (!input) {
      return std::nullopt;
    }
  }

  for (int i = 0; i < config.max_places; i++) {
    char marker = '\0';
    input >> marker;
    if (!input || marker == '@') {
      break;
    }
    input.seekg(-1, std::ios::cur);

    int place_index = 0;
    input >> place_index;

    Place place;
    input >> place.name;
    input >> place.token;
    model.set_place(place_index, std::move(place));
  }

  char terminator = '\0';
  FormulaRoot first;
  if (read_formula_block(input, first, terminator)) {
    model.add_formula(std::move(first));
  }
  if (terminator == '#') {
    FormulaRoot second;
    if (read_formula_block(input, second, terminator)) {
      model.add_formula(std::move(second));
    }
  }
  if (terminator == '#') {
    FormulaRoot third;
    if (read_formula_block(input, third, terminator)) {
      model.add_formula(std::move(third));
    }
  }

  model.finalize_counts();
  return model;
}

}  // namespace ptopner
