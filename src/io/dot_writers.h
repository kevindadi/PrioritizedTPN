#ifndef PTPN_IO_DOT_WRITERS_H
#define PTPN_IO_DOT_WRITERS_H

#include <span>
#include <string>

#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::io {

[[nodiscard]] std::string format_ptpn_dot(const petri::Net& net,
                                          const lower::LoweringTrace* trace = nullptr);
bool write_ptpn_dot(const petri::Net& net, const std::string& path,
                    const lower::LoweringTrace* trace = nullptr);

[[nodiscard]] std::string format_scg_marking(const petri::Net& net,
                                             std::span<const int> marking);
[[nodiscard]] std::string format_scg_state_dump(const engine::StateClass& state,
                                                const petri::Net& net);
[[nodiscard]] std::string format_scg_dot(const engine::ZoneGraph& graph, const petri::Net& net);
bool write_scg_dot(const engine::ZoneGraph& graph, const petri::Net& net,
                   const std::string& path);

}  // namespace ptpn::io

#endif  // PTPN_IO_DOT_WRITERS_H
