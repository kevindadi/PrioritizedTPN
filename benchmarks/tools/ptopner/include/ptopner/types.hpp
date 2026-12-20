#pragma once

#include "ptopner/config.hpp"

namespace ptopner {

struct place {
  char name[5];
  short int token;
};

struct transition {
  char name[5];
  short int preset[kPtNum];
  short int postset[kPtNum];
  int time;
  float prior;
  bool is_suspend;
};

struct marking {
  short int place[kPtNum];
  short int place_token[kPtNum];
  short int enable_t[kPtNum];
  int h[kPtNum];
  int suspend_t[kPtNum];
  int H[kPtNum];
};

struct marking_to_marking {
  int marking_num;
  marking_to_marking* next;
};

struct marking_relation {
  int next[kPtNum];
  int time[kPtNum];
};

struct formula {
  char math[2];
  int time;
  char operators[8];
  formula* former;
  formula* latter;
};

namespace hfl {
struct hash {
  int number;
  hash* next;
};
}  // namespace hfl

}  // namespace ptopner
