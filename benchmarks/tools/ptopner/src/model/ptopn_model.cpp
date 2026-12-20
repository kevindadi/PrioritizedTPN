#include "ptopner/model/ptopn_model.hpp"

#include <cstring>

namespace ptopner {

namespace {

void clear_transition_array(std::array<short, kDefaultMaxPlaces>& arr) {
  arr.fill(-1);
}

}  // namespace

const FormulaNode* FormulaRoot::root_node() const {
  return node_at(root_index);
}

const FormulaNode* FormulaRoot::node_at(int index) const {
  if (index <= 0 || static_cast<std::size_t>(index) >= nodes.size()) {
    return nullptr;
  }
  return &nodes[static_cast<std::size_t>(index)];
}

PtopnModel::PtopnModel(RuntimeConfig config) : config_(config) {
  for (auto& transition : transitions_) {
    transition.name.clear();
    clear_transition_array(transition.preset);
    clear_transition_array(transition.postset);
  }
  for (auto& place : places_) {
    place.name.clear();
    place.token = -1;
  }
}

void PtopnModel::set_transition(int index, Transition transition) {
  if (index < 0 || index >= config_.max_places) {
    return;
  }
  transitions_[static_cast<std::size_t>(index)] = std::move(transition);
  if (index >= transition_count_) {
    transition_count_ = index + 1;
  }
}

void PtopnModel::set_place(int index, Place place) {
  if (index < 0 || index >= config_.max_places) {
    return;
  }
  places_[static_cast<std::size_t>(index)] = std::move(place);
}

void PtopnModel::add_formula(FormulaRoot formula) {
  formulas_.push_back(std::move(formula));
}

void PtopnModel::finalize_counts() {
  transition_count_ = 0;
  for (int i = 0; i < config_.max_places; ++i) {
    if (!transitions_[static_cast<std::size_t>(i)].name.empty()) {
      transition_count_ = i + 1;
    }
  }
  place_count_ = 0;
  for (int i = 0; i < config_.max_places; ++i) {
    if (!places_[static_cast<std::size_t>(i)].name.empty()) {
      place_count_++;
    }
  }
}

void reset_marking(Marking& marking) {
  marking.place.fill(-1);
  marking.place_token.fill(-1);
  marking.enable_t.fill(-1);
  marking.h.fill(-1);
  marking.suspend_t.fill(-1);
  marking.H.fill(-1);
}

}  // namespace ptopner
