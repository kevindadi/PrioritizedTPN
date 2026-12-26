// ============================================================================
// Module: engine/zone_graph.cpp
// Role:   Implementation of compact `ZoneGraph` vertex/edge storage and
//         `StateClass` reconstruction with canonical-DBM invariant enforcement.
// ============================================================================

#include "engine/zone_graph.h"

namespace ptpn::engine
{

SCVertex ZoneGraph::add_vertex(const StateClass &state)
{
    const std::uint32_t lid = layouts_.intern(state);
    return add_compact_vertex(state.id, lid, state.zone);
}

SCVertex ZoneGraph::add_compact_vertex(std::size_t id, std::uint32_t layout_id, const DBM &zone)
{
    // Preserve `vertex()`'s `canonical = true` invariant even if an external
    // caller inserts a non-canonical DBM directly into `ZoneGraph`.
    const DBM *stored = &zone;
    DBM minimized_copy;
    if (zone.size() > 0 && !zone.is_canonical())
    {
        minimized_copy = zone;
        minimized_copy.minimize();
        stored = &minimized_copy;
    }

    const SCVertex v = vertices_.size();
    const std::size_t dim = stored->size();
    const int *zone_ptr = dim > 0 ? zone_arena_.allocate_copy(stored->raw_matrix().data(), dim * dim) : nullptr;
    const bool frozen = !stored->frozen_clocks().empty();
    vertices_.push_back(CompactVertex{id, layout_id, static_cast<std::uint16_t>(dim),
                                      static_cast<std::uint16_t>(frozen ? 1 : 0), zone_ptr});
    if (frozen)
    {
        frozen_clocks_by_vertex_.emplace(v, stored->frozen_clocks());
    }
    out_edges_.emplace_back();
    return v;
}

void ZoneGraph::add_edge(SCVertex src, SCVertex tgt, const FiringEdge &weight)
{
    out_edges_[src].push_back(OutEdgeRecord{tgt, weight});
    ++edge_count_;
}

void ZoneGraph::clear()
{
    vertices_.clear();
    out_edges_.clear();
    layouts_.clear();
    zone_arena_.clear();
    frozen_clocks_by_vertex_.clear();
    edge_count_ = 0;
}

const std::vector<std::size_t> *ZoneGraph::frozen_clocks(SCVertex v) const noexcept
{
    if (vertices_[v].has_frozen == 0)
    {
        return nullptr;
    }
    const auto it = frozen_clocks_by_vertex_.find(v);
    return it != frozen_clocks_by_vertex_.end() ? &it->second : nullptr;
}

StateClass ZoneGraph::vertex(SCVertex v) const
{
    const CompactVertex &cv = vertices_[v];
    const DiscreteLayout &layout = layouts_.get(cv.layout_id);
    StateClass s;
    s.id = cv.id;
    s.marking = layout.marking;
    s.struct_enabled = layout.struct_enabled;
    s.priority_enabled = layout.priority_enabled;
    s.suspended = layout.suspended;
    s.recovery_pending = layout.recovery_pending;
    s.interrupted_running = layout.interrupted_running;
    s.observer_phase = layout.observer_phase;
    s.clock_vars = layout.clock_vars;
    s.exec_clock_of_transition = layout.exec_clock_of_transition;
    s.susp_clock_of_transition = layout.susp_clock_of_transition;
    s.release_clock_of_task = layout.release_clock_of_task;
    s.laxity_clock_of_task = layout.laxity_clock_of_task;

    if (const auto *frozen = frozen_clocks(v); frozen != nullptr)
    {
        s.zone = DBM::from_raw(cv.clock_dim, cv.zone_data, *frozen, /*canonical=*/true);
    }
    else
    {
        s.zone = DBM::from_raw(cv.clock_dim, cv.zone_data, {}, /*canonical=*/true);
    }
    return s;
}

std::size_t ZoneGraph::memory_bytes() const noexcept
{
    std::size_t bytes = vertices_.capacity() * sizeof(CompactVertex) +
                        out_edges_.capacity() * sizeof(std::vector<OutEdgeRecord>) +
                        edge_count_ * sizeof(OutEdgeRecord) + layouts_.memory_bytes() + zone_arena_.memory_bytes();
    for (const auto &[v, vec] : frozen_clocks_by_vertex_)
    {
        (void)v;
        bytes += sizeof(SCVertex) + sizeof(vec) + vec.capacity() * sizeof(std::size_t);
    }
    return bytes;
}

} // namespace ptpn::engine
