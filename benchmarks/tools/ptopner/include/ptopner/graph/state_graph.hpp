#pragma once

#include <vector>

#include "ptopner/core/marking_set.hpp"
#include "ptopner/model/ptopn_model.hpp"
#include "ptopner/model/types.hpp"

namespace ptopner {

class StateGraph {
 public:
  static StateGraph build(const PtopnModel& model, const RuntimeConfig& config = {});

  int state_count() const { return state_count_; }
  int marking_count() const { return marking_count_; }
  bool hit_marking_limit() const { return hit_marking_limit_; }

  const std::vector<Marking>& markings() const { return markings_; }
  const std::vector<MarkingEdges>& edges() const { return edges_; }

  MarkingSet all_states() const;

 private:
  std::vector<Marking> markings_;
  std::vector<MarkingEdges> edges_;
  int state_count_ = 0;
  int marking_count_ = 0;
  bool hit_marking_limit_ = false;
};

}  // namespace ptopner
