#include "ptopner/net/net_ops.hpp"

#include <algorithm>
#include <cstring>

namespace ptopner {

namespace {

int min_delay(const std::array<int, kDefaultMaxPlaces>& delays) {
  int min_value = kDefaultMaxTime;
  for (int i = 0; delays[static_cast<std::size_t>(i)] != -1 && i < kDefaultMaxPlaces; i++) {
    if (delays[static_cast<std::size_t>(i)] < min_value) {
      min_value = delays[static_cast<std::size_t>(i)];
    }
  }
  if (min_value == kDefaultMaxTime) {
    return -1;
  }
  return min_value;
}

float max_priority(const PtopnModel& model, const std::array<int, kDefaultMaxPlaces>& transitions) {
  float max_value = 0;
  for (int i = 0; transitions[static_cast<std::size_t>(i)] != -1 && i < kDefaultMaxPlaces; i++) {
    const auto& transition = model.transitions()[static_cast<std::size_t>(transitions[i])];
    if (transition.prior > max_value) {
      max_value = transition.prior;
    }
  }
  return max_value;
}

}  // namespace

void enable_transitions(const PtopnModel& model, const short* places,
                        std::array<int, kDefaultMaxPlaces>& enabled_out) {
  enabled_out.fill(-1);
  int enabled_count = 0;

  for (int i = 0; i < model.transition_count(); i++) {
    const auto& transition = model.transitions()[static_cast<std::size_t>(i)];
    if (transition.name.empty()) {
      break;
    }

    int j = 0;
    for (; j < kDefaultMaxPlaces && transition.preset[static_cast<std::size_t>(j)] != -1; j++) {
      int k = 0;
      for (; k < kDefaultMaxPlaces && places[k] != -1 &&
             places[k] != transition.preset[static_cast<std::size_t>(j)];
           k++) {
      }
      if (places[k] == -1) {
        break;
      }
    }

    if (transition.preset[static_cast<std::size_t>(j)] == -1) {
      enabled_out[static_cast<std::size_t>(enabled_count++)] = i;
    }
  }
}

FireSelection select_firing(const PtopnModel& model, const Marking& marking) {
  FireSelection result{};
  result.fire_transitions.fill(-1);

  std::array<int, kDefaultMaxPlaces> fire_t{};
  fire_t.fill(-1);

  const int min_time = min_delay(marking.h);
  if (min_time == -1) {
    return result;
  }

  int count = 0;
  for (int i = 0; marking.enable_t[static_cast<std::size_t>(i)] != -1 && i < kDefaultMaxPlaces; i++) {
    if (marking.h[static_cast<std::size_t>(i)] == min_time) {
      fire_t[static_cast<std::size_t>(count++)] = marking.enable_t[static_cast<std::size_t>(i)];
    }
  }

  const float highest_priority = max_priority(model, fire_t);
  count = 0;
  for (int i = 0; fire_t[static_cast<std::size_t>(i)] != -1 && i < kDefaultMaxPlaces; i++) {
    const auto& transition =
        model.transitions()[static_cast<std::size_t>(fire_t[static_cast<std::size_t>(i)])];
    if (transition.prior == highest_priority) {
      result.fire_transitions[static_cast<std::size_t>(count++)] = fire_t[static_cast<std::size_t>(i)];
    }
  }

  return result;
}

Marking fire_transition(const PtopnModel& model, const Marking& marking, int transition_index,
                        int& to_next_time_out) {
  Marking scratch;
  reset_marking(scratch);

  const auto& transition = model.transitions()[static_cast<std::size_t>(transition_index)];

  int m = 0;
  for (int i = 0; i < kDefaultMaxPlaces && marking.place[static_cast<std::size_t>(i)] != -1; i++) {
    int j = 0;
    for (; j < kDefaultMaxPlaces && transition.preset[static_cast<std::size_t>(j)] != -1 &&
           transition.preset[static_cast<std::size_t>(j)] != marking.place[static_cast<std::size_t>(i)];
         j++) {
    }
    int k = 0;
    for (; k < kDefaultMaxPlaces && transition.postset[static_cast<std::size_t>(k)] != -1 &&
           transition.postset[static_cast<std::size_t>(k)] != marking.place[static_cast<std::size_t>(i)];
         k++) {
    }

    if (transition.preset[static_cast<std::size_t>(j)] == -1 &&
        transition.postset[static_cast<std::size_t>(k)] == -1) {
      scratch.place[static_cast<std::size_t>(m)] = marking.place[static_cast<std::size_t>(i)];
      scratch.place_token[static_cast<std::size_t>(m)] = marking.place_token[static_cast<std::size_t>(i)];
      m++;
    }
    if (transition.preset[static_cast<std::size_t>(j)] != -1 &&
        transition.postset[static_cast<std::size_t>(k)] != -1) {
      scratch.place[static_cast<std::size_t>(m)] = marking.place[static_cast<std::size_t>(i)];
      scratch.place_token[static_cast<std::size_t>(m)] = marking.place_token[static_cast<std::size_t>(i)];
      m++;
    }
    if (transition.preset[static_cast<std::size_t>(j)] != -1 &&
        transition.postset[static_cast<std::size_t>(k)] == -1) {
      if (marking.place_token[static_cast<std::size_t>(i)] > 1) {
        scratch.place[static_cast<std::size_t>(m)] = marking.place[static_cast<std::size_t>(i)];
        scratch.place_token[static_cast<std::size_t>(m)] =
            static_cast<short>(marking.place_token[static_cast<std::size_t>(i)] - 1);
        m++;
      }
    }
    if (transition.preset[static_cast<std::size_t>(j)] == -1 &&
        transition.postset[static_cast<std::size_t>(k)] != -1) {
      scratch.place[static_cast<std::size_t>(m)] = marking.place[static_cast<std::size_t>(i)];
      scratch.place_token[static_cast<std::size_t>(m)] =
          static_cast<short>(marking.place_token[static_cast<std::size_t>(i)] + 1);
      m++;
    }
  }

  for (int i = 0; i < kDefaultMaxPlaces && transition.postset[static_cast<std::size_t>(i)] != -1; i++) {
    int j = 0;
    for (; j < kDefaultMaxPlaces && marking.place[static_cast<std::size_t>(j)] != -1 &&
           marking.place[static_cast<std::size_t>(j)] != transition.postset[static_cast<std::size_t>(i)];
         j++) {
    }
    if (marking.place[static_cast<std::size_t>(j)] == -1) {
      scratch.place[static_cast<std::size_t>(m)] = transition.postset[static_cast<std::size_t>(i)];
      scratch.place_token[static_cast<std::size_t>(m)] = 1;
      m++;
    }
  }

  int fired_index = 0;
  for (; fired_index < kDefaultMaxPlaces &&
         marking.enable_t[static_cast<std::size_t>(fired_index)] != -1;
       fired_index++) {
    if (marking.enable_t[static_cast<std::size_t>(fired_index)] == transition_index) {
      break;
    }
  }
  to_next_time_out = marking.h[static_cast<std::size_t>(fired_index)];

  std::array<int, kDefaultMaxPlaces> enabled{};
  enable_transitions(model, scratch.place.data(), enabled);
  for (int i = 0; enabled[static_cast<std::size_t>(i)] != -1; i++) {
    const int enabled_index = enabled[static_cast<std::size_t>(i)];
    scratch.enable_t[static_cast<std::size_t>(i)] = static_cast<short>(enabled_index);
    int j = 0;
    for (; j < kDefaultMaxPlaces && marking.enable_t[static_cast<std::size_t>(j)] != -1 &&
           marking.enable_t[static_cast<std::size_t>(j)] != enabled_index;
         j++) {
    }
    if (marking.enable_t[static_cast<std::size_t>(j)] != -1) {
      if (j != fired_index) {
        scratch.h[static_cast<std::size_t>(i)] =
            marking.h[static_cast<std::size_t>(j)] - to_next_time_out;
      } else {
        scratch.h[static_cast<std::size_t>(i)] =
            model.transitions()[static_cast<std::size_t>(enabled_index)].time;
      }
    } else {
      const auto& enabled_transition =
          model.transitions()[static_cast<std::size_t>(enabled_index)];
      if (enabled_transition.is_suspend) {
        int k = 0;
        for (; k < kDefaultMaxPlaces && marking.suspend_t[static_cast<std::size_t>(k)] != -1 &&
               marking.suspend_t[static_cast<std::size_t>(k)] != enabled_index;
             k++) {
        }
        if (marking.suspend_t[static_cast<std::size_t>(k)] != -1) {
          scratch.h[static_cast<std::size_t>(i)] = marking.H[static_cast<std::size_t>(k)];
        } else {
          scratch.h[static_cast<std::size_t>(i)] = enabled_transition.time;
        }
      } else {
        scratch.h[static_cast<std::size_t>(i)] = enabled_transition.time;
      }
    }
  }

  int suspend_count = 0;
  for (int i = 0; i < model.transition_count(); i++) {
    const auto& candidate = model.transitions()[static_cast<std::size_t>(i)];
    if (!candidate.is_suspend || i == transition_index) {
      continue;
    }
    int j = 0;
    for (; j < kDefaultMaxPlaces && scratch.enable_t[static_cast<std::size_t>(j)] != -1 &&
           scratch.enable_t[static_cast<std::size_t>(j)] != i;
         j++) {
    }
    if (scratch.enable_t[static_cast<std::size_t>(j)] != -1) {
      continue;
    }
    j = 0;
    for (; j < kDefaultMaxPlaces && marking.suspend_t[static_cast<std::size_t>(j)] != -1 &&
           marking.suspend_t[static_cast<std::size_t>(j)] != i;
         j++) {
    }
    if (marking.suspend_t[static_cast<std::size_t>(j)] != -1) {
      scratch.suspend_t[static_cast<std::size_t>(suspend_count)] = i;
      scratch.H[static_cast<std::size_t>(suspend_count)] = marking.H[static_cast<std::size_t>(j)];
      suspend_count++;
      continue;
    }
    j = 0;
    for (; j < kDefaultMaxPlaces && marking.enable_t[static_cast<std::size_t>(j)] != -1 &&
           marking.enable_t[static_cast<std::size_t>(j)] != i;
         j++) {
    }
    if (marking.enable_t[static_cast<std::size_t>(j)] != -1) {
      scratch.suspend_t[static_cast<std::size_t>(suspend_count)] = i;
      scratch.H[static_cast<std::size_t>(suspend_count)] =
          marking.h[static_cast<std::size_t>(j)] - to_next_time_out;
      suspend_count++;
    }
  }

  return scratch;
}

bool markings_equal(const PtopnModel& /*model*/, const Marking& left, const Marking& right) {
  int i = 0;
  for (; i < kDefaultMaxPlaces && left.place[static_cast<std::size_t>(i)] != -1; i++) {
    int j = 0;
    for (; j < kDefaultMaxPlaces && right.place[static_cast<std::size_t>(j)] != -1 &&
           right.place[static_cast<std::size_t>(j)] != left.place[static_cast<std::size_t>(i)];
         j++) {
    }
    if (right.place[static_cast<std::size_t>(j)] == -1) {
      break;
    }
    if (left.place_token[static_cast<std::size_t>(i)] !=
        right.place_token[static_cast<std::size_t>(j)]) {
      break;
    }
  }
  if (left.place[static_cast<std::size_t>(i)] != -1) {
    return false;
  }

  for (i = 0; i < kDefaultMaxPlaces && right.place[static_cast<std::size_t>(i)] != -1; i++) {
    int j = 0;
    for (; j < kDefaultMaxPlaces && left.place[static_cast<std::size_t>(j)] != -1 &&
           left.place[static_cast<std::size_t>(j)] != right.place[static_cast<std::size_t>(i)];
         j++) {
    }
    if (left.place[static_cast<std::size_t>(j)] == -1) {
      break;
    }
    if (right.place_token[static_cast<std::size_t>(i)] !=
        left.place_token[static_cast<std::size_t>(j)]) {
      break;
    }
  }
  if (right.place[static_cast<std::size_t>(i)] != -1) {
    return false;
  }

  for (i = 0; i < kDefaultMaxPlaces && left.enable_t[static_cast<std::size_t>(i)] != -1 &&
              left.h[static_cast<std::size_t>(i)] == right.h[static_cast<std::size_t>(i)];
       i++) {
  }
  if (left.enable_t[static_cast<std::size_t>(i)] != -1) {
    return false;
  }

  for (i = 0; i < kDefaultMaxPlaces && left.suspend_t[static_cast<std::size_t>(i)] != -1 &&
              left.H[static_cast<std::size_t>(i)] == right.H[static_cast<std::size_t>(i)];
       i++) {
  }
  if (left.suspend_t[static_cast<std::size_t>(i)] != -1) {
    return false;
  }

  return true;
}

}  // namespace ptopner
