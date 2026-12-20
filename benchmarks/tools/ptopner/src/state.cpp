#include "ptopner/state.hpp"

#include <cstring>

namespace ptopner {

place p[kPtNum];
transition t[kPtNum];
marking markings[kMaxMarkings];
marking_relation one_marking[kMaxMarkings];
formula* phi[kMaxFormulas];
formula* phi2[kMaxFormulas];
formula* phi3[kMaxFormulas];
formula* TCTL[kMaxTctlFormulas];
int min_TCTL_time[kMaxMarkings];
int max_TCTL_time[kMaxMarkings];
int initial_TCTL_time[kMaxMarkings];
marking initial_marking;
marking firing_scratch;
int to_next_time;
int enable_transition[kPtNum];
int fire_t[kPtNum];
int fire_T[kPtNum];
hfl::hash* hash_buckets[kHashSize];

void reset_model_state() {
  for (int i = 0; i < kPtNum; i++) {
    p[i].name[0] = '\0';
    p[i].token = -1;
    t[i].name[0] = '\0';
    for (int j = 0; j < kPtNum; j++) {
      t[i].preset[j] = -1;
      t[i].postset[j] = -1;
    }
    t[i].time = -1;
    t[i].prior = -1;
    t[i].is_suspend = 0;
  }
  for (int i = 0; i < kPtNum; i++) {
    initial_marking.place[i] = -1;
    initial_marking.place_token[i] = -1;
    initial_marking.enable_t[i] = -1;
    initial_marking.h[i] = -1;
    initial_marking.suspend_t[i] = -1;
    initial_marking.H[i] = -1;
    firing_scratch = initial_marking;
  }
  for (int i = 0; i < kMaxMarkings; i++) {
    markings[i].place[0] = initial_TCTL_time[i] = -1;
  }
  for (int i = 0; i < kMaxMarkings; i++) {
    for (int j = 0; j < kPtNum; j++) {
      one_marking[i].next[j] = -1;
      one_marking[i].time[j] = -1;
    }
  }
  for (int i = 0; i < kMaxFormulas; i++) {
    phi[i] = phi2[i] = phi3[i] = nullptr;
  }
  for (int i = 0; i < kMaxTctlFormulas; i++) {
    TCTL[i] = nullptr;
  }
  for (int i = 0; i < kHashSize; i++) {
    hash_buckets[i] = nullptr;
  }
}

}  // namespace ptopner
