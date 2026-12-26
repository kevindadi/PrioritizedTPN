// ============================================================================
// Module: io/dot_writers.cpp
// Role:   Graphviz DOT and debug dump formatters for lowered P-TPN nets and
//         symbolic State-Class Graphs (ZoneGraph / StateClass).
// Invariants:
//   - P-TPN DOT nodes use disjoint index IDs (`p_<idx>`, `t_<idx>`) with
//     human-readable names in `[label="..."]` so equally named places and
//     transitions never collide, while retaining `shape="circle"`/`shape="box"`
//     and `->` syntax expected by benchmark counters.
//   - SCG DBM zone rendering handles unbounded negative `ClockKind::Laxity`
//     lower bounds as `-∞` (without clamping to `0`), bounds-checks every loop
//     against `min(zone.size(), clock_vars.size())`, and computes implied
//     difference bounds in 64-bit signed arithmetic to prevent overflow.
//   - SCG edge labels assemble real `'\n'` line breaks prior to
//     `escape_dot_string`, avoiding double-escaped literal `\\n` output.
// ============================================================================

#include "io/dot_writers.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_set>

#include "common/ids.h"
#include "common/platform.h"
#include "model/tdg/policy.h"

namespace ptpn::io
{

namespace
{

enum class PlaceKind
{
    Normal,
    CpuResource,
    LockResource
};

std::string escape_dot_string(const std::string &value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (char ch : value)
    {
        switch (ch)
        {
        case '\\':
            escaped += "\\\\";
            break;
        case '"':
            escaped += "\\\"";
            break;
        case '\n':
            escaped += "\\n";
            break;
        default:
            escaped += ch;
            break;
        }
    }
    return escaped;
}

std::string quote_dot_string(const std::string &value)
{
    return "\"" + escape_dot_string(value) + "\"";
}

std::string format_int_or_infinity(int value)
{
    return value == kInfTime ? "∞" : std::to_string(value);
}

bool is_immediate(const petri::Transition &t)
{
    return t.time_interval.earliest == 0 && t.time_interval.latest == 0;
}

bool should_show_scheduling_meta(const petri::Transition &t)
{
    if (t.priority == 0 && t.core == kControlCore)
    {
        return false;
    }
    return t.core >= 0;
}

std::string format_place_label(const petri::Place &place, int initial_tokens, PlaceKind kind)
{
    std::string label = place.name;
    if (kind != PlaceKind::Normal || initial_tokens > 0 || place.capacity != 1)
    {
        label += "\nM=" + std::to_string(initial_tokens) + ", C=" + format_int_or_infinity(place.capacity);
    }
    return label;
}

std::string format_transition_label(const petri::Transition &tr)
{
    std::string label = tr.name;
    label += "\n(core=" + std::to_string(tr.core) + ", π=" + std::to_string(tr.priority) + ")";
    label += "\nI=" + std::string(tr.time_interval.left_open ? "(" : "[") +
             format_int_or_infinity(tr.time_interval.earliest) + ", " +
             format_int_or_infinity(tr.time_interval.latest) + std::string(tr.time_interval.right_open ? ")" : "]");
    return label;
}

/// Returns a guaranteed-disjoint Graphviz DOT node ID for place index `idx`.
std::string place_dot_id(std::size_t idx)
{
    return "p_" + std::to_string(idx);
}

/// Returns a guaranteed-disjoint Graphviz DOT node ID for transition index `idx`.
std::string transition_dot_id(std::size_t idx)
{
    return "t_" + std::to_string(idx);
}

std::string clock_label(const engine::ClockVar &var)
{
    switch (var.kind)
    {
    case engine::ClockKind::Zero:
        return "x0";
    case engine::ClockKind::Release:
        return "r(K" + std::to_string(var.task) + ")";
    case engine::ClockKind::Laxity:
        return "l(K" + std::to_string(var.task) + ")";
    case engine::ClockKind::Suspension:
        return "w(T" + std::to_string(var.transition) + ")";
    case engine::ClockKind::Execution:
        return "h(T" + std::to_string(var.transition) + ")";
    }
    return "?";
}

std::string html_escape(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (char ch : value)
    {
        switch (ch)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += ch;
            break;
        }
    }
    return out;
}

std::string format_transition_short(const petri::Net &net, std::size_t transition_id)
{
    if (transition_id >= net.num_transitions())
    {
        return "T" + std::to_string(transition_id);
    }
    const auto &trans = net.transition(TransitionId{transition_id});
    std::string out = "T" + std::to_string(transition_id) + "(" + trans.name;
    out += ", priority=" + std::to_string(trans.priority);
    out += ", core=" + std::to_string(trans.core);
    if (trans.suspendable)
    {
        out += ", suspendable";
    }
    out += ")";
    return out;
}

std::string format_transitions_list(const petri::Net &net, const engine::TransitionSet &transitions)
{
    if (transitions.empty())
    {
        return "(none)";
    }
    std::string out;
    for (std::size_t i = 0; i < transitions.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += format_transition_short(net, transitions[i]);
    }
    return out;
}

std::string format_named_dbm(const engine::StateClass &state)
{
    if (state.zone.size() == 0)
    {
        return "DBM(empty)";
    }
    std::vector<std::string> labels(state.zone.size());
    labels[0] = "x0";
    std::size_t cell_width = 6;
    for (std::size_t i = 1; i < state.zone.size() && i < state.clock_vars.size(); ++i)
    {
        labels[i] = clock_label(state.clock_vars[i]);
        cell_width = std::max(cell_width, labels[i].size() + 2);
    }

    std::ostringstream oss;
    oss << "DBM(size=" << state.zone.size() << ")\n";
    oss << std::left << std::setw(static_cast<int>(cell_width)) << " " << "|";
    for (const auto &label : labels)
    {
        oss << " " << std::left << std::setw(static_cast<int>(cell_width)) << label << "|";
    }
    oss << "\n";

    for (std::size_t i = 0; i < state.zone.size(); ++i)
    {
        oss << std::left << std::setw(static_cast<int>(cell_width)) << labels[i] << "|";
        for (std::size_t j = 0; j < state.zone.size(); ++j)
        {
            const int value = state.zone.get_constraint(i, j);
            const std::string rendered = value == engine::INF_TIME ? std::string("inf") : std::to_string(value);
            oss << " " << std::left << std::setw(static_cast<int>(cell_width)) << rendered << "|";
        }
        oss << "\n";
    }
    return oss.str();
}

/// Renders human-readable unary and irredundant pairwise DBM zone inequalities.
/// Signed `ClockKind::Laxity` clocks with `D[0, i] == INF_TIME` remain
/// unbounded below (`-∞`) rather than clamping to `0`, and implied difference
/// bounds `upper_i - lower_j` are evaluated in 64-bit signed arithmetic.
std::vector<std::string> format_zone_constraints(const engine::StateClass &state, bool html)
{
    std::vector<std::string> lines;
    const std::size_t limit = std::min(state.zone.size(), state.clock_vars.size());
    if (limit <= 1)
    {
        return lines;
    }

    const std::string lt = html ? "&lt;" : "<";
    const std::string le = html ? "&le;" : "<=";
    const std::string ge = html ? "&ge;" : ">=";
    const std::string minus = html ? "&minus;" : "-";
    auto clock_name = [&](std::size_t i) { return clock_label(state.clock_vars[i]); };
    auto lower_bound = [&](std::size_t i) -> std::optional<std::int64_t> {
        const int raw = state.zone.get_constraint(0, i);
        if (state.clock_vars[i].kind == engine::ClockKind::Laxity)
        {
            if (raw == engine::INF_TIME)
            {
                return std::nullopt;
            }
            return -static_cast<std::int64_t>(raw);
        }
        if (raw == engine::INF_TIME)
        {
            return std::int64_t{0};
        }
        return std::max<std::int64_t>(0, -static_cast<std::int64_t>(raw));
    };

    for (std::size_t i = 1; i < limit; ++i)
    {
        const int upper = state.zone.get_constraint(i, 0);
        const std::optional<std::int64_t> lower = lower_bound(i);
        const std::string name = clock_name(i);
        if (!lower.has_value())
        {
            if (upper == engine::INF_TIME)
            {
                lines.push_back("-∞ " + lt + " " + name + " " + lt + " +∞");
            }
            else
            {
                lines.push_back("-∞ " + lt + " " + name + " " + le + " " + std::to_string(upper));
            }
        }
        else if (upper != engine::INF_TIME && static_cast<std::int64_t>(upper) == *lower)
        {
            lines.push_back(name + " = " + std::to_string(upper));
        }
        else if (upper == engine::INF_TIME)
        {
            lines.push_back(name + " " + ge + " " + std::to_string(*lower));
        }
        else
        {
            lines.push_back(std::to_string(*lower) + " " + le + " " + name + " " + le + " " + std::to_string(upper));
        }
    }

    for (std::size_t i = 1; i < limit; ++i)
    {
        for (std::size_t j = 1; j < limit; ++j)
        {
            if (i == j)
            {
                continue;
            }
            const int dij = state.zone.get_constraint(i, j);
            if (dij == engine::INF_TIME)
            {
                continue;
            }
            const int upper_i = state.zone.get_constraint(i, 0);
            const std::optional<std::int64_t> lower_j = lower_bound(j);
            if (upper_i != engine::INF_TIME && lower_j.has_value())
            {
                const std::int64_t implied = static_cast<std::int64_t>(upper_i) - *lower_j;
                if (static_cast<std::int64_t>(dij) >= implied)
                {
                    continue;
                }
            }
            lines.push_back(clock_name(i) + " " + minus + " " + clock_name(j) + " " + le + " " + std::to_string(dij));
        }
    }
    return lines;
}

std::string format_state_label_html(const petri::Net &net, const engine::StateClass &state)
{
    constexpr const char *kIdentity = "#111111";
    constexpr const char *kExecClock = "#1f6feb";
    constexpr const char *kSuspClock = "#e05d00";
    constexpr const char *kDiff = "#6a737d";

    auto row = [](const std::string &color, const std::string &body, const char *align) {
        return "<tr><td align=\"" + std::string(align) + "\" balign=\"left\"><font color=\"" + color + "\">" + body +
               "</font></td></tr>";
    };

    std::string html = "<<table border=\"0\" cellborder=\"0\" cellspacing=\"0\" cellpadding=\"1\">";
    html += row(kIdentity, "<b>State " + std::to_string(state.id) + "</b>", "center");
    html += row(kIdentity, "M = " + html_escape(format_scg_marking(net, state.marking)), "left");
    html += row(kIdentity, "E_pri: " + html_escape(format_transitions_list(net, state.priority_enabled)), "left");
    if (!state.suspended.empty())
    {
        html += row(kIdentity, "susp: " + html_escape(format_transitions_list(net, state.suspended)), "left");
    }

    html += "<hr/><tr><td align=\"center\"><font color=\"" + std::string(kIdentity) +
            "\"><i>clock zone</i></font></td></tr>";

    const std::vector<std::string> constraints = format_zone_constraints(state, /*html=*/true);
    if (constraints.empty())
    {
        html += row(kDiff, "(no active clock)", "center");
    }
    else
    {
        for (const std::string &c : constraints)
        {
            const char *color = kDiff;
            if (c.find("&minus;") == std::string::npos)
            {
                if (c.find("w(") != std::string::npos)
                {
                    color = kSuspClock;
                }
                else if (c.find("h(") != std::string::npos)
                {
                    color = kExecClock;
                }
            }
            html += row(color, c, "left");
        }
    }

    html += "</table>>";
    return html;
}

} // namespace

std::string format_ptpn_dot(const petri::Net &net, const lower::LoweringTrace *trace)
{
    std::unordered_set<std::size_t> cpu_places;
    std::unordered_set<std::size_t> lock_places;
    if (trace != nullptr)
    {
        for (PlaceId p : trace->cpu_places)
        {
            if (p.is_valid())
            {
                cpu_places.insert(p.index());
            }
        }
        for (const auto &[name, p] : trace->lock_places)
        {
            (void)name;
            if (p.is_valid())
            {
                lock_places.insert(p.index());
            }
        }
    }

    const auto detect_place_kind = [&](std::size_t idx, const petri::Place &p) {
        if (trace != nullptr)
        {
            if (cpu_places.contains(idx))
            {
                return PlaceKind::CpuResource;
            }
            if (lock_places.contains(idx))
            {
                return PlaceKind::LockResource;
            }
            return PlaceKind::Normal;
        }
        if (p.name.starts_with("core"))
        {
            return PlaceKind::CpuResource;
        }
        if (tdg::lock_kind_from_name(p.name) != tdg::LockKind::Unknown)
        {
            return PlaceKind::LockResource;
        }
        return PlaceKind::Normal;
    };

    std::ostringstream out;
    out << "digraph G {\n";
    out << "graph [rankdir=LR, fontname=\"Helvetica\", nodesep=0.35, ranksep=0.55, "
           "bgcolor=\"white\"];\n";
    out << "node [fontname=\"Helvetica\", margin=0.08, style=\"filled,rounded\", "
           "fontcolor=\"#111827\"];\n";
    out << "edge [fontname=\"Helvetica\", color=\"#9ca3af\", arrowsize=0.7];\n";

    const auto &marking = net.initial_marking();
    for (std::size_t p = 0; p < net.num_places(); ++p)
    {
        const auto &place = net.place(PlaceId{p});
        const PlaceKind kind = detect_place_kind(p, place);
        const int tokens = p < marking.size() ? marking[p] : 0;
        const char *fill =
            kind == PlaceKind::CpuResource ? "#dbeafe" : (kind == PlaceKind::LockResource ? "#fef3c7" : "#ffffff");
        const char *color =
            kind == PlaceKind::CpuResource ? "#2563eb" : (kind == PlaceKind::LockResource ? "#d97706" : "#374151");
        out << place_dot_id(p) << " ["
            << "label=" << quote_dot_string(format_place_label(place, tokens, kind))
            << ", shape=\"circle\", style=\"filled,rounded\", fillcolor=" << quote_dot_string(fill)
            << ", color=" << quote_dot_string(color) << ", fontcolor=\"#111827\", penwidth=\"1.4\"];\n";
    }

    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        const auto &tr = net.transition(TransitionId{t});
        const bool imm = is_immediate(tr) && should_show_scheduling_meta(tr);
        const char *fill = tr.suspendable ? "#fce7f3" : (imm ? "#fde68a" : "#e5e7eb");
        const char *color = tr.suspendable ? "#be185d" : (imm ? "#d97706" : "#6b7280");
        out << transition_dot_id(t) << " ["
            << "label=" << quote_dot_string(format_transition_label(tr))
            << ", shape=\"box\", style=\"filled,rounded\", fillcolor=" << quote_dot_string(fill)
            << ", color=" << quote_dot_string(color)
            << ", fontcolor=\"#111827\", penwidth=" << quote_dot_string(tr.suspendable ? "2.2" : "1.4") << "];\n";
    }

    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        const std::string tid = transition_dot_id(t);
        for (const auto &arc : net.pre_arcs(TransitionId{t}))
        {
            out << place_dot_id(arc.place.index()) << " -> " << tid
                << " [label=" << quote_dot_string(arc.weight > 1 ? std::to_string(arc.weight) : "")
                << ", color=\"#9ca3af\", penwidth=" << quote_dot_string(arc.weight > 1 ? "1.6" : "1.0") << "];\n";
        }
        for (const auto &arc : net.post_arcs(TransitionId{t}))
        {
            out << tid << " -> " << place_dot_id(arc.place.index())
                << " [label=" << quote_dot_string(arc.weight > 1 ? std::to_string(arc.weight) : "")
                << ", color=\"#9ca3af\", penwidth=" << quote_dot_string(arc.weight > 1 ? "1.6" : "1.0") << "];\n";
        }
    }

    out << "}\n";
    return out.str();
}

bool write_ptpn_dot(const petri::Net &net, const std::string &path, const lower::LoweringTrace *trace)
{
    return write_text_file(path, format_ptpn_dot(net, trace));
}

std::string format_scg_marking(const petri::Net &net, std::span<const int> marking)
{
    std::string out = "[";
    bool first = true;
    for (std::size_t i = 0; i < marking.size(); ++i)
    {
        if (marking[i] <= 0)
        {
            continue;
        }
        if (!first)
        {
            out += ", ";
        }
        first = false;
        out += i < net.num_places() ? net.place(PlaceId{i}).name : ("P" + std::to_string(i));
        if (marking[i] != 1)
        {
            out += "(" + std::to_string(marking[i]) + ")";
        }
    }
    if (first)
    {
        out += "empty";
    }
    out += "]";
    return out;
}

std::string format_scg_state_dump(const engine::StateClass &state, const petri::Net &net)
{
    std::ostringstream oss;
    oss << "State " << state.id << "\n";
    oss << "  Elapsed time: " << state.elapsed_time << "\n";
    oss << "  Marking: " << format_scg_marking(net, state.marking) << "\n";
    oss << "  E_struct: " << format_transitions_list(net, state.struct_enabled) << "\n";
    oss << "  E_pri (active): " << format_transitions_list(net, state.priority_enabled) << "\n";
    oss << "  Suspended: " << format_transitions_list(net, state.suspended) << "\n";
    oss << "  Zone:\n" << format_named_dbm(state);
    return oss.str();
}

std::string format_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net)
{
    std::ostringstream out;
    out << "digraph StateClassGraph {\n";
    out << "  rankdir=LR;\n";
    out << "  node [shape=box, fontname=\"Helvetica\", color=\"#111111\"];\n";
    out << "  edge [fontname=\"Helvetica\"];\n\n";

    const std::size_t n_vertices = graph.num_vertices();
    for (engine::SCVertex v = 0; v < n_vertices; ++v)
    {
        const engine::StateClass state = graph.vertex(v);
        out << "  s" << state.id << " [label=" << format_state_label_html(net, state) << ", tooltip=\""
            << escape_dot_string(format_scg_state_dump(state, net)) << "\"];\n";
    }

    out << "\n";
    for (engine::SCVertex src = 0; src < n_vertices; ++src)
    {
        const auto src_id = graph.compact_vertex(src).id;
        for (const engine::OutEdgeRecord &rec : graph.out_edges(src))
        {
            const engine::FiringEdge &edge = rec.weight;
            const auto tgt_id = graph.compact_vertex(rec.target).id;
            const std::string window = "[" + std::to_string(edge.firing_min) + ", " +
                                       (edge.firing_max == engine::INF_TIME ? "inf" : std::to_string(edge.firing_max)) +
                                       "]";
            const std::string dwell = "[" + std::to_string(edge.dwell_min) + ", " +
                                      (edge.dwell_max == engine::INF_TIME ? "inf" : std::to_string(edge.dwell_max)) +
                                      "]";
            const std::string label = format_transition_short(net, static_cast<std::size_t>(edge.transition_id)) +
                                      "\n@" + window + " dwell=" + dwell;
            out << "  s" << src_id << " -> s" << tgt_id << " [label=\"" << escape_dot_string(label) << "\"];\n";
        }
    }
    out << "}\n";
    return out.str();
}

bool write_scg_dot(const engine::ZoneGraph &graph, const petri::Net &net, const std::string &path)
{
    return write_text_file(path, format_scg_dot(graph, net));
}

} // namespace ptpn::io
