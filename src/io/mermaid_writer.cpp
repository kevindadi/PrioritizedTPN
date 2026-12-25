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

bool is_mermaid_reserved_id(const std::string &id)
{
    static const std::unordered_set<std::string> kReserved = {"end",   "subgraph",  "direction", "flowchart",
                                                              "graph", "style",     "classDef",  "class",
                                                              "click", "linkStyle", "default"};
    if (kReserved.count(id) > 0)
    {
        return true;
    }
    std::string lower;
    lower.reserve(id.size());
    for (unsigned char ch : id)
    {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    return lower == "end";
}

std::string mermaid_node_id(const std::string &raw)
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
    if (sanitized.empty() || std::isdigit(static_cast<unsigned char>(sanitized.front())) ||
        is_mermaid_reserved_id(sanitized))
    {
        return "node_" + sanitized;
    }
    return sanitized;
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

std::string format_segment_label(int index, const std::vector<std::string> &locks)
{
    const int lock_count = static_cast<int>(locks.size());
    if (lock_count == 0)
    {
        return "exec";
    }
    if (lock_count == 1)
    {
        switch (index)
        {
        case 0:
            return "pre";
        case 1:
            return "cs:" + locks[0];
        case 2:
            return "post";
        default:
            return "seg" + std::to_string(index);
        }
    }
    if (index < lock_count)
    {
        return index == 0 ? "pre:" + locks[0] : "cs:" + locks[index - 1];
    }
    if (index == lock_count)
    {
        return "cs:" + locks[lock_count - 1];
    }
    return "post" + std::to_string(index - lock_count);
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
                             const std::unordered_map<std::string, int> &periodic_map)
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
    if (const auto pit = periodic_map.find(task.id); pit != periodic_map.end())
    {
        line2 << " period=" << pit->second;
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
                            const tdg::Node &node, const std::set<std::string> &start_names,
                            const std::set<std::string> &end_names,
                            const std::unordered_map<std::string, int> &periodic_map)
{
    if (const auto *task = tdg::as_task(node))
    {
        const std::string id = mermaid_node_id(task->id);
        oss << indent << id << "[\"" << build_task_label(graph, *task, start_names, end_names, periodic_map) << "\"]\n";
    }
    else if (const auto *sync = tdg::as_sync(node))
    {
        const std::string id = mermaid_node_id(sync->id);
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
    std::set<std::string> start_names;
    for (const auto &binding : graph.start_bindings)
    {
        if (binding.tokens > 0)
        {
            start_names.insert(binding.task);
        }
    }
    std::set<std::string> end_names(graph.end_tasks.begin(), graph.end_tasks.end());
    std::unordered_map<std::string, int> periodic_map;
    for (const auto &binding : graph.periodic_bindings)
    {
        periodic_map[binding.task] = binding.period;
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
            write_node_declaration(oss, "    ", graph, *node, start_names, end_names, periodic_map);
        }
        oss << "  end\n";
    }

    for (const auto &[name, node] : unpinned_nodes)
    {
        (void)name;
        write_node_declaration(oss, "  ", graph, *node, start_names, end_names, periodic_map);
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
        if (lhs->label != rhs->label)
        {
            return lhs->label < rhs->label;
        }
        return lhs->style < rhs->style;
    });

    for (const tdg::EdgeSpec *edge : edges)
    {
        const std::string src = mermaid_node_id(edge->source);
        const std::string dst = mermaid_node_id(edge->target);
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
        if (edge->kind == tdg::EdgeKind::Dataflow)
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
        else if (edge->is_dashed())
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
