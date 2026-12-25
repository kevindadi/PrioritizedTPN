#include "io/tdg_json_reader.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <utility>

#include "common/ids.h"
#include "model/tdg/validate.h"

namespace ptpn::io
{

namespace
{

SourceLocation line_col_at_byte(std::string_view text, std::string_view file, std::size_t byte_offset)
{
    SourceLocation loc;
    loc.file = std::string(file);
    if (text.empty())
    {
        return loc;
    }
    const std::size_t clamped = std::min(byte_offset, text.size());
    int line = 1;
    int column = 1;
    for (std::size_t i = 0; i < clamped; ++i)
    {
        if (text[i] == '\n')
        {
            ++line;
            column = 1;
        }
        else
        {
            ++column;
        }
    }
    loc.line = line;
    loc.column = column;
    return loc;
}

bool checked_int(const nlohmann::json &j, int &out)
{
    if (j.is_boolean() || !j.is_number_integer())
    {
        return false;
    }
    if (j.is_number_unsigned())
    {
        const auto u = j.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
        {
            return false;
        }
        out = static_cast<int>(u);
        return true;
    }
    const auto s = j.get<std::int64_t>();
    if (s < std::numeric_limits<int>::min() || s > std::numeric_limits<int>::max())
    {
        return false;
    }
    out = static_cast<int>(s);
    return true;
}

void emit_syntax_error(Diagnostics *diagnostics, const std::string &code, const std::string &msg,
                       const std::string &subject, const std::optional<SourceLocation> &loc, const std::string &fix)
{
    if (diagnostics != nullptr)
    {
        diagnostics->add(code, msg, subject, loc, fix);
    }
}

} // namespace

Result<tdg::Graph> read_tdg_json_string(std::string_view json_text, std::string_view source_label,
                                        const TdgReadOptions &options, Diagnostics *diagnostics)
{
    nlohmann::json root;
    try
    {
        root = nlohmann::json::parse(json_text.begin(), json_text.end());
    }
    catch (const nlohmann::json::parse_error &e)
    {
        spdlog::error("[JSON] Parse error: {}", e.what());
        const std::size_t offset = e.byte > 0 ? e.byte - 1 : 0;
        const SourceLocation loc = line_col_at_byte(json_text, source_label, offset);
        const std::string msg = std::string("JSON parse error: ") + e.what();
        emit_syntax_error(diagnostics, "E-SYN-001", msg, std::string("file:") + std::string(source_label), loc,
                          "fix JSON syntax near line " + std::to_string(loc.line));
        return Result<tdg::Graph>::failure(msg);
    }
    catch (const std::exception &e)
    {
        spdlog::error("[JSON] Parse error: {}", e.what());
        const std::string msg = std::string("JSON parse error: ") + e.what();
        emit_syntax_error(diagnostics, "E-SYN-001", msg, std::string("file:") + std::string(source_label),
                          SourceLocation{std::string(source_label), 0, 0, 0}, "check input encoding and JSON syntax");
        return Result<tdg::Graph>::failure(msg);
    }

    if (!root.is_object())
    {
        const std::string msg = "Top-level JSON value must be an object";
        emit_syntax_error(diagnostics, "E-VAL-033", msg, "file:" + std::string(source_label),
                          SourceLocation{std::string(source_label), 0, 0, 0},
                          "wrap the TDG definition in a JSON object");
        return Result<tdg::Graph>::failure(msg);
    }

    tdg::Graph graph;
    const std::string src_file(source_label);

    const auto fail_schema = [&](const std::string &msg, const std::string &subject,
                                 const std::string &fix) -> Result<tdg::Graph> {
        emit_syntax_error(diagnostics, "E-VAL-033", msg, subject, SourceLocation{src_file, 0, 0, 0}, fix);
        return Result<tdg::Graph>::failure(msg);
    };

    if (root.contains("graph"))
    {
        if (!root["graph"].is_object())
        {
            return fail_schema("'graph' field must be an object", "config:graph", "replace 'graph' with a JSON object");
        }
        const auto &g = root["graph"];
        if (g.contains("name"))
        {
            if (!g["name"].is_string())
            {
                return fail_schema("'graph.name' must be a string", "config:graph.name", "provide a string name");
            }
            graph.name = g["name"].get<std::string>();
        }
    }

    if (root.contains("configuration"))
    {
        if (!root["configuration"].is_object())
        {
            return fail_schema("'configuration' field must be an object", "config:configuration",
                               "provide configuration as a JSON object");
        }
        const auto &cfg = root["configuration"];
        if (cfg.contains("num_cpus"))
        {
            if (!checked_int(cfg["num_cpus"], graph.platform.num_cpus))
            {
                return fail_schema("'configuration.num_cpus' must be an integer", "config:num_cpus",
                                   "set num_cpus to a positive integer");
            }
        }
        if (cfg.contains("cores_per_cpu"))
        {
            if (!checked_int(cfg["cores_per_cpu"], graph.platform.cores_per_cpu))
            {
                return fail_schema("'configuration.cores_per_cpu' must be an integer", "config:cores_per_cpu",
                                   "set cores_per_cpu to a positive integer");
            }
        }
        if (cfg.contains("task_place_capacity"))
        {
            if (!checked_int(cfg["task_place_capacity"], graph.platform.task_place_capacity))
            {
                return fail_schema("'configuration.task_place_capacity' must be an integer",
                                   "config:task_place_capacity", "set task_place_capacity to a positive integer");
            }
            graph.platform.has_task_place_capacity = true;
        }
        if (cfg.contains("overrun_policy"))
        {
            if (!cfg["overrun_policy"].is_string())
            {
                return fail_schema("'configuration.overrun_policy' must be a string", "config:overrun_policy",
                                   "set overrun_policy to \"drop\", \"queue\", or \"abort\"");
            }
            graph.platform.has_overrun_policy = true;
            graph.platform.raw_overrun_policy = cfg["overrun_policy"].get<std::string>();
            graph.platform.overrun_policy = tdg::parse_overrun_policy(graph.platform.raw_overrun_policy);
        }
        if (cfg.contains("queue_depth"))
        {
            int qd = 0;
            if (!checked_int(cfg["queue_depth"], qd))
            {
                return fail_schema("'configuration.queue_depth' must be an integer", "config:queue_depth",
                                   "set queue_depth to a positive integer");
            }
            graph.platform.queue_depth = qd;
        }
        if (cfg.contains("preemption_cost") || cfg.contains("recovery_cost"))
        {
            int pcost = 0;
            int rcost = 0;
            if (cfg.contains("preemption_cost"))
            {
                if (!checked_int(cfg["preemption_cost"], pcost))
                {
                    return fail_schema("'configuration.preemption_cost' must be an integer", "config:preemption_cost",
                                       "set preemption_cost to a non-negative integer");
                }
            }
            if (cfg.contains("recovery_cost"))
            {
                if (!checked_int(cfg["recovery_cost"], rcost))
                {
                    return fail_schema("'configuration.recovery_cost' must be an integer", "config:preemption_cost",
                                       "set recovery_cost to a non-negative integer");
                }
            }
            if (cfg.contains("preemption_cost") && cfg.contains("recovery_cost") && pcost != rcost)
            {
                return fail_schema("'configuration.preemption_cost' and 'configuration.recovery_cost' disagree",
                                   "config:preemption_cost", "specify only preemption_cost (or matching values)");
            }
            graph.platform.preemption_cost = cfg.contains("preemption_cost") ? pcost : rcost;
        }
        if (cfg.contains("tie_mode"))
        {
            if (!cfg["tie_mode"].is_string())
            {
                return fail_schema("'configuration.tie_mode' must be a string", "config:tie_mode",
                                   "set tie_mode to \"fifo\" or \"arbitrary\"");
            }
            graph.platform.raw_tie_mode = cfg["tie_mode"].get<std::string>();
            graph.platform.tie_mode = tdg::parse_tdg_tie_mode(graph.platform.raw_tie_mode);
        }
        if (cfg.contains("time_unit"))
        {
            if (!cfg["time_unit"].is_string())
            {
                return fail_schema("'configuration.time_unit' must be a string", "config:time_unit",
                                   "set time_unit to one of ns, us, ms, s, cycles, ticks");
            }
            graph.platform.time_unit = cfg["time_unit"].get<std::string>();
        }
        if (cfg.contains("policy"))
        {
            if (!cfg["policy"].is_string())
            {
                return fail_schema("'configuration.policy' must be a string", "config:policy",
                                   "set configuration.policy to a valid policy name");
            }
            graph.has_policy = true;
            graph.raw_policy = cfg["policy"].get<std::string>();
            graph.policy = tdg::parse_schedule_policy(graph.raw_policy);
        }
        if (cfg.contains("shared_locks"))
        {
            if (!cfg["shared_locks"].is_array())
            {
                return fail_schema("'configuration.shared_locks' must be an array", "config:shared_locks",
                                   "list shared lock names as an array of strings or {id, kind} objects");
            }
            for (const auto &lock : cfg["shared_locks"])
            {
                if (lock.is_string())
                {
                    graph.shared_locks.push_back(lock.get<std::string>());
                }
                else if (lock.is_object())
                {
                    if (!lock.contains("id") || !lock["id"].is_string())
                    {
                        return fail_schema("object entries in 'configuration.shared_locks' require string 'id'",
                                           "config:shared_locks",
                                           "provide {\"id\": \"...\", \"kind\": \"mutex|spin\"}");
                    }
                    tdg::ResourceSpec res;
                    res.id = lock["id"].get<std::string>();
                    if (lock.contains("capacity"))
                    {
                        if (!checked_int(lock["capacity"], res.capacity))
                        {
                            return fail_schema("'configuration.shared_locks[].capacity' must be an integer",
                                               "lock:" + res.id, "set capacity to a positive integer");
                        }
                    }
                    if (lock.contains("initial_tokens"))
                    {
                        int init_tok = 0;
                        if (!checked_int(lock["initial_tokens"], init_tok))
                        {
                            return fail_schema("'configuration.shared_locks[].initial_tokens' must be an integer",
                                               "lock:" + res.id, "set initial_tokens to an integer in [0, capacity]");
                        }
                        res.initial_tokens = init_tok;
                    }
                    if (lock.contains("kind"))
                    {
                        if (!lock["kind"].is_string())
                        {
                            return fail_schema("'configuration.shared_locks[].kind' must be a string", "lock:" + res.id,
                                               "use \"mutex\", \"spin\", or \"semaphore\"");
                        }
                        res.raw_kind = lock["kind"].get<std::string>();
                        if (res.raw_kind == "mutex")
                        {
                            res.kind = tdg::LockKind::Mutex;
                        }
                        else if (res.raw_kind == "spin" || res.raw_kind == "spinlock")
                        {
                            res.kind = tdg::LockKind::Spin;
                        }
                        else if (res.raw_kind == "semaphore" || res.raw_kind == "counting_semaphore" ||
                                 res.raw_kind == "sem")
                        {
                            res.kind = tdg::LockKind::Semaphore;
                        }
                        else
                        {
                            res.kind = tdg::LockKind::Unknown;
                        }
                    }
                    else
                    {
                        res.kind = tdg::lock_kind_from_name(res.id);
                        if (res.kind == tdg::LockKind::Unknown && res.capacity > 1)
                        {
                            res.kind = tdg::LockKind::Semaphore;
                        }
                    }
                    graph.shared_locks.push_back(res.id);
                    graph.resources.push_back(std::move(res));
                }
                else
                {
                    return fail_schema("entries in 'configuration.shared_locks' must be strings or objects",
                                       "config:shared_locks", "use string lock names or {id, kind} objects");
                }
            }
        }
        if (cfg.contains("resources"))
        {
            if (!cfg["resources"].is_array())
            {
                return fail_schema("'configuration.resources' must be an array", "config:resources",
                                   "provide resources as an array of {id, kind} objects");
            }
            for (const auto &entry : cfg["resources"])
            {
                if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
                {
                    return fail_schema("each entry in 'configuration.resources' must have string 'id'",
                                       "config:resources", "provide {\"id\": \"...\", \"kind\": \"mutex|spin\"}");
                }
                tdg::ResourceSpec res;
                res.id = entry["id"].get<std::string>();
                if (entry.contains("capacity"))
                {
                    if (!checked_int(entry["capacity"], res.capacity))
                    {
                        return fail_schema("'configuration.resources[].capacity' must be an integer", "lock:" + res.id,
                                           "set capacity to a positive integer");
                    }
                }
                if (entry.contains("initial_tokens"))
                {
                    int init_tok = 0;
                    if (!checked_int(entry["initial_tokens"], init_tok))
                    {
                        return fail_schema("'configuration.resources[].initial_tokens' must be an integer",
                                           "lock:" + res.id, "set initial_tokens to an integer in [0, capacity]");
                    }
                    res.initial_tokens = init_tok;
                }
                if (entry.contains("kind"))
                {
                    if (!entry["kind"].is_string())
                    {
                        return fail_schema("'configuration.resources[].kind' must be a string", "lock:" + res.id,
                                           "use \"mutex\", \"spin\", or \"semaphore\"");
                    }
                    res.raw_kind = entry["kind"].get<std::string>();
                    if (res.raw_kind == "mutex")
                    {
                        res.kind = tdg::LockKind::Mutex;
                    }
                    else if (res.raw_kind == "spin" || res.raw_kind == "spinlock")
                    {
                        res.kind = tdg::LockKind::Spin;
                    }
                    else if (res.raw_kind == "semaphore" || res.raw_kind == "counting_semaphore" ||
                             res.raw_kind == "sem")
                    {
                        res.kind = tdg::LockKind::Semaphore;
                    }
                    else
                    {
                        res.kind = tdg::LockKind::Unknown;
                    }
                }
                else
                {
                    res.kind = tdg::lock_kind_from_name(res.id);
                    if (res.kind == tdg::LockKind::Unknown && res.capacity > 1)
                    {
                        res.kind = tdg::LockKind::Semaphore;
                    }
                }
                graph.shared_locks.push_back(res.id);
                graph.resources.push_back(std::move(res));
            }
        }
        if (cfg.contains("core_policies"))
        {
            const auto &cp = cfg["core_policies"];
            if (cp.is_object())
            {
                for (const auto &[key, val] : cp.items())
                {
                    int core_id = -1;
                    try
                    {
                        std::size_t consumed = 0;
                        core_id = std::stoi(key, &consumed);
                        if (consumed != key.size())
                        {
                            return fail_schema("'configuration.core_policies' keys must be integer core IDs",
                                               "config:core_policies", "use core index keys like \"0\": \"rm\"");
                        }
                    }
                    catch (const std::exception &)
                    {
                        return fail_schema("'configuration.core_policies' keys must be integer core IDs",
                                           "config:core_policies", "use core index keys like \"0\": \"rm\"");
                    }
                    if (!val.is_string())
                    {
                        return fail_schema("'configuration.core_policies' values must be policy strings",
                                           "config:core_policies", "use policy names like \"rm\" or \"edf\"");
                    }
                    const std::string raw = val.get<std::string>();
                    graph.raw_core_policies[core_id] = raw;
                    graph.core_policies[core_id] = tdg::parse_schedule_policy(raw);
                }
            }
            else if (cp.is_array())
            {
                for (const auto &item : cp)
                {
                    if (!item.is_object() || !item.contains("core") || !item.contains("policy") ||
                        !item["policy"].is_string())
                    {
                        return fail_schema("'configuration.core_policies' array items require {core, policy}",
                                           "config:core_policies", "provide {\"core\": 0, \"policy\": \"rm\"}");
                    }
                    int core_id = -1;
                    if (!checked_int(item["core"], core_id))
                    {
                        return fail_schema("'configuration.core_policies[].core' must be an integer",
                                           "config:core_policies", "set core to a valid integer");
                    }
                    const std::string raw = item["policy"].get<std::string>();
                    graph.raw_core_policies[core_id] = raw;
                    graph.core_policies[core_id] = tdg::parse_schedule_policy(raw);
                }
            }
            else
            {
                return fail_schema("'configuration.core_policies' must be an object or array", "config:core_policies",
                                   "provide {\"0\": \"rm\"} or [{\"core\": 0, \"policy\": \"rm\"}]");
            }
        }
        if (cfg.contains("start"))
        {
            if (!cfg["start"].is_array())
            {
                return fail_schema("'configuration.start' must be an array", "config:start",
                                   "provide start bindings as an array");
            }
            for (const auto &entry : cfg["start"])
            {
                tdg::StartBinding binding;
                if (entry.is_string())
                {
                    binding.task = entry.get<std::string>();
                    binding.tokens = 1;
                }
                else if (entry.is_object())
                {
                    if (!entry.contains("task") || !entry["task"].is_string())
                    {
                        return fail_schema("'configuration.start' object must contain string 'task'", "config:start",
                                           "set 'task' to a task ID");
                    }
                    binding.task = entry["task"].get<std::string>();
                    if (entry.contains("tokens"))
                    {
                        if (!checked_int(entry["tokens"], binding.tokens))
                        {
                            return fail_schema("'configuration.start.tokens' must be an integer", "config:start",
                                               "set 'tokens' to a non-negative integer");
                        }
                    }
                }
                else
                {
                    return fail_schema("'configuration.start' entries must be strings or objects", "config:start",
                                       "use task ID strings or {task, tokens} objects");
                }
                graph.start_bindings.push_back(std::move(binding));
            }
        }
        if (cfg.contains("end"))
        {
            if (!cfg["end"].is_array())
            {
                return fail_schema("'configuration.end' must be an array", "config:end",
                                   "provide end task IDs as an array of strings");
            }
            for (const auto &entry : cfg["end"])
            {
                if (!entry.is_string())
                {
                    return fail_schema("'configuration.end' entries must be strings", "config:end",
                                       "use task ID strings");
                }
                graph.end_tasks.push_back(entry.get<std::string>());
            }
        }
        if (cfg.contains("periodic"))
        {
            if (!cfg["periodic"].is_array())
            {
                return fail_schema("'configuration.periodic' must be an array", "config:periodic",
                                   "provide periodic bindings as an array of {task, period}");
            }
            for (const auto &entry : cfg["periodic"])
            {
                if (!entry.is_object() || !entry.contains("task") || !entry["task"].is_string() ||
                    !entry.contains("period"))
                {
                    return fail_schema("'configuration.periodic' entries must be objects with 'task' and 'period'",
                                       "config:periodic", "provide {task, period} objects");
                }
                tdg::PeriodicBinding binding;
                binding.task = entry["task"].get<std::string>();
                if (!checked_int(entry["period"], binding.period))
                {
                    return fail_schema("'configuration.periodic.period' must be an integer", "config:periodic",
                                       "set period to a positive integer");
                }
                if (entry.contains("offset"))
                {
                    if (!checked_int(entry["offset"], binding.offset))
                    {
                        return fail_schema("'configuration.periodic.offset' must be an integer", "config:periodic",
                                           "set offset to a non-negative integer");
                    }
                }
                if (entry.contains("jitter"))
                {
                    if (!checked_int(entry["jitter"], binding.jitter))
                    {
                        return fail_schema("'configuration.periodic.jitter' must be an integer", "config:periodic",
                                           "set jitter to a non-negative integer");
                    }
                }
                if (entry.contains("sporadic"))
                {
                    if (!entry["sporadic"].is_boolean())
                    {
                        return fail_schema("'configuration.periodic.sporadic' must be a boolean", "config:periodic",
                                           "set sporadic to true or false");
                    }
                    binding.sporadic = entry["sporadic"].get<bool>();
                }
                graph.periodic_bindings.push_back(std::move(binding));
            }
        }
        if (cfg.contains("sporadic"))
        {
            if (!cfg["sporadic"].is_array())
            {
                return fail_schema("'configuration.sporadic' must be an array", "config:sporadic",
                                   "provide sporadic bindings as an array of {task, min_inter_arrival}");
            }
            for (const auto &entry : cfg["sporadic"])
            {
                if (!entry.is_object() || !entry.contains("task") || !entry["task"].is_string())
                {
                    return fail_schema(
                        "'configuration.sporadic' entries must be objects with 'task' and 'min_inter_arrival'",
                        "config:sporadic", "provide {task, min_inter_arrival} objects");
                }
                tdg::PeriodicBinding binding;
                binding.task = entry["task"].get<std::string>();
                binding.sporadic = true;
                if (entry.contains("min_inter_arrival"))
                {
                    if (!checked_int(entry["min_inter_arrival"], binding.period))
                    {
                        return fail_schema("'configuration.sporadic.min_inter_arrival' must be an integer",
                                           "config:sporadic", "set min_inter_arrival to a positive integer");
                    }
                }
                else if (entry.contains("period"))
                {
                    if (!checked_int(entry["period"], binding.period))
                    {
                        return fail_schema("'configuration.sporadic.period' must be an integer", "config:sporadic",
                                           "set period to a positive integer");
                    }
                }
                else
                {
                    return fail_schema("'configuration.sporadic' entries require 'min_inter_arrival' or 'period'",
                                       "config:sporadic", "provide {task, min_inter_arrival}");
                }
                if (entry.contains("offset"))
                {
                    if (!checked_int(entry["offset"], binding.offset))
                    {
                        return fail_schema("'configuration.sporadic.offset' must be an integer", "config:sporadic",
                                           "set offset to a non-negative integer");
                    }
                }
                if (entry.contains("jitter"))
                {
                    if (!checked_int(entry["jitter"], binding.jitter))
                    {
                        return fail_schema("'configuration.sporadic.jitter' must be an integer", "config:sporadic",
                                           "set jitter to a non-negative integer");
                    }
                }
                graph.periodic_bindings.push_back(std::move(binding));
            }
        }
    }

    if (root.contains("nodes"))
    {
        if (!root["nodes"].is_array())
        {
            return fail_schema("'nodes' must be an array", "config:nodes", "provide nodes as an array");
        }
        for (const auto &node_json : root["nodes"])
        {
            if (!node_json.is_object())
            {
                return fail_schema("each entry in 'nodes' must be a JSON object", "config:nodes",
                                   "represent each node as a JSON object");
            }
            if (!node_json.contains("id") || !node_json["id"].is_string())
            {
                return fail_schema("each node must have a string 'id'", "config:nodes",
                                   "add a string 'id' field to every node");
            }
            const std::string id = node_json["id"].get<std::string>();
            if (!node_json.contains("type") || !node_json["type"].is_string())
            {
                return fail_schema("node '" + id + "' must have a string 'type'", "node:" + id,
                                   "add \"type\": \"task\" | \"fork\" | \"join\" | \"empty\"");
            }
            const std::string type = node_json["type"].get<std::string>();

            std::vector<tdg::TimeSegment> parsed_time;
            if (node_json.contains("time"))
            {
                if (!node_json["time"].is_array())
                {
                    return fail_schema("node '" + id + "' field 'time' must be an array", "node:" + id,
                                       "represent 'time' as an array of [min, max] pairs");
                }
                for (const auto &seg_json : node_json["time"])
                {
                    tdg::TimeSegment seg;
                    if (seg_json.is_array())
                    {
                        if (seg_json.size() < 2 || seg_json.size() > 3)
                        {
                            return fail_schema("node '" + id +
                                                   "' time interval must be [min, max] or [min, max, preemptible]",
                                               "node:" + id, "use [min, max] integer arrays");
                        }
                        if (!checked_int(seg_json[0], seg.min) || !checked_int(seg_json[1], seg.max))
                        {
                            return fail_schema("node '" + id + "' time interval endpoints must be integers",
                                               "node:" + id, "use integer [min, max] bounds");
                        }
                        if (seg_json.size() == 3)
                        {
                            if (!seg_json[2].is_boolean())
                            {
                                return fail_schema("node '" + id + "' segment preemptible flag must be a boolean",
                                                   "node:" + id, "use true or false for segment preemptible");
                            }
                            seg.preemptible = seg_json[2].get<bool>();
                        }
                    }
                    else if (seg_json.is_object())
                    {
                        if (!seg_json.contains("min") || !seg_json.contains("max") ||
                            !checked_int(seg_json["min"], seg.min) || !checked_int(seg_json["max"], seg.max))
                        {
                            return fail_schema("node '" + id + "' time object must have integer 'min' and 'max'",
                                               "node:" + id, "use {\"min\": a, \"max\": b}");
                        }
                        if (seg_json.contains("preemptible"))
                        {
                            if (!seg_json["preemptible"].is_boolean())
                            {
                                return fail_schema("node '" + id + "' segment preemptible flag must be a boolean",
                                                   "node:" + id, "use true or false for segment preemptible");
                            }
                            seg.preemptible = seg_json["preemptible"].get<bool>();
                        }
                        if (seg_json.contains("priority"))
                        {
                            int seg_prio = 0;
                            if (!checked_int(seg_json["priority"], seg_prio))
                            {
                                return fail_schema("node '" + id + "' segment priority must be an integer",
                                                   "node:" + id, "use integer for segment priority");
                            }
                            seg.priority = seg_prio;
                        }
                    }
                    else
                    {
                        return fail_schema("node '" + id + "' time interval must be [min, max] or {min, max}",
                                           "node:" + id, "use [min, max] integer arrays");
                    }
                    parsed_time.push_back(seg);
                }
            }

            std::vector<std::string> parsed_locks;
            if (node_json.contains("locks"))
            {
                if (!node_json["locks"].is_array())
                {
                    return fail_schema("node '" + id + "' field 'locks' must be an array", "node:" + id,
                                       "provide locks as an array of strings");
                }
                for (const auto &lk : node_json["locks"])
                {
                    if (!lk.is_string())
                    {
                        return fail_schema("node '" + id + "' lock names must be strings", "node:" + id,
                                           "use string lock names");
                    }
                    parsed_locks.push_back(lk.get<std::string>());
                }
            }

            if (type == "task")
            {
                tdg::TaskSpec task;
                task.id = id;
                task.time = std::move(parsed_time);
                task.locks = std::move(parsed_locks);

                if (node_json.contains("core"))
                {
                    if (!checked_int(node_json["core"], task.core))
                    {
                        return fail_schema("node '" + id + "' field 'core' must be an integer", "task:" + id,
                                           "set core to a valid integer");
                    }
                    task.has_core = true;
                }
                if (node_json.contains("priority"))
                {
                    if (!checked_int(node_json["priority"], task.priority))
                    {
                        return fail_schema("node '" + id + "' field 'priority' must be an integer", "task:" + id,
                                           "set priority to an integer");
                    }
                    task.has_priority = true;
                }
                if (node_json.contains("deadline") || node_json.contains("relative_deadline"))
                {
                    int dl = 0;
                    int rdl = 0;
                    if (node_json.contains("deadline"))
                    {
                        if (!checked_int(node_json["deadline"], dl))
                        {
                            return fail_schema("node '" + id + "' field 'deadline' must be an integer", "task:" + id,
                                               "set deadline to a non-negative integer");
                        }
                    }
                    if (node_json.contains("relative_deadline"))
                    {
                        if (!checked_int(node_json["relative_deadline"], rdl))
                        {
                            return fail_schema("node '" + id + "' field 'relative_deadline' must be an integer",
                                               "task:" + id, "set relative_deadline to a non-negative integer");
                        }
                    }
                    if (node_json.contains("deadline") && node_json.contains("relative_deadline") && dl != rdl)
                    {
                        return fail_schema("node '" + id + "' specifies conflicting 'deadline' and 'relative_deadline'",
                                           "task:" + id, "specify only relative_deadline (or matching values)");
                    }
                    task.deadline = node_json.contains("relative_deadline") ? rdl : dl;
                    task.has_deadline = true;
                }
                if (node_json.contains("preemption_cost") || node_json.contains("recovery_cost"))
                {
                    int pc = 0;
                    int rc = 0;
                    if (node_json.contains("preemption_cost") && !checked_int(node_json["preemption_cost"], pc))
                    {
                        return fail_schema("node '" + id + "' field 'preemption_cost' must be an integer", "task:" + id,
                                           "set preemption_cost to a non-negative integer");
                    }
                    if (node_json.contains("recovery_cost") && !checked_int(node_json["recovery_cost"], rc))
                    {
                        return fail_schema("node '" + id + "' field 'recovery_cost' must be an integer", "task:" + id,
                                           "set recovery_cost to a non-negative integer");
                    }
                    if (node_json.contains("preemption_cost") && node_json.contains("recovery_cost") && pc != rc)
                    {
                        return fail_schema(
                            "node '" + id + "' specifies conflicting 'preemption_cost' and 'recovery_cost'",
                            "task:" + id, "specify only preemption_cost (or matching values)");
                    }
                    task.preemption_cost = node_json.contains("preemption_cost") ? pc : rc;
                }
                if (node_json.contains("max_response_jitter") || node_json.contains("max_jitter"))
                {
                    int mj1 = 0;
                    int mj2 = 0;
                    if (node_json.contains("max_response_jitter") &&
                        !checked_int(node_json["max_response_jitter"], mj1))
                    {
                        return fail_schema("node '" + id + "' field 'max_response_jitter' must be an integer",
                                           "task:" + id, "set max_response_jitter to a non-negative integer");
                    }
                    if (node_json.contains("max_jitter") && !checked_int(node_json["max_jitter"], mj2))
                    {
                        return fail_schema("node '" + id + "' field 'max_jitter' must be an integer", "task:" + id,
                                           "set max_jitter to a non-negative integer");
                    }
                    if (node_json.contains("max_response_jitter") && node_json.contains("max_jitter") && mj1 != mj2)
                    {
                        return fail_schema(
                            "node '" + id + "' specifies conflicting 'max_response_jitter' and 'max_jitter'",
                            "task:" + id, "specify only max_response_jitter");
                    }
                    task.max_response_jitter = node_json.contains("max_response_jitter") ? mj1 : mj2;
                }
                if (node_json.contains("max_suspension") || node_json.contains("max_suspension_threshold"))
                {
                    double ms1 = 0.0;
                    double ms2 = 0.0;
                    if (node_json.contains("max_suspension"))
                    {
                        const auto &j = node_json["max_suspension"];
                        if (j.is_boolean() || !j.is_number())
                        {
                            return fail_schema("node '" + id + "' field 'max_suspension' must be a number",
                                               "task:" + id, "set max_suspension to a non-negative number");
                        }
                        ms1 = j.get<double>();
                    }
                    if (node_json.contains("max_suspension_threshold"))
                    {
                        const auto &j = node_json["max_suspension_threshold"];
                        if (j.is_boolean() || !j.is_number())
                        {
                            return fail_schema("node '" + id + "' field 'max_suspension_threshold' must be a number",
                                               "task:" + id, "set max_suspension_threshold to a non-negative number");
                        }
                        ms2 = j.get<double>();
                    }
                    if (node_json.contains("max_suspension") && node_json.contains("max_suspension_threshold") &&
                        std::fabs(ms1 - ms2) > 1e-12)
                    {
                        return fail_schema(
                            "node '" + id + "' specifies conflicting 'max_suspension' and 'max_suspension_threshold'",
                            "task:" + id, "specify only max_suspension (or matching values)");
                    }
                    task.max_suspension = node_json.contains("max_suspension") ? ms1 : ms2;
                }
                if (node_json.contains("overrun_policy"))
                {
                    if (!node_json["overrun_policy"].is_string())
                    {
                        return fail_schema("node '" + id + "' field 'overrun_policy' must be a string", "task:" + id,
                                           "set overrun_policy to \"drop\", \"queue\", or \"abort\"");
                    }
                    task.raw_overrun_policy = node_json["overrun_policy"].get<std::string>();
                    task.overrun_policy = tdg::parse_overrun_policy(task.raw_overrun_policy);
                }
                if (node_json.contains("queue_depth"))
                {
                    int qd = 0;
                    if (!checked_int(node_json["queue_depth"], qd))
                    {
                        return fail_schema("node '" + id + "' field 'queue_depth' must be an integer", "task:" + id,
                                           "set queue_depth to a positive integer");
                    }
                    task.queue_depth = qd;
                }
                if (node_json.contains("segments"))
                {
                    if (!node_json["segments"].is_array())
                    {
                        return fail_schema("node '" + id + "' field 'segments' must be an array", "task:" + id,
                                           "provide explicit task steps as an array of segment objects");
                    }
                    for (const auto &step_json : node_json["segments"])
                    {
                        if (!step_json.is_object())
                        {
                            return fail_schema("node '" + id + "' entries in 'segments' must be objects", "task:" + id,
                                               "use {\"kind\": \"compute|suspend|acquire|release\", ...}");
                        }
                        tdg::TaskSegment step;
                        const char *kind_key = step_json.contains("kind")
                                                   ? "kind"
                                                   : (step_json.contains("type") ? "type" : nullptr);
                        if (kind_key != nullptr)
                        {
                            if (!step_json[kind_key].is_string())
                            {
                                return fail_schema("node '" + id + "' segment 'kind' must be a string", "task:" + id,
                                                   "use \"compute\", \"suspend\", \"acquire\", or \"release\"");
                            }
                            step.raw_kind = step_json[kind_key].get<std::string>();
                            if (step.raw_kind == "compute" || step.raw_kind == "exec")
                            {
                                step.kind = tdg::SegmentKind::Compute;
                            }
                            else if (step.raw_kind == "suspend" || step.raw_kind == "io" || step.raw_kind == "wait" ||
                                     step.raw_kind == "sleep")
                            {
                                step.kind = tdg::SegmentKind::Suspend;
                            }
                            else if (step.raw_kind == "acquire" || step.raw_kind == "lock")
                            {
                                step.kind = tdg::SegmentKind::Acquire;
                            }
                            else if (step.raw_kind == "release" || step.raw_kind == "unlock")
                            {
                                step.kind = tdg::SegmentKind::Release;
                            }
                            else
                            {
                                step.kind = tdg::SegmentKind::Unknown;
                            }
                        }
                        else if (step_json.contains("min") || step_json.contains("max") || step_json.contains("time"))
                        {
                            step.kind = tdg::SegmentKind::Compute;
                            step.raw_kind = "compute";
                        }
                        else
                        {
                            return fail_schema("node '" + id + "' segment requires 'kind'", "task:" + id,
                                               "use \"compute\", \"suspend\", \"acquire\", or \"release\"");
                        }

                        if (step.kind == tdg::SegmentKind::Compute || step.kind == tdg::SegmentKind::Suspend)
                        {
                            if (step_json.contains("time"))
                            {
                                const auto &tarr = step_json["time"];
                                if (!tarr.is_array() || tarr.size() != 2 || !checked_int(tarr[0], step.min) ||
                                    !checked_int(tarr[1], step.max))
                                {
                                    return fail_schema("node '" + id + "' segment 'time' must be [min, max] integers",
                                                       "task:" + id, "use [min, max] integer bounds");
                                }
                            }
                            else if (step_json.contains("min") && step_json.contains("max"))
                            {
                                if (!checked_int(step_json["min"], step.min) ||
                                    !checked_int(step_json["max"], step.max))
                                {
                                    return fail_schema("node '" + id + "' segment 'min' and 'max' must be integers",
                                                       "task:" + id, "use integer min/max bounds");
                                }
                            }
                            else
                            {
                                return fail_schema("node '" + id + "' timed segment requires 'min'/'max' or 'time'",
                                                   "task:" + id, "provide {\"min\": a, \"max\": b} or {\"time\": [a, b]}");
                            }
                            if (step.kind == tdg::SegmentKind::Compute)
                            {
                                if (step_json.contains("preemptible"))
                                {
                                    if (!step_json["preemptible"].is_boolean())
                                    {
                                        return fail_schema("node '" + id + "' segment 'preemptible' must be boolean",
                                                           "task:" + id, "set preemptible to true or false");
                                    }
                                    step.preemptible = step_json["preemptible"].get<bool>();
                                }
                                if (step_json.contains("priority"))
                                {
                                    int sp = 0;
                                    if (!checked_int(step_json["priority"], sp))
                                    {
                                        return fail_schema("node '" + id + "' segment 'priority' must be integer",
                                                           "task:" + id, "set priority to an integer");
                                    }
                                    step.priority = sp;
                                }
                            }
                        }
                        else if (step.kind == tdg::SegmentKind::Acquire || step.kind == tdg::SegmentKind::Release)
                        {
                            const char *lk_key = step_json.contains("lock")
                                                     ? "lock"
                                                     : (step_json.contains("resource") ? "resource" : nullptr);
                            if (lk_key == nullptr || !step_json[lk_key].is_string())
                            {
                                return fail_schema("node '" + id + "' acquire/release segment requires string 'lock'",
                                                   "task:" + id, "provide {\"kind\": \"acquire\", \"lock\": \"...\"}");
                            }
                            step.lock = step_json[lk_key].get<std::string>();
                            if (step.kind == tdg::SegmentKind::Acquire && step_json.contains("priority"))
                            {
                                int sp = 0;
                                if (!checked_int(step_json["priority"], sp))
                                {
                                    return fail_schema("node '" + id + "' acquire segment 'priority' must be integer",
                                                       "task:" + id, "set priority to an integer");
                                }
                                step.priority = sp;
                            }
                        }
                        task.segments.push_back(std::move(step));
                    }
                }
                if (node_json.contains("allowed_cores"))
                {
                    if (!node_json["allowed_cores"].is_array())
                    {
                        return fail_schema("node '" + id + "' field 'allowed_cores' must be an array", "task:" + id,
                                           "provide allowed_cores as an integer array");
                    }
                    task.has_allowed_cores = true;
                    for (const auto &ac : node_json["allowed_cores"])
                    {
                        int c = 0;
                        if (!checked_int(ac, c))
                        {
                            return fail_schema("node '" + id + "' allowed_cores entries must be integers", "task:" + id,
                                               "use integer core indices");
                        }
                        task.allowed_cores.push_back(c);
                    }
                    if (!task.has_core && !task.allowed_cores.empty())
                    {
                        task.core = task.allowed_cores.front();
                    }
                }
                if (node_json.contains("wcet_kind"))
                {
                    if (!node_json["wcet_kind"].is_string())
                    {
                        return fail_schema("node '" + id + "' field 'wcet_kind' must be a string", "task:" + id,
                                           "set wcet_kind to a string");
                    }
                    task.wcet.kind = node_json["wcet_kind"].get<std::string>();
                }
                if (node_json.contains("wcet_method"))
                {
                    if (!node_json["wcet_method"].is_string())
                    {
                        return fail_schema("node '" + id + "' field 'wcet_method' must be a string", "task:" + id,
                                           "set wcet_method to a string");
                    }
                    task.wcet.method = node_json["wcet_method"].get<std::string>();
                }
                if (node_json.contains("wcet_artifact"))
                {
                    if (!node_json["wcet_artifact"].is_string())
                    {
                        return fail_schema("node '" + id + "' field 'wcet_artifact' must be a string", "task:" + id,
                                           "set wcet_artifact to a string");
                    }
                    task.wcet.artifact = node_json["wcet_artifact"].get<std::string>();
                }
                if (node_json.contains("preemptible"))
                {
                    if (!node_json["preemptible"].is_boolean())
                    {
                        return fail_schema("node '" + id + "' field 'preemptible' must be a boolean", "task:" + id,
                                           "set preemptible to true or false");
                    }
                    task.preemptible = node_json["preemptible"].get<bool>();
                }
                const char *join_key =
                    node_json.contains("join_policy") ? "join_policy" : (node_json.contains("join") ? "join" : nullptr);
                if (join_key != nullptr)
                {
                    if (!node_json[join_key].is_string())
                    {
                        return fail_schema("node '" + id + "' field '" + join_key + "' must be a string", "task:" + id,
                                           "set join_policy to \"or\" or \"and\"");
                    }
                    const std::string jp = node_json[join_key].get<std::string>();
                    if (jp == "and" || jp == "all")
                    {
                        task.join_policy = tdg::JoinPolicy::And;
                    }
                    else if (jp == "or" || jp == "any")
                    {
                        task.join_policy = tdg::JoinPolicy::Or;
                    }
                    else
                    {
                        return fail_schema("node '" + id + "' unknown join_policy: '" + jp + "'", "task:" + id,
                                           "use \"or\" (any) or \"and\" (all)");
                    }
                }

                graph.add_task(std::move(task));
            }
            else
            {
                tdg::SyncNodeSpec sync;
                sync.id = id;
                sync.raw_type = type;
                if (type == "fork")
                {
                    sync.kind = tdg::SyncNodeSpec::Kind::Fork;
                }
                else if (type == "join")
                {
                    sync.kind = tdg::SyncNodeSpec::Kind::Join;
                }
                else if (type == "empty")
                {
                    sync.kind = tdg::SyncNodeSpec::Kind::Empty;
                }
                else
                {
                    sync.kind = tdg::SyncNodeSpec::Kind::Unknown;
                }
                sync.locks = std::move(parsed_locks);
                sync.parsed_time_count = parsed_time.size();
                if (!parsed_time.empty())
                {
                    sync.time = parsed_time.front();
                }
                if (node_json.contains("core"))
                {
                    if (!checked_int(node_json["core"], sync.core))
                    {
                        return fail_schema("node '" + id + "' field 'core' must be an integer", "node:" + id,
                                           "set core to an integer");
                    }
                    sync.has_core = true;
                }
                if (node_json.contains("priority"))
                {
                    if (!checked_int(node_json["priority"], sync.priority))
                    {
                        return fail_schema("node '" + id + "' field 'priority' must be an integer", "node:" + id,
                                           "set priority to an integer");
                    }
                    sync.has_priority = true;
                }
                graph.add_sync(std::move(sync));
            }
        }
    }

    if (root.contains("edges"))
    {
        if (!root["edges"].is_array())
        {
            return fail_schema("'edges' must be an array", "config:edges", "provide edges as an array");
        }
        for (const auto &edge_json : root["edges"])
        {
            if (!edge_json.is_object() || !edge_json.contains("source") || !edge_json["source"].is_string() ||
                !edge_json.contains("target") || !edge_json["target"].is_string())
            {
                return fail_schema("each edge must have string 'source' and 'target'", "config:edges",
                                   "provide {source, target} edge objects");
            }
            tdg::EdgeSpec edge;
            edge.source = edge_json["source"].get<std::string>();
            edge.target = edge_json["target"].get<std::string>();
            if (edge_json.contains("label") && edge_json["label"].is_string())
            {
                edge.label = edge_json["label"].get<std::string>();
            }
            if (edge_json.contains("style") && edge_json["style"].is_string())
            {
                edge.style = edge_json["style"].get<std::string>();
            }
            if (edge_json.contains("kind"))
            {
                if (!edge_json["kind"].is_string())
                {
                    return fail_schema("edge '" + edge.source + " -> " + edge.target + "' kind must be a string",
                                       "edge:" + edge.source + "->" + edge.target, "use \"precedence\" or \"branch\"");
                }
                edge.raw_kind = edge_json["kind"].get<std::string>();
                if (edge.raw_kind == "branch" || edge.raw_kind == "xor" || edge.raw_kind == "choice")
                {
                    edge.kind = tdg::EdgeKind::Branch;
                }
                else if (edge.raw_kind == "precedence" || edge.raw_kind == "and" || edge.raw_kind == "default")
                {
                    edge.kind = tdg::EdgeKind::Precedence;
                }
                else
                {
                    return fail_schema("unknown edge kind '" + edge.raw_kind + "'",
                                       "edge:" + edge.source + "->" + edge.target, "use \"precedence\" or \"branch\"");
                }
            }
            graph.edges.push_back(std::move(edge));
        }
    }

    const auto parse_chains_array = [&](const nlohmann::json &chains_json) -> Result<void> {
        if (!chains_json.is_array())
        {
            return Result<void>::failure("'chains' must be an array");
        }
        for (const auto &item : chains_json)
        {
            if (!item.is_object() || !item.contains("id") || !item["id"].is_string() || !item.contains("tasks") ||
                !item["tasks"].is_array())
            {
                return Result<void>::failure("each chain must be an object with string 'id' and array 'tasks'");
            }
            tdg::EndToEndChain chain;
            chain.id = item["id"].get<std::string>();
            for (const auto &t : item["tasks"])
            {
                if (!t.is_string())
                {
                    return Result<void>::failure("chain '" + chain.id + "' tasks must be task ID strings");
                }
                chain.tasks.push_back(t.get<std::string>());
            }
            if (item.contains("deadline"))
            {
                if (!checked_int(item["deadline"], chain.deadline))
                {
                    return Result<void>::failure("chain '" + chain.id + "' deadline must be an integer");
                }
                chain.has_deadline = true;
            }
            graph.chains.push_back(std::move(chain));
        }
        return Result<void>::success();
    };
    if (root.contains("configuration") && root["configuration"].is_object() && root["configuration"].contains("chains"))
    {
        const auto r = parse_chains_array(root["configuration"]["chains"]);
        if (!r)
        {
            return fail_schema(r.error(), "config:chains", "provide chains as [{id, tasks, deadline}]");
        }
    }
    if (root.contains("chains"))
    {
        const auto r = parse_chains_array(root["chains"]);
        if (!r)
        {
            return fail_schema(r.error(), "config:chains", "provide chains as [{id, tasks, deadline}]");
        }
    }

    if (options.policy_override.has_value())
    {
        graph.policy = *options.policy_override;
        graph.has_policy = true;
        graph.raw_policy = tdg::to_string(*options.policy_override);
        graph.core_policies.clear();
        graph.raw_core_policies.clear();
    }

    if (options.validate)
    {
        const tdg::ValidationResult validation = tdg::validate_graph(graph, options.allow_pending_time, diagnostics);
        if (!validation.success)
        {
            return Result<tdg::Graph>::failure(validation.errors.empty() ? "Validation failed"
                                                                         : validation.errors.front());
        }
    }

    return Result<tdg::Graph>::success(std::move(graph));
}

Result<tdg::Graph> read_tdg_json_file(const std::string &path, const TdgReadOptions &options, Diagnostics *diagnostics)
{
    std::ifstream in(path);
    if (!in.is_open())
    {
        spdlog::error("[JSON] Failed to open file: {}", path);
        const std::string msg = "Failed to open file: " + path;
        emit_syntax_error(diagnostics, "E-SYN-002", msg, "file:" + path, SourceLocation{path, 0, 0, 0},
                          "check that the input file exists and is readable");
        return Result<tdg::Graph>::failure(msg);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return read_tdg_json_string(ss.str(), path, options, diagnostics);
}

} // namespace ptpn::io
