#pragma once

namespace ptopner {

constexpr int kDefaultMaxMarkings = 1'130'000;
constexpr int kDefaultMaxTime = 70'010;
constexpr int kDefaultMaxPlaces = 30;
constexpr int kDefaultMaxFormulas = 100;
constexpr int kDefaultMaxTctlFormulas = 3;
constexpr int kDefaultHashSize = 401;

struct RuntimeConfig {
  int max_markings = kDefaultMaxMarkings;
  int max_time = kDefaultMaxTime;
  int max_places = kDefaultMaxPlaces;
  int max_formulas = kDefaultMaxFormulas;
  int max_tctl_formulas = kDefaultMaxTctlFormulas;
  int hash_size = kDefaultHashSize;
};

}  // namespace ptopner
