// ============================================================================
// Module: io/mermaid_writer.cpp
// Role:   Deterministic Mermaid `flowchart LR` serializer for `tdg::Graph`.
// Invariants:
//   - `build_mermaid_id_table` maps every referenced raw node ID (sorted
//     lexicographically) to a globally unique `n_<sanitized>[_<k>]` identifier,
//     preventing collisions across punctuation variants (`task-1` vs `task_1`),
//     Mermaid keywords (`end` vs `node_end`), and `subgraph core_<c>` blocks.
//   - `format_segment_label` mirrors `lower/lower.cpp` strict LIFO nested lock
//     semantics (`depth = min(index, 2k - index)`) for legacy `k`-lock tasks.
//   - Periodic/sporadic bindings preserve `sporadic`, `offset`, and `jitter`.
//   - Dashed annotation edges (`edge.is_dashed()`) take precedence over edge
//     kinds, and `EdgeKind::Branch` renders distinctly (`-->|"xor ..."|`).
// ============================================================================

#include "io/mermaid_writer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/platform.h"
#include "model/tdg/policy.h"

namespace ptpn::io
{

namespace
{

/// Sanitizes a raw TDG node ID into an alphanumeric/underscore suffix.
std::string sanitize_mermaid_fragment(const std::string &raw)
{
    std::string sanitized;
    sanitized.reserve(raw.size());
    for (unsigned char ch : raw)
    {
        if (std::isalnum(ch) || ch == '_')
        {
            sanitized.push_back(static_cast<char>(ch));
        }
        else
        {
            sanitized.push_back('_');
        }
    }
    return sanitized;
}

/// Builds a deterministic bijection from every raw TDG node ID (including edge
/// endpoints) to a unique Mermaid identifier prefixed with `n_` (disjoint from
/// Mermaid reserved keywords and `subgraph core_<k>` names) with `_2`, `_3`, ...
/// disambiguation suffixes on sanitization collisions.
std::unordered_map<std::string, std::string> build_mermaid_id_table(const tdg::Graph &graph)
{
    std::set<std::string> raw_ids;
    for (const auto &node : graph.nodes())
    {
        raw_ids.insert(tdg::node_id(node));
    }
    for (const auto &edge : graph.edges)
    {
        raw_ids.insert(edge.source);
        raw_ids.insert(edge.target);
    }

    std::unordered_map<std::string, std::string> table;
    table.reserve(raw_ids.size());
    std::unordered_set<std::string> used_ids;
    used_ids.reserve(raw_ids.size());

    for (const std::string &raw : raw_ids)
    {
        const std::string base = "n_" + sanitize_mermaid_fragment(raw);
        std::string candidate = base;
        std::size_t suffix = 2;
        while (used_ids.contains(candidate))
        {
            candidate = base + "_" + std::to_string(suffix++);
        }
        used_ids.insert(candidate);
        table.emplace(raw, std::move(candidate));
    }
    return table;
}

std::string escape_mermaid_label(const std::string &text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (char ch : text)
    {
        if (ch == '"')
        {
            escaped += "#quot;";
        }
        else if (ch == '\r')
        {
            continue;
        }
        else if (ch == '\n')
        {
            escaped += "\\n";
        }
        else
        {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

std::string format_time_range(const tdg::TimeSegment &seg)
{
    return "[" + std::to_string(seg.min) + ", " + std::to_string(seg.max) + "]";
}

/// Formats the segment role tag for segment `index` of a legacy `k`-lock task
/// under strict LIFO nested lock semantics (`2k + 1` segments `0..2k`):
///   - `0` -> `"pre"`
///   - `1..2k-1` -> `"cs:" + L_0+...+L_{depth-1}` where `depth = min(index, 2k - index)`
///   - `2k` -> `"post"`
std::string format_segment_label(int index, const std::vector<std::string> &locks)
{
    const int k = static_cast<int>(locks.size());
    if (k == 0)
    {
        return "exec";
    }
    if (index < 0 || index > 2 * k)
    {
        return "seg" + std::to_string(index);
    }
    if (index == 0)
    {
        return "pre";
    }
    if (index == 2 * k)
    {
        return "post";
    }
    const int depth = std::min(index, 2 * k - index);
    std::string held = "cs:";
    for (int j = 0; j < depth; ++j)
    {
        if (j > 0)
        {
            held.push_back('+');
        }
        held += locks[static_cast<std::size_t>(j)];
    }
    return held;
}

std::string lock_type_tag(const tdg::Graph &graph, const std::string &lock_name)
{
    switch (graph.lock_kind_of(lock_name))
    {
    case tdg::LockKind::Mutex:
        return "[M]";
    case tdg::LockKind::Spin:
        return "[S]";
    case tdg::LockKind::Semaphore:
        return "[Sem]";
    case tdg::LockKind::Unknown:
    default:
        return "[?]";
    }
}

std::string format_locks(const tdg::Graph &graph, const std::vector<std::string> &locks)
{
    std::ostringstream oss;
    for (std::size_t i = 0; i < locks.size(); ++i)
    {
        if (i > 0)
        {
            oss << ' ';
        }
        oss << lock_type_tag(graph, locks[i]) << locks[i];
    }
    return oss.str();
}

std::string build_task_label(const tdg::Graph &graph, const tdg::TaskSpec &task,
                             const std::set<std::string> &start_names, const std::set<std::string> &end_names,
                             const std::unordered_map<std::string, const tdg::PeriodicBinding *> &periodic_map)
{
    std::ostringstream line1;
    line1 << task.id;
    if (task.is_isr)
    {
        line1 << (task.maskable ? " [ISR]" : " [NMI]");
    }
    if (start_names.contains(task.id))
    {
        line1 << " [start]";
    }
    if (end_names.contains(task.id))
    {
        line1 << " [end]";
    }

    std::ostringstream line2;
    if (task.is_isr)
    {
        line2 << "irq=" << graph.effective_irq_priority(task);
        if (task.nested)
        {
            line2 << " nested";
        }
    }
    else
    {
        line2 << "prio=" << task.priority;
    }
    if (const auto pit = periodic_map.find(task.id); pit != periodic_map.end() && pit->second != nullptr)
    {
        const tdg::PeriodicBinding &pb = *pit->second;
        if (pb.sporadic)
        {
            line2 << " sporadic>=" << pb.period;
        }
        else
        {
            line2 << " period=" << pb.period;
        }
        if (pb.offset > 0)
        {
            line2 << " offset=" << pb.offset;
        }
        if (pb.jitter > 0)
        {
            line2 << " jitter=" << pb.jitter;
        }
    }
    if (task.deadline > 0)
    {
        line2 << " dl=" << task.deadline;
    }
    const std::vector<int> eff_allowed = graph.effective_allowed_cores(task);
    if (eff_allowed.size() > 1)
    {
        line2 << " cores={";
        for (std::size_t i = 0; i < eff_allowed.size(); ++i)
        {
            if (i > 0)
            {
                line2 << ',';
            }
            line2 << eff_allowed[i];
        }
        line2 << '}';
    }

    std::ostringstream line3;
    if (task.uses_explicit_segments())
    {
        const auto eff_segs = graph.effective_segments_for_core(task, task.core);
        for (std::size_t i = 0; i < eff_segs.size(); ++i)
        {
            if (i > 0)
            {
                line3 << ", ";
            }
            const tdg::TaskSegment &s = eff_segs[i];
            if (s.kind == tdg::SegmentKind::Compute)
            {
                line3 << "exec=[" << s.min << ", " << s.max << "]";
            }
            else if (s.kind == tdg::SegmentKind::Suspend)
            {
                line3 << "susp=[" << s.min << ", " << s.max << "]";
            }
            else if (s.kind == tdg::SegmentKind::Acquire)
            {
                line3 << "acq:" << s.lock;
            }
            else if (s.kind == tdg::SegmentKind::Release)
            {
                line3 << "rel:" << s.lock;
            }
        }
    }
    else
    {
        const auto eff_time = graph.effective_time_for_core(task, task.core);
        if (eff_time.empty())
        {
            line3 << "time=pending";
        }
        else
        {
            for (std::size_t i = 0; i < eff_time.size(); ++i)
            {
                if (i > 0)
                {
                    line3 << ", ";
                }
                line3 << format_segment_label(static_cast<int>(i), task.locks) << '='
                      << format_time_range(eff_time[i]);
            }
        }
    }

    std::string label = escape_mermaid_label(line1.str()) + "\\n" + escape_mermaid_label(line2.str()) + "\\n" +
                        escape_mermaid_label(line3.str());
    const auto used_locks = graph.effective_used_locks(task, task.core);
    if (!used_locks.empty())
    {
        label += "\\n" + escape_mermaid_label("locks=" + format_locks(graph, used_locks));
    }
    return label;
}

void write_node_declaration(std::ostringstream &oss, const std::string &indent, const tdg::Graph &graph,
                            const tdg::Node &node, const std::unordered_map<std::string, std::string> &id_table,
                            const std::set<std::string> &start_names, const std::set<std::string> &end_names,
                            const std::unordered_map<std::string, const tdg::PeriodicBinding *> &periodic_map)
{
    if (const auto *task = tdg::as_task(node))
    {
        const std::string &id = id_table.at(task->id);
        oss << indent << id << "[\"" << build_task_label(graph, *task, start_names, end_names, periodic_map) << "\"]\n";
    }
    else if (const auto *sync = tdg::as_sync(node))
    {
        const std::string &id = id_table.at(sync->id);
        if (sync->kind == tdg::SyncNodeSpec::Kind::Fork)
        {
            oss << indent << id << "{{\"" << escape_mermaid_label(sync->id) << "\\nfork\"}}\n";
        }
        else if (sync->kind == tdg::SyncNodeSpec::Kind::Join)
        {
            oss << indent << id << "{{\"" << escape_mermaid_label(sync->id) << "\\njoin\"}}\n";
        }
        else
        {
            oss << indent << id << "([\"" << escape_mermaid_label(sync->id) << "\\nempty\"])\n";
        }
    }
}

int node_core_group(const tdg::Node &node)
{
    if (const auto *task = tdg::as_task(node))
    {
        return task->core;
    }
    if (const auto *sync = tdg::as_sync(node))
    {
        if (sync->kind == tdg::SyncNodeSpec::Kind::Fork || sync->kind == tdg::SyncNodeSpec::Kind::Join)
        {
            return sync->core >= 0 ? sync->core : -1;
        }
    }
    return -1;
}

} // namespace

std::string format_tdg_mermaid(const tdg::Graph &graph)
{
    const std::unordered_map<std::string, std::string> id_table = build_mermaid_id_table(graph);
    std::set<std::string> start_names;
    for (const auto &binding : graph.start_bindings)
    {
        if (binding.tokens > 0)
        {
            start_names.insert(binding.task);
        }
    }
    std::set<std::string> end_names(graph.end_tasks.begin(), graph.end_tasks.end());
    std::unordered_map<std::string, const tdg::PeriodicBinding *> periodic_map;
    for (const auto &binding : graph.periodic_bindings)
    {
        periodic_map[binding.task] = &binding;
    }

    std::map<int, std::vector<std::pair<std::string, const tdg::Node *>>> core_groups;
    std::vector<std::pair<std::string, const tdg::Node *>> unpinned_nodes;

    for (const auto &node : graph.nodes())
    {
        const std::string &name = tdg::node_id(node);
        const int core = node_core_group(node);
        if (core >= 0)
        {
            core_groups[core].emplace_back(name, &node);
        }
        else
        {
            unpinned_nodes.emplace_back(name, &node);
        }
    }

    const auto by_name = [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; };
    for (auto &[core, nodes] : core_groups)
    {
        (void)core;
        std::sort(nodes.begin(), nodes.end(), by_name);
    }
    std::sort(unpinned_nodes.begin(), unpinned_nodes.end(), by_name);

    std::ostringstream oss;
    oss << "flowchart LR\n";

    for (const auto &[core, nodes] : core_groups)
    {
        oss << "  subgraph core_" << core << "[\"Core " << core;
        if (const tdg::CoreSpec *cs = graph.core_spec(core))
        {
            if (!cs->type.empty() || std::abs(cs->speed - 1.0) > 1e-12)
            {
                oss << " (";
                if (!cs->type.empty())
                {
                    oss << escape_mermaid_label(cs->type);
                }
                if (std::abs(cs->speed - 1.0) > 1e-12)
                {
                    if (!cs->type.empty())
                    {
                        oss << ", ";
                    }
                    oss << cs->speed << "x";
                }
                oss << ")";
            }
        }
        oss << "\"]\n";
        for (const auto &[name, node] : nodes)
        {
            (void)name;
            write_node_declaration(oss, "    ", graph, *node, id_table, start_names, end_names, periodic_map);
        }
        oss << "  end\n";
    }

    for (const auto &[name, node] : unpinned_nodes)
    {
        (void)name;
        write_node_declaration(oss, "  ", graph, *node, id_table, start_names, end_names, periodic_map);
    }

    std::vector<const tdg::EdgeSpec *> edges;
    edges.reserve(graph.edges.size());
    for (const auto &edge : graph.edges)
    {
        edges.push_back(&edge);
    }
    std::sort(edges.begin(), edges.end(), [](const tdg::EdgeSpec *lhs, const tdg::EdgeSpec *rhs) {
        if (lhs->source != rhs->source)
        {
            return lhs->source < rhs->source;
        }
        if (lhs->target != rhs->target)
        {
            return lhs->target < rhs->target;
        }
        if (lhs->kind != rhs->kind)
        {
            return lhs->kind < rhs->kind;
        }
        if (lhs->label != rhs->label)
        {
            return lhs->label < rhs->label;
        }
        return lhs->style < rhs->style;
    });

    for (const tdg::EdgeSpec *edge : edges)
    {
        const std::string &src = id_table.at(edge->source);
        const std::string &dst = id_table.at(edge->target);
        std::string elabel = edge->label;
        if (edge->delay_min.has_value() || edge->delay_max.has_value())
        {
            const std::string delay_str =
                "[" + std::to_string(edge->delay_min.value_or(0)) + ", " +
                std::to_string(edge->delay_max.value_or(edge->delay_min.value_or(0))) + "]";
            if (elabel.empty())
            {
                elabel = delay_str;
            }
            else if (elabel != delay_str)
            {
                elabel += " " + delay_str;
            }
        }
        oss << "  " << src << ' ';
        // Check dashed annotation style before functional edge kinds (matching
        // lower.cpp, where dashed edges are ignored regardless of `kind`).
        if (edge->is_dashed())
        {
            if (elabel.empty())
            {
                oss << "-.->";
            }
            else
            {
                oss << "-. \"" << escape_mermaid_label(elabel) << "\" .->";
            }
        }
        else if (edge->kind == tdg::EdgeKind::Dataflow)
        {
            const std::string dlabel = elabel.empty() ? "data" : ("data " + elabel);
            oss << "-. \"" << escape_mermaid_label(dlabel) << "\" .->";
        }
        else if (edge->kind == tdg::EdgeKind::Channel)
        {
            std::string clabel = "fifo(" + std::to_string(edge->buffer_size.value_or(1)) + ")";
            if (edge->initial_tokens > 0)
            {
                clabel += " init=" + std::to_string(edge->initial_tokens);
            }
            if (!elabel.empty())
            {
                clabel += " " + elabel;
            }
            oss << "== \"" << escape_mermaid_label(clabel) << "\" ==>";
        }
        else if (edge->kind == tdg::EdgeKind::Branch)
        {
            const std::string blabel = elabel.empty() ? "xor" : ("xor " + elabel);
            oss << "-->|\"" << escape_mermaid_label(blabel) << "\"|";
        }
        else
        {
            if (elabel.empty())
            {
                oss << "-->";
            }
            else
            {
                oss << "-- \"" << escape_mermaid_label(elabel) << "\" -->";
            }
        }
        oss << ' ' << dst << '\n';
    }

    return oss.str();
}

bool write_tdg_mermaid(const tdg::Graph &graph, const std::string &path)
{
    return write_text_file(path, format_tdg_mermaid(graph));
}

} // namespace ptpn::io
