#pragma once

#include <array>
#include <string>
#include <vector>

#include "ptopner/core/config.hpp"
#include "ptopner/model/types.hpp"

namespace ptopner {

class PtopnModel {
 public:
  explicit PtopnModel(RuntimeConfig config = {});

  const RuntimeConfig& config() const { return config_; }

  const std::array<Transition, kDefaultMaxPlaces>& transitions() const {
    return transitions_;
  }
  int transition_count() const { return transition_count_; }

  const std::array<Place, kDefaultMaxPlaces>& places() const { return places_; }
  int place_count() const { return place_count_; }

  const std::vector<FormulaRoot>& formulas() const { return formulas_; }

  void set_transition(int index, Transition transition);
  void set_place(int index, Place place);
  void add_formula(FormulaRoot formula);
  void finalize_counts();

 private:
  RuntimeConfig config_;
  std::array<Transition, kDefaultMaxPlaces> transitions_{};
  int transition_count_ = 0;
  std::array<Place, kDefaultMaxPlaces> places_{};
  int place_count_ = 0;
  std::vector<FormulaRoot> formulas_;
};

}  // namespace ptopner
