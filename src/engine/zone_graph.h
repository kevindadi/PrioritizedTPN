// ============================================================================
// Module: engine/zone_graph.h
// Role:   Compact symbolic State-Class Graph (SCG) storing deduplicated
//         `DiscreteLayout`s, canonical DBM matrices in a bump-allocated
//         `ZoneArena`, frozen-stopwatch index lists, and `FiringEdge` adjacency.
// Invariants:
//   - Every non-empty DBM matrix stored in `zone_arena_` is minimized
//     (canonical), so `ZoneGraph::vertex(v)` safely reconstructs `DBM::from_raw`
//     with `canonical = true`.
//   - `frozen_clocks_by_vertex_` records exact sorted frozen clock indices for
//     every vertex whose zone has frozen stopwatches (`has_frozen == 1`).
// ============================================================================

#ifndef PTPN_ENGINE_ZONE_GRAPH_H
#define PTPN_ENGINE_ZONE_GRAPH_H

#include <ankerl/unordered_dense.h>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "engine/arena.h"
#include "engine/state_class.h"

namespace ptpn::engine
{

using SCVertex = std::size_t;

struct OutEdgeRecord
{
    SCVertex target = 0;
    FiringEdge weight;
};

struct CompactVertex
{
    std::size_t id = 0;
    std::uint32_t layout_id = 0;
    std::uint16_t clock_dim = 0;
    std::uint16_t has_frozen = 0;
    const int *zone_data = nullptr;
};

/// Compact symbolic State-Class Graph (SCG) storing deduplicated DiscreteLayouts
/// and slab-allocated DBM matrices alongside transition FiringEdges.
class ZoneGraph
{
  public:
    /// Interns `state`'s discrete layout and appends a vertex (canonicalizing
    /// `state.zone` first if needed).
    SCVertex add_vertex(const StateClass &state);
    /// Appends a vertex referencing pre-interned `layout_id`; minimizes a copy
    /// of `zone` whenever `!zone.is_canonical()` to preserve canonical storage.
    SCVertex add_compact_vertex(std::size_t id, std::uint32_t layout_id, const DBM &zone);
    void add_edge(SCVertex src, SCVertex tgt, const FiringEdge &weight);
    void clear();

    [[nodiscard]] std::size_t num_vertices() const noexcept
    {
        return vertices_.size();
    }

    [[nodiscard]] std::size_t num_edges() const noexcept
    {
        return edge_count_;
    }

    [[nodiscard]] const CompactVertex &compact_vertex(SCVertex v) const noexcept
    {
        return vertices_[v];
    }

    [[nodiscard]] std::uint32_t layout_id(SCVertex v) const noexcept
    {
        return vertices_[v].layout_id;
    }

    [[nodiscard]] const DiscreteLayout &discrete(SCVertex v) const noexcept
    {
        return layouts_.get(vertices_[v].layout_id);
    }

    [[nodiscard]] const int *zone_data(SCVertex v) const noexcept
    {
        return vertices_[v].zone_data;
    }

    [[nodiscard]] std::size_t zone_dim(SCVertex v) const noexcept
    {
        return vertices_[v].clock_dim;
    }

    [[nodiscard]] const std::vector<std::size_t> *frozen_clocks(SCVertex v) const noexcept;
    [[nodiscard]] StateClass vertex(SCVertex v) const;

    [[nodiscard]] const std::vector<OutEdgeRecord> &out_edges(SCVertex v) const noexcept
    {
        return out_edges_[v];
    }

    [[nodiscard]] DiscreteLayoutTable &layouts() noexcept
    {
        return layouts_;
    }

    [[nodiscard]] const DiscreteLayoutTable &layouts() const noexcept
    {
        return layouts_;
    }

    [[nodiscard]] const ZoneArena &zone_arena() const noexcept
    {
        return zone_arena_;
    }

    [[nodiscard]] std::size_t memory_bytes() const noexcept;

  private:
    std::vector<CompactVertex> vertices_;
    std::vector<std::vector<OutEdgeRecord>> out_edges_;
    DiscreteLayoutTable layouts_;
    ZoneArena zone_arena_;
    ankerl::unordered_dense::map<SCVertex, std::vector<std::size_t>> frozen_clocks_by_vertex_;
    std::size_t edge_count_ = 0;
};

} // namespace ptpn::engine

#endif // PTPN_ENGINE_ZONE_GRAPH_H
