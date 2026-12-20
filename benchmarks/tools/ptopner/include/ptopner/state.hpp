#pragma once

// Global runtime for TCTL Sat(); populated via prepare_tctl_runtime().

#include "ptopner/types.hpp"

namespace ptopner {

extern place p[kPtNum];
extern transition t[kPtNum];
extern marking markings[kMaxMarkings];
extern marking_relation one_marking[kMaxMarkings];
extern formula* phi[kMaxFormulas];
extern formula* phi2[kMaxFormulas];
extern formula* phi3[kMaxFormulas];
extern formula* TCTL[kMaxTctlFormulas];
extern int min_TCTL_time[kMaxMarkings];
extern int max_TCTL_time[kMaxMarkings];
extern int initial_TCTL_time[kMaxMarkings];
extern marking initial_marking;
extern marking firing_scratch;
extern int to_next_time;
extern int enable_transition[kPtNum];
extern int fire_t[kPtNum];
extern int fire_T[kPtNum];
extern hfl::hash* hash_buckets[kHashSize];

void reset_model_state();

}  // namespace ptopner
