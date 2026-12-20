#pragma once

#include "ptopner/model/ptopn_model.hpp"
#include "ptopner/model/types.hpp"

namespace ptopner {

struct FireSelection {
  std::array<int, kDefaultMaxPlaces> fire_transitions{};
  int to_next_time = 0;
};

void enable_transitions(const PtopnModel& model, const short* places,
                        std::array<int, kDefaultMaxPlaces>& enabled_out);

FireSelection select_firing(const PtopnModel& model, const Marking& marking);

Marking fire_transition(const PtopnModel& model, const Marking& marking, int transition_index,
                        int& to_next_time_out);

bool markings_equal(const PtopnModel& model, const Marking& left, const Marking& right);

}  // namespace ptopner
