#ifndef ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H
#define ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H

#include <ankerl/unordered_dense.h>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "analysis/reachability/state_arena.h"
#include "analysis/reachability/state_class.h"

namespace state_class {

using SCVertex = size_t;

struct OutEdgeRecord {
  SCVertex target = 0;
  FiringEdge weight;
};

// 24-byte compact vertex header: references an interned DiscreteLayout and a
// contiguous raw DBM matrix slice in ZoneArena.
struct CompactVertex {
  size_t id = 0;
  uint32_t layout_id = 0;
  uint16_t clock_dim = 0;
  uint16_t has_frozen = 0;
  const int* zone_data = nullptr;
};

// Contiguous state-class reachability graph backed by DiscreteLayoutTable and
// ZoneArena. Avoids storing redundant markings/clock maps and 10 heap vectors
// per symbolic state class while reconstructing full StateClass values on demand.
class FlatSCGraph {
 public:
  SCVertex add_vertex(const StateClass& state);
  SCVertex add_compact_vertex(size_t id, uint32_t layout_id, const DBM& zone);
  void add_edge(SCVertex src, SCVertex tgt, const FiringEdge& weight);
  void clear();

  [[nodiscard]] size_t num_vertices() const noexcept {
    return vertices_.size();
  }

  [[nodiscard]] size_t num_edges() const noexcept {
    return edge_count_;
  }

  [[nodiscard]] const CompactVertex& compact_vertex(SCVertex v) const noexcept {
    return vertices_[v];
  }

  [[nodiscard]] uint32_t layout_id(SCVertex v) const noexcept {
    return vertices_[v].layout_id;
  }

  [[nodiscard]] const DiscreteLayout& discrete(SCVertex v) const noexcept {
    return layouts_.get(vertices_[v].layout_id);
  }

  [[nodiscard]] const int* zone_data(SCVertex v) const noexcept {
    return vertices_[v].zone_data;
  }

  [[nodiscard]] size_t zone_dim(SCVertex v) const noexcept {
    return vertices_[v].clock_dim;
  }

  [[nodiscard]] const std::vector<size_t>* frozen_clocks(SCVertex v) const noexcept;

  [[nodiscard]] StateClass vertex(SCVertex v) const;

  [[nodiscard]] const std::vector<OutEdgeRecord>& out_edges(SCVertex v) const noexcept {
    return out_edges_[v];
  }

  [[nodiscard]] DiscreteLayoutTable& layouts() noexcept {
    return layouts_;
  }

  [[nodiscard]] const DiscreteLayoutTable& layouts() const noexcept {
    return layouts_;
  }

  [[nodiscard]] const ZoneArena& zone_arena() const noexcept {
    return zone_arena_;
  }

 private:
  std::vector<CompactVertex> vertices_;
  std::vector<std::vector<OutEdgeRecord>> out_edges_;
  DiscreteLayoutTable layouts_;
  ZoneArena zone_arena_;
  ankerl::unordered_dense::map<SCVertex, std::vector<size_t>> frozen_clocks_by_vertex_;
  size_t edge_count_ = 0;
};

}  // namespace state_class

#endif  // ANALYSIS_REACHABILITY_FLAT_SC_GRAPH_H
