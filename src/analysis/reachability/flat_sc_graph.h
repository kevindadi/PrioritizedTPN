#ifndef ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H
#define ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H

#include <cstddef>
#include <deque>
#include <utility>
#include <vector>

#include "analysis/reachability/state_class.h"

namespace state_class {

using SCVertex = size_t;

struct OutEdgeRecord {
  SCVertex target = 0;
  FiringEdge weight;
};

// Lightweight contiguous state-class reachability graph replacing
// boost::adjacency_list. Uses std::deque for pointer-stable vertex storage and
// per-vertex flat vectors for outgoing transition records.
class FlatSCGraph {
 public:
  SCVertex add_vertex(StateClass state) {
    const SCVertex v = vertices_.size();
    vertices_.push_back(std::move(state));
    out_edges_.emplace_back();
    return v;
  }

  void add_edge(SCVertex src, SCVertex tgt, const FiringEdge& weight) {
    out_edges_[src].push_back(OutEdgeRecord{tgt, weight});
    ++edge_count_;
  }

  void clear() {
    vertices_.clear();
    out_edges_.clear();
    edge_count_ = 0;
  }

  [[nodiscard]] size_t num_vertices() const noexcept {
    return vertices_.size();
  }

  [[nodiscard]] size_t num_edges() const noexcept {
    return edge_count_;
  }

  [[nodiscard]] const StateClass& vertex(SCVertex v) const {
    return vertices_[v];
  }

  [[nodiscard]] StateClass& vertex_mut(SCVertex v) {
    return vertices_[v];
  }

  [[nodiscard]] const std::vector<OutEdgeRecord>& out_edges(SCVertex v) const {
    return out_edges_[v];
  }

 private:
  std::deque<StateClass> vertices_;
  std::vector<std::vector<OutEdgeRecord>> out_edges_;
  size_t edge_count_ = 0;
};

}  // namespace state_class

#endif  // ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H
