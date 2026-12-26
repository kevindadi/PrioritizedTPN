// ============================================================================
// Module: io/tdg_json_reader.cpp
// Role:   Parses TDG JSON documents into `tdg::Graph`, enforcing strict field
//         types, alias consistency, misplaced-field rejection, numeric edge
//         label/delay agreement, and pre-override scheduling policy validation.
// Invariants:
//   - Every schema/type violation emits `E-VAL-033`; syntax errors emit
//     `E-SYN-001` with byte-accurate line/column; open failures emit `E-SYN-002`.
//   - `try_parse_numeric_interval_label` mirrors `lower/lower.cpp`'s
//     `parse_edge_interval` (single-value `[5]`, `inf`/`infinity`, and open
//     endpoints `(` / `)` projected to effective closed-integer bounds
//     `[e + 1, l - 1]` in 64-bit arithmetic).
//   - Raw `policy`, `core_policies`, and `cores[].policy` are validated before
//     `options.policy_override` replaces/clears them.
// ============================================================================

#include "io/tdg_json_reader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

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

bool checked_double(const nlohmann::json &j, double &out)
{
    if (j.is_boolean() || !j.is_number())
    {
        return false;
    }
    out = j.get<double>();
    return true;
}

bool parse_core_id_key(std::string_view key, int &out)
{
    if (key.empty())
    {
        return false;
    }
    bool neg = false;
    std::size_t pos = 0;
    if (key[0] == '-')
    {
        neg = true;
        pos = 1;
        if (pos >= key.size() || key[pos] == '0')
        {
            return false; // Reject "-" and "-0" and "-01"
        }
    }
    else if (key.size() > 1 && key[0] == '0')
    {
        return false; // Reject non-canonical leading zeros like "00" or "01"
    }
    long long acc = 0;
    const long long limit = neg ? static_cast<long long>(std::numeric_limits<int>::max()) + 1LL
                                : static_cast<long long>(std::numeric_limits<int>::max());
    for (std::size_t i = pos; i < key.size(); ++i)
    {
        const char ch = key[i];
        if (ch < '0' || ch > '9')
        {
            return false;
        }
        acc = acc * 10 + (ch - '0');
        if (acc > limit)
        {
            return false;
        }
    }
    out = neg ? static_cast<int>(-acc) : static_cast<int>(acc);
    return true;
}

/// Parsed numeric interval edge label aligned with `lower.cpp::parse_edge_interval`.
struct ParsedIntervalLabel
{
    std::int64_t eff_lo = 0;
    std::int64_t eff_hi = 0;
    bool lo_inf = false;
    bool hi_inf = false;
};

/// Parses a single interval endpoint token: signed 64-bit decimal integer or
/// infinity marker (`inf`, `+inf`, `infinity`, `+infinity`, `∞`, `*`).
bool parse_interval_bound(std::string_view token, std::int64_t &out, bool &is_inf)
{
    while (!token.empty() && (token.front() == ' ' || token.front() == '\t' || token.front() == '\r' ||
                              token.front() == '\n'))
    {
        token.remove_prefix(1);
    }
    while (!token.empty() &&
           (token.back() == ' ' || token.back() == '\t' || token.back() == '\r' || token.back() == '\n'))
    {
        token.remove_suffix(1);
    }
    if (token.empty())
    {
        return false;
    }
    if (token == "∞" || token == "*")
    {
        is_inf = true;
        out = 0;
        return true;
    }
    std::string lower;
    lower.reserve(token.size());
    for (unsigned char ch : token)
    {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lower == "inf" || lower == "+inf" || lower == "infinity" || lower == "+infinity")
    {
        is_inf = true;
        out = 0;
        return true;
    }

    bool neg = false;
    std::size_t pos = 0;
    if (token[0] == '-' || token[0] == '+')
    {
        neg = (token[0] == '-');
        pos = 1;
    }
    if (pos >= token.size())
    {
        return false;
    }
    // Bound magnitude well within int64_t so open-endpoint +/-1 never overflows.
    constexpr std::uint64_t kMaxMag = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 2);
    std::uint64_t acc = 0;
    for (std::size_t i = pos; i < token.size(); ++i)
    {
        const char ch = token[i];
        if (ch < '0' || ch > '9')
        {
            return false;
        }
        if (acc > (kMaxMag - static_cast<std::uint64_t>(ch - '0')) / 10ULL)
        {
            return false;
        }
        acc = acc * 10ULL + static_cast<std::uint64_t>(ch - '0');
    }
    is_inf = false;
    out = neg ? -static_cast<std::int64_t>(acc) : static_cast<std::int64_t>(acc);
    return true;
}

/// Attempts to parse `label` as a numeric timing interval (`"5"`, `"[5]"`,
/// `"[a, b]"`, `"(a, b]"`, `"[a, inf)"`, `"[a, infinity]"`, etc.) and computes
/// its effective closed-integer endpoints `[e + left_open, l - right_open]`
/// matching `petri::TimeInterval` and `lower.cpp::parse_edge_interval`.
bool try_parse_numeric_interval_label(std::string_view label, ParsedIntervalLabel &out)
{
    const auto trim = [](std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        {
            s.remove_prefix(1);
        }
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        {
            s.remove_suffix(1);
        }
        return s;
    };
    std::string_view s = trim(label);
    bool left_open = false;
    bool right_open = false;
    if (s.size() >= 2 && (s.front() == '[' || s.front() == '(') && (s.back() == ']' || s.back() == ')'))
    {
        left_open = (s.front() == '(');
        right_open = (s.back() == ')');
        s = trim(s.substr(1, s.size() - 2));
    }
    if (s.empty())
    {
        return false;
    }

    std::int64_t lo = 0;
    std::int64_t hi = 0;
    bool lo_inf = false;
    bool hi_inf = false;
    const std::size_t comma = s.find(',');
    if (comma == std::string_view::npos)
    {
        if (!parse_interval_bound(s, lo, lo_inf))
        {
            return false;
        }
        hi = lo;
        hi_inf = lo_inf;
    }
    else
    {
        if (!parse_interval_bound(s.substr(0, comma), lo, lo_inf) ||
            !parse_interval_bound(s.substr(comma + 1), hi, hi_inf))
        {
            return false;
        }
    }

    out.lo_inf = lo_inf;
    out.hi_inf = hi_inf;
    out.eff_lo = lo_inf ? 0 : (left_open ? lo + 1 : lo);
    out.eff_hi = hi_inf ? 0 : (right_open ? hi - 1 : hi);
    return true;
}

/// Normalizes an explicit segment kind/type string into `tdg::SegmentKind`.
tdg::SegmentKind parse_segment_kind(std::string_view raw) noexcept
{
    if (raw == "compute" || raw == "exec")
    {
        return tdg::SegmentKind::Compute;
    }
    if (raw == "suspend" || raw == "io" || raw == "wait" || raw == "sleep")
    {
        return tdg::SegmentKind::Suspend;
    }
    if (raw == "acquire" || raw == "lock")
    {
        return tdg::SegmentKind::Acquire;
    }
    if (raw == "release" || raw == "unlock")
    {
        return tdg::SegmentKind::Release;
    }
    return tdg::SegmentKind::Unknown;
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

    bool has_explicit_num_cpus = false;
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
            has_explicit_num_cpus = true;
        }
        if (cfg.contains("cores_per_cpu"))
        {
            if (!checked_int(cfg["cores_per_cpu"], graph.platform.cores_per_cpu))
            {
                return fail_schema("'configuration.cores_per_cpu' must be an integer", "config:cores_per_cpu",
                                   "set cores_per_cpu to a positive integer");
            }
        }
        if (cfg.contains("cores"))
        {
            if (!cfg["cores"].is_array())
            {
                return fail_schema("'configuration.cores' must be an array", "config:cores",
                                   "provide heterogeneous core descriptors as [{id, type, speed, ...}]");
            }
            int inferred_max_core = -1;
            int next_default_id = 0;
            for (const auto &cjson : cfg["cores"])
            {
                if (!cjson.is_object())
                {
                    return fail_schema("each entry in 'configuration.cores' must be an object", "config:cores",
                                       "provide {id, type, speed} objects");
                }
                tdg::CoreSpec cs;
                if (cjson.contains("id"))
                {
                    if (!checked_int(cjson["id"], cs.id))
                    {
                        return fail_schema("'configuration.cores[].id' must be an integer", "config:cores",
                                           "set core id to a non-negative integer");
                    }
                    if (cs.id == std::numeric_limits<int>::max())
                    {
                        return fail_schema("'configuration.cores[].id' exceeds maximum supported core ID",
                                           "config:cores", "use a smaller non-negative core id");
                    }
                }
                else
                {
                    if (next_default_id == std::numeric_limits<int>::max())
                    {
                        return fail_schema("too many entries in 'configuration.cores'", "config:cores",
                                           "use fewer cores");
                    }
                    cs.id = next_default_id;
                }
                next_default_id = std::max(next_default_id, cs.id + 1);
                inferred_max_core = std::max(inferred_max_core, cs.id);
                if (cjson.contains("type"))
                {
                    if (!cjson["type"].is_string())
                    {
                        return fail_schema("'configuration.cores[].type' must be a string", "config:cores",
                                           "set core type to a string like \"big\" or \"little\"");
                    }
                    cs.type = cjson["type"].get<std::string>();
                }
                if (cjson.contains("speed") || cjson.contains("speed_factor"))
                {
                    double s1 = 1.0;
                    double s2 = 1.0;
                    if (cjson.contains("speed") && !checked_double(cjson["speed"], s1))
                    {
                        return fail_schema("'configuration.cores[].speed' must be a number", "config:cores",
                                           "set speed to a positive finite number");
                    }
                    if (cjson.contains("speed_factor") && !checked_double(cjson["speed_factor"], s2))
                    {
                        return fail_schema("'configuration.cores[].speed_factor' must be a number", "config:cores",
                                           "set speed_factor to a positive finite number");
                    }
                    if (cjson.contains("speed") && cjson.contains("speed_factor") && std::fabs(s1 - s2) > 1e-12)
                    {
                        return fail_schema("'configuration.cores[].speed' and 'speed_factor' disagree",
                                           "config:cores", "specify only speed (or matching values)");
                    }
                    cs.speed = cjson.contains("speed") ? s1 : s2;
                }
                if (cjson.contains("capacity") || cjson.contains("cores_per_cpu"))
                {
                    int c1 = 1;
                    int c2 = 1;
                    if (cjson.contains("capacity") && !checked_int(cjson["capacity"], c1))
                    {
                        return fail_schema("'configuration.cores[].capacity' must be an integer", "config:cores",
                                           "set capacity to a positive integer");
                    }
                    if (cjson.contains("cores_per_cpu") && !checked_int(cjson["cores_per_cpu"], c2))
                    {
                        return fail_schema("'configuration.cores[].cores_per_cpu' must be an integer", "config:cores",
                                           "set cores_per_cpu to a positive integer");
                    }
                    if (cjson.contains("capacity") && cjson.contains("cores_per_cpu") && c1 != c2)
                    {
                        return fail_schema("'configuration.cores[].capacity' and 'cores_per_cpu' disagree",
                                           "config:cores", "specify only capacity (or matching values)");
                    }
                    cs.capacity = cjson.contains("capacity") ? c1 : c2;
                }
                if (cjson.contains("preemption_cost") || cjson.contains("recovery_cost"))
                {
                    int p1 = 0;
                    int p2 = 0;
                    if (cjson.contains("preemption_cost") && !checked_int(cjson["preemption_cost"], p1))
                    {
                        return fail_schema("'configuration.cores[].preemption_cost' must be an integer",
                                           "config:cores", "set preemption_cost to a non-negative integer");
                    }
                    if (cjson.contains("recovery_cost") && !checked_int(cjson["recovery_cost"], p2))
                    {
                        return fail_schema("'configuration.cores[].recovery_cost' must be an integer",
                                           "config:cores", "set recovery_cost to a non-negative integer");
                    }
                    if (cjson.contains("preemption_cost") && cjson.contains("recovery_cost") && p1 != p2)
                    {
                        return fail_schema("'configuration.cores[].preemption_cost' and 'recovery_cost' disagree",
                                           "config:cores", "specify only preemption_cost (or matching values)");
                    }
                    cs.preemption_cost = cjson.contains("preemption_cost") ? p1 : p2;
                }
                if (cjson.contains("policy"))
                {
                    if (!cjson["policy"].is_string())
                    {
                        return fail_schema("'configuration.cores[].policy' must be a string", "config:cores",
                                           "set policy to a valid scheduling policy name");
                    }
                    cs.raw_policy = cjson["policy"].get<std::string>();
                    cs.policy = tdg::parse_schedule_policy(cs.raw_policy);
                }
                graph.platform.cores.push_back(std::move(cs));
            }
            if (!has_explicit_num_cpus && inferred_max_core >= 0)
            {
                graph.platform.num_cpus = inferred_max_core + 1;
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
        std::vector<std::string> string_shared_locks;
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
                    const std::string lock_name = lock.get<std::string>();
                    if (lock_name.empty())
                    {
                        return fail_schema("string entries in 'configuration.shared_locks' must be non-empty",
                                           "config:shared_locks",
                                           "use non-empty lock names like \"mutex1\", \"spin1\", or \"sem1\"");
                    }
                    string_shared_locks.push_back(lock_name);
                    graph.shared_locks.push_back(lock_name);
                }
                else if (lock.is_object())
                {
                    if (!lock.contains("id") || !lock["id"].is_string() || lock["id"].get<std::string>().empty())
                    {
                        return fail_schema("object entries in 'configuration.shared_locks' require non-empty string 'id'",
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
                    if (lock.contains("disable_irq"))
                    {
                        if (!lock["disable_irq"].is_boolean())
                        {
                            return fail_schema("'configuration.shared_locks[].disable_irq' must be a boolean",
                                               "lock:" + res.id, "set disable_irq to true or false");
                        }
                        res.disable_irq = lock["disable_irq"].get<bool>();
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
                if (entry.contains("disable_irq"))
                {
                    if (!entry["disable_irq"].is_boolean())
                    {
                        return fail_schema("'configuration.resources[].disable_irq' must be a boolean", "lock:" + res.id,
                                           "set disable_irq to true or false");
                    }
                    res.disable_irq = entry["disable_irq"].get<bool>();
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
        // Validate string-only entries in `configuration.shared_locks` after parsing
        // `configuration.resources` so locks whose kind is supplied in `resources`
        // remain accepted while invalid/untyped lock strings fail closed with E-VAL-033.
        for (const std::string &lock_name : string_shared_locks)
        {
            if (graph.lock_kind_of(lock_name) == tdg::LockKind::Unknown)
            {
                return fail_schema("invalid lock name '" + lock_name +
                                       "' in 'configuration.shared_locks': must start with 'mutex', 'spin', or 'sem', "
                                       "or declare kind in 'configuration.resources'",
                                   "lock:" + lock_name,
                                   "rename the lock with a valid prefix or declare its kind in 'configuration.resources'");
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
                    if (!parse_core_id_key(key, core_id))
                    {
                        return fail_schema("'configuration.core_policies' keys must be canonical integer core IDs",
                                           "config:core_policies", "use core index keys like \"0\": \"rm\"");
                    }
                    if (!val.is_string())
                    {
                        return fail_schema("'configuration.core_policies' values must be policy strings",
                                           "config:core_policies", "use policy names like \"rm\" or \"edf\"");
                    }
                    const std::string raw = val.get<std::string>();
                    if (!graph.core_policies.emplace(core_id, tdg::parse_schedule_policy(raw)).second)
                    {
                        return fail_schema("duplicate core ID in 'configuration.core_policies'",
                                           "config:core_policies", "specify each core ID at most once");
                    }
                    graph.raw_core_policies[core_id] = raw;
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
                    if (!graph.core_policies.emplace(core_id, tdg::parse_schedule_policy(raw)).second)
                    {
                        return fail_schema("duplicate core ID in 'configuration.core_policies'",
                                           "config:core_policies", "specify each core ID at most once");
                    }
                    graph.raw_core_policies[core_id] = raw;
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

                const bool has_min1 = entry.contains("min_inter_arrival");
                const bool has_min2 = entry.contains("min_interarrival");
                const bool has_period = entry.contains("period");
                int m1 = 0;
                int m2 = 0;
                int p = 0;
                if (has_min1 && !checked_int(entry["min_inter_arrival"], m1))
                {
                    return fail_schema("'configuration.sporadic.min_inter_arrival' must be an integer",
                                       "config:sporadic", "set min_inter_arrival to a positive integer");
                }
                if (has_min2 && !checked_int(entry["min_interarrival"], m2))
                {
                    return fail_schema("'configuration.sporadic.min_interarrival' must be an integer",
                                       "config:sporadic", "set min_interarrival to a positive integer");
                }
                if (has_period && !checked_int(entry["period"], p))
                {
                    return fail_schema("'configuration.sporadic.period' must be an integer", "config:sporadic",
                                       "set period to a positive integer");
                }
                if (has_min1 && has_min2 && m1 != m2)
                {
                    return fail_schema(
                        "'configuration.sporadic' entry specifies conflicting 'min_inter_arrival' and "
                        "'min_interarrival'",
                        "config:sporadic", "specify only 'min_inter_arrival' (or matching values)");
                }
                const bool has_min = has_min1 || has_min2;
                const int min_val = has_min1 ? m1 : m2;
                if (has_min && has_period && min_val != p)
                {
                    return fail_schema(
                        "'configuration.sporadic' entry specifies conflicting 'min_inter_arrival' and 'period'",
                        "config:sporadic", "specify only 'min_inter_arrival' (or matching values)");
                }
                if (!has_min && !has_period)
                {
                    return fail_schema(
                        "'configuration.sporadic' entries require 'min_inter_arrival', 'min_interarrival', or 'period'",
                        "config:sporadic", "provide {task, min_inter_arrival}");
                }
                binding.period = has_min ? min_val : p;

                if (entry.contains("sporadic"))
                {
                    if (!entry["sporadic"].is_boolean())
                    {
                        return fail_schema("'configuration.sporadic.sporadic' must be a boolean", "config:sporadic",
                                           "remove 'sporadic' or set it to true");
                    }
                    if (!entry["sporadic"].get<bool>())
                    {
                        return fail_schema("'configuration.sporadic' entry cannot set 'sporadic: false'",
                                           "config:sporadic",
                                           "move periodic bindings to 'configuration.periodic' or set 'sporadic: true'");
                    }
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

    // Reusable helpers for parsing TimeSegment[] and TaskSegment[] arrays (for base fields
    // and heterogeneous time_by_core* / segments_by_core* overrides).
    const auto parse_time_segments_array = [&](const nlohmann::json &arr, const std::string &owner_id,
                                               std::vector<tdg::TimeSegment> &out) -> Result<void> {
        if (!arr.is_array())
        {
            return Result<void>::failure("node '" + owner_id + "' time array must be an array");
        }
        for (const auto &seg_json : arr)
        {
            tdg::TimeSegment seg;
            if (seg_json.is_array())
            {
                if (seg_json.size() < 2 || seg_json.size() > 3)
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' time interval must be [min, max] or [min, max, preemptible]");
                }
                if (!checked_int(seg_json[0], seg.min) || !checked_int(seg_json[1], seg.max))
                {
                    return Result<void>::failure("node '" + owner_id + "' time interval endpoints must be integers");
                }
                if (seg_json.size() == 3)
                {
                    if (!seg_json[2].is_boolean())
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' segment preemptible flag must be a boolean");
                    }
                    seg.preemptible = seg_json[2].get<bool>();
                }
            }
            else if (seg_json.is_object())
            {
                if (!seg_json.contains("min") || !seg_json.contains("max") ||
                    !checked_int(seg_json["min"], seg.min) || !checked_int(seg_json["max"], seg.max))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' time object must have integer 'min' and 'max'");
                }
                if (seg_json.contains("preemptible"))
                {
                    if (!seg_json["preemptible"].is_boolean())
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' segment preemptible flag must be a boolean");
                    }
                    seg.preemptible = seg_json["preemptible"].get<bool>();
                }
                if (seg_json.contains("priority"))
                {
                    int seg_prio = 0;
                    if (!checked_int(seg_json["priority"], seg_prio))
                    {
                        return Result<void>::failure("node '" + owner_id + "' segment priority must be an integer");
                    }
                    seg.priority = seg_prio;
                }
                if (seg_json.contains("disable_irq"))
                {
                    if (!seg_json["disable_irq"].is_boolean())
                    {
                        return Result<void>::failure("node '" + owner_id + "' segment disable_irq must be a boolean");
                    }
                    seg.disable_irq = seg_json["disable_irq"].get<bool>();
                }
            }
            else
            {
                return Result<void>::failure("node '" + owner_id + "' time interval must be [min, max] or {min, max}");
            }
            out.push_back(seg);
        }
        return Result<void>::success();
    };

    const auto parse_explicit_segments_array = [&](const nlohmann::json &arr, const std::string &owner_id,
                                                   std::vector<tdg::TaskSegment> &out) -> Result<void> {
        if (!arr.is_array())
        {
            return Result<void>::failure("node '" + owner_id + "' field 'segments' must be an array");
        }
        for (const auto &step_json : arr)
        {
            if (!step_json.is_object())
            {
                return Result<void>::failure("node '" + owner_id + "' entries in 'segments' must be objects");
            }
            tdg::TaskSegment step;
            const bool has_kind = step_json.contains("kind");
            const bool has_type = step_json.contains("type");
            if (has_kind || has_type)
            {
                std::string raw_k;
                std::string raw_t;
                tdg::SegmentKind sk_k = tdg::SegmentKind::Unknown;
                tdg::SegmentKind sk_t = tdg::SegmentKind::Unknown;
                if (has_kind)
                {
                    if (!step_json["kind"].is_string())
                    {
                        return Result<void>::failure("node '" + owner_id + "' segment 'kind' must be a string");
                    }
                    raw_k = step_json["kind"].get<std::string>();
                    sk_k = parse_segment_kind(raw_k);
                }
                if (has_type)
                {
                    if (!step_json["type"].is_string())
                    {
                        return Result<void>::failure("node '" + owner_id + "' segment 'type' must be a string");
                    }
                    raw_t = step_json["type"].get<std::string>();
                    sk_t = parse_segment_kind(raw_t);
                }
                if (has_kind && has_type &&
                    (sk_k != sk_t || (sk_k == tdg::SegmentKind::Unknown && raw_k != raw_t)))
                {
                    return Result<void>::failure("node '" + owner_id + "' segment specifies conflicting 'kind' and 'type'");
                }
                step.raw_kind = has_kind ? raw_k : raw_t;
                step.kind = has_kind ? sk_k : sk_t;
            }
            else if (step_json.contains("min") || step_json.contains("max") || step_json.contains("time"))
            {
                step.kind = tdg::SegmentKind::Compute;
                step.raw_kind = "compute";
            }
            else
            {
                return Result<void>::failure("node '" + owner_id + "' segment requires 'kind'");
            }

            if (step.kind == tdg::SegmentKind::Compute || step.kind == tdg::SegmentKind::Suspend)
            {
                if (step_json.contains("lock") || step_json.contains("resource"))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' timed segment cannot specify 'lock' or 'resource'");
                }
                const bool has_time = step_json.contains("time");
                const bool has_min = step_json.contains("min");
                const bool has_max = step_json.contains("max");
                if (has_min != has_max)
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' timed segment must specify both 'min' and 'max'");
                }
                int tmin = 0;
                int tmax = 0;
                int mmin = 0;
                int mmax = 0;
                if (has_time)
                {
                    const auto &tarr = step_json["time"];
                    if (!tarr.is_array() || tarr.size() != 2 || !checked_int(tarr[0], tmin) ||
                        !checked_int(tarr[1], tmax))
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' segment 'time' must be [min, max] integers");
                    }
                }
                if (has_min && has_max)
                {
                    if (!checked_int(step_json["min"], mmin) || !checked_int(step_json["max"], mmax))
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' segment 'min' and 'max' must be integers");
                    }
                }
                if (has_time && has_min && (tmin != mmin || tmax != mmax))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' timed segment specifies conflicting 'time' and 'min'/'max'");
                }
                if (!has_time && !has_min)
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' timed segment requires 'min'/'max' or 'time'");
                }
                step.min = has_time ? tmin : mmin;
                step.max = has_time ? tmax : mmax;

                if (step_json.contains("disable_irq"))
                {
                    if (!step_json["disable_irq"].is_boolean())
                    {
                        return Result<void>::failure("node '" + owner_id + "' segment 'disable_irq' must be boolean");
                    }
                    step.disable_irq = step_json["disable_irq"].get<bool>();
                }
                if (step.kind == tdg::SegmentKind::Compute)
                {
                    if (step_json.contains("preemptible"))
                    {
                        if (!step_json["preemptible"].is_boolean())
                        {
                            return Result<void>::failure("node '" + owner_id +
                                                         "' segment 'preemptible' must be boolean");
                        }
                        step.preemptible = step_json["preemptible"].get<bool>();
                    }
                    if (step_json.contains("priority"))
                    {
                        int sp = 0;
                        if (!checked_int(step_json["priority"], sp))
                        {
                            return Result<void>::failure("node '" + owner_id + "' segment 'priority' must be integer");
                        }
                        step.priority = sp;
                    }
                }
                else
                {
                    // Off-CPU Suspend segments run on kControlCore and have no CPU
                    // preemption or execution-priority semantics; reject misplaced keys.
                    if (step_json.contains("preemptible"))
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' suspend segment cannot specify 'preemptible'");
                    }
                    if (step_json.contains("priority"))
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' suspend segment cannot specify 'priority'");
                    }
                }
            }
            else if (step.kind == tdg::SegmentKind::Acquire || step.kind == tdg::SegmentKind::Release)
            {
                if (step_json.contains("disable_irq"))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment cannot specify 'disable_irq'");
                }
                if (step_json.contains("preemptible"))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment cannot specify 'preemptible'");
                }
                if (step_json.contains("time") || step_json.contains("min") || step_json.contains("max"))
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment cannot specify 'time', 'min', or 'max'");
                }
                const bool has_lock = step_json.contains("lock");
                const bool has_resource = step_json.contains("resource");
                std::string lk1;
                std::string lk2;
                if (has_lock)
                {
                    if (!step_json["lock"].is_string())
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' acquire/release segment 'lock' must be a string");
                    }
                    lk1 = step_json["lock"].get<std::string>();
                }
                if (has_resource)
                {
                    if (!step_json["resource"].is_string())
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' acquire/release segment 'resource' must be a string");
                    }
                    lk2 = step_json["resource"].get<std::string>();
                }
                if (!has_lock && !has_resource)
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment requires string 'lock'");
                }
                if (has_lock && has_resource && lk1 != lk2)
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment specifies conflicting 'lock' and 'resource'");
                }
                step.lock = has_lock ? std::move(lk1) : std::move(lk2);
                if (step.lock.empty())
                {
                    return Result<void>::failure("node '" + owner_id +
                                                 "' acquire/release segment 'lock' must be non-empty");
                }
                // Both Acquire and non-fused Release honor explicit step.priority in lower.cpp.
                if (step_json.contains("priority"))
                {
                    int sp = 0;
                    if (!checked_int(step_json["priority"], sp))
                    {
                        return Result<void>::failure("node '" + owner_id +
                                                     "' acquire/release segment 'priority' must be integer");
                    }
                    step.priority = sp;
                }
            }
            out.push_back(std::move(step));
        }
        return Result<void>::success();
    };

    const auto parse_task_or_isr = [&](const nlohmann::json &node_json, const std::string &id, bool is_isr,
                                       std::vector<tdg::TimeSegment> parsed_time,
                                       std::vector<std::string> parsed_locks) -> Result<void> {
        tdg::TaskSpec task;
        task.id = id;
        task.is_isr = is_isr;
        task.time = std::move(parsed_time);
        task.locks = std::move(parsed_locks);

        if (node_json.contains("core"))
        {
            if (!checked_int(node_json["core"], task.core))
            {
                return Result<void>::failure("node '" + id + "' field 'core' must be an integer");
            }
            task.has_core = true;
        }
        if (node_json.contains("priority"))
        {
            if (!checked_int(node_json["priority"], task.priority))
            {
                return Result<void>::failure("node '" + id + "' field 'priority' must be an integer");
            }
            task.has_priority = true;
        }
        if (!is_isr)
        {
            for (const char *isr_field : {"irq_priority", "irq_level", "maskable", "nested"})
            {
                if (node_json.contains(isr_field))
                {
                    return Result<void>::failure("task node '" + id + "' cannot specify ISR-only field '" + isr_field +
                                                 "' (use \"type\": \"isr\" for interrupts)");
                }
            }
        }
        if (node_json.contains("irq_priority") || node_json.contains("irq_level"))
        {
            int ip1 = 0;
            int ip2 = 0;
            if (node_json.contains("irq_priority") && !checked_int(node_json["irq_priority"], ip1))
            {
                return Result<void>::failure("node '" + id + "' field 'irq_priority' must be an integer");
            }
            if (node_json.contains("irq_level") && !checked_int(node_json["irq_level"], ip2))
            {
                return Result<void>::failure("node '" + id + "' field 'irq_level' must be an integer");
            }
            if (node_json.contains("irq_priority") && node_json.contains("irq_level") && ip1 != ip2)
            {
                return Result<void>::failure("node '" + id + "' specifies conflicting 'irq_priority' and 'irq_level'");
            }
            task.irq_priority = node_json.contains("irq_priority") ? ip1 : ip2;
            task.has_irq_priority = true;
            if (is_isr && task.has_priority && task.priority != task.irq_priority)
            {
                return Result<void>::failure("ISR node '" + id +
                                             "' specifies conflicting 'priority' and 'irq_priority'/'irq_level'");
            }
            if (is_isr && !task.has_priority)
            {
                task.priority = task.irq_priority;
            }
        }
        else if (is_isr && task.has_priority)
        {
            task.irq_priority = task.priority;
            task.has_irq_priority = true;
        }
        if (node_json.contains("maskable"))
        {
            if (!node_json["maskable"].is_boolean())
            {
                return Result<void>::failure("node '" + id + "' field 'maskable' must be a boolean");
            }
            task.maskable = node_json["maskable"].get<bool>();
        }
        if (node_json.contains("nested"))
        {
            if (!node_json["nested"].is_boolean())
            {
                return Result<void>::failure("node '" + id + "' field 'nested' must be a boolean");
            }
            task.nested = node_json["nested"].get<bool>();
        }
        if (node_json.contains("deadline") || node_json.contains("relative_deadline"))
        {
            int dl = 0;
            int rdl = 0;
            if (node_json.contains("deadline") && !checked_int(node_json["deadline"], dl))
            {
                return Result<void>::failure("node '" + id + "' field 'deadline' must be an integer");
            }
            if (node_json.contains("relative_deadline") && !checked_int(node_json["relative_deadline"], rdl))
            {
                return Result<void>::failure("node '" + id + "' field 'relative_deadline' must be an integer");
            }
            if (node_json.contains("deadline") && node_json.contains("relative_deadline") && dl != rdl)
            {
                return Result<void>::failure("node '" + id + "' specifies conflicting 'deadline' and 'relative_deadline'");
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
                return Result<void>::failure("node '" + id + "' field 'preemption_cost' must be an integer");
            }
            if (node_json.contains("recovery_cost") && !checked_int(node_json["recovery_cost"], rc))
            {
                return Result<void>::failure("node '" + id + "' field 'recovery_cost' must be an integer");
            }
            if (node_json.contains("preemption_cost") && node_json.contains("recovery_cost") && pc != rc)
            {
                return Result<void>::failure("node '" + id + "' specifies conflicting 'preemption_cost' and 'recovery_cost'");
            }
            task.preemption_cost = node_json.contains("preemption_cost") ? pc : rc;
        }
        if (node_json.contains("max_response_jitter") || node_json.contains("max_jitter"))
        {
            int mj1 = 0;
            int mj2 = 0;
            if (node_json.contains("max_response_jitter") && !checked_int(node_json["max_response_jitter"], mj1))
            {
                return Result<void>::failure("node '" + id + "' field 'max_response_jitter' must be an integer");
            }
            if (node_json.contains("max_jitter") && !checked_int(node_json["max_jitter"], mj2))
            {
                return Result<void>::failure("node '" + id + "' field 'max_jitter' must be an integer");
            }
            if (node_json.contains("max_response_jitter") && node_json.contains("max_jitter") && mj1 != mj2)
            {
                return Result<void>::failure("node '" + id + "' specifies conflicting 'max_response_jitter' and 'max_jitter'");
            }
            task.max_response_jitter = node_json.contains("max_response_jitter") ? mj1 : mj2;
        }
        if (node_json.contains("max_suspension") || node_json.contains("max_suspension_threshold"))
        {
            double ms1 = 0.0;
            double ms2 = 0.0;
            if (node_json.contains("max_suspension") && !checked_double(node_json["max_suspension"], ms1))
            {
                return Result<void>::failure("node '" + id + "' field 'max_suspension' must be a number");
            }
            if (node_json.contains("max_suspension_threshold") &&
                !checked_double(node_json["max_suspension_threshold"], ms2))
            {
                return Result<void>::failure("node '" + id + "' field 'max_suspension_threshold' must be a number");
            }
            if (node_json.contains("max_suspension") && node_json.contains("max_suspension_threshold") &&
                std::fabs(ms1 - ms2) > 1e-12)
            {
                return Result<void>::failure(
                    "node '" + id + "' specifies conflicting 'max_suspension' and 'max_suspension_threshold'");
            }
            task.max_suspension = node_json.contains("max_suspension") ? ms1 : ms2;
        }
        if (node_json.contains("overrun_policy"))
        {
            if (!node_json["overrun_policy"].is_string())
            {
                return Result<void>::failure("node '" + id + "' field 'overrun_policy' must be a string");
            }
            task.raw_overrun_policy = node_json["overrun_policy"].get<std::string>();
            task.overrun_policy = tdg::parse_overrun_policy(task.raw_overrun_policy);
        }
        if (node_json.contains("queue_depth"))
        {
            int qd = 0;
            if (!checked_int(node_json["queue_depth"], qd))
            {
                return Result<void>::failure("node '" + id + "' field 'queue_depth' must be an integer");
            }
            task.queue_depth = qd;
        }
        if (node_json.contains("segments"))
        {
            auto r = parse_explicit_segments_array(node_json["segments"], id, task.segments);
            if (!r)
            {
                return r;
            }
        }
        if (node_json.contains("time_by_core_type"))
        {
            if (!node_json["time_by_core_type"].is_object())
            {
                return Result<void>::failure("node '" + id + "' field 'time_by_core_type' must be an object");
            }
            for (const auto &[ctype, arr] : node_json["time_by_core_type"].items())
            {
                std::vector<tdg::TimeSegment> segs;
                auto r = parse_time_segments_array(arr, id, segs);
                if (!r)
                {
                    return r;
                }
                task.time_by_core_type.emplace(ctype, std::move(segs));
            }
        }
        if (node_json.contains("time_by_core"))
        {
            if (!node_json["time_by_core"].is_object())
            {
                return Result<void>::failure("node '" + id + "' field 'time_by_core' must be an object");
            }
            for (const auto &[key, arr] : node_json["time_by_core"].items())
            {
                int cid = -1;
                if (!parse_core_id_key(key, cid))
                {
                    return Result<void>::failure("node '" + id +
                                                 "' time_by_core keys must be canonical integer core IDs");
                }
                std::vector<tdg::TimeSegment> segs;
                auto r = parse_time_segments_array(arr, id, segs);
                if (!r)
                {
                    return r;
                }
                if (!task.time_by_core.emplace(cid, std::move(segs)).second)
                {
                    return Result<void>::failure("node '" + id + "' time_by_core has duplicate core ID");
                }
            }
        }
        if (node_json.contains("segments_by_core_type"))
        {
            if (!node_json["segments_by_core_type"].is_object())
            {
                return Result<void>::failure("node '" + id + "' field 'segments_by_core_type' must be an object");
            }
            for (const auto &[ctype, arr] : node_json["segments_by_core_type"].items())
            {
                std::vector<tdg::TaskSegment> segs;
                auto r = parse_explicit_segments_array(arr, id, segs);
                if (!r)
                {
                    return r;
                }
                task.segments_by_core_type.emplace(ctype, std::move(segs));
            }
        }
        if (node_json.contains("segments_by_core"))
        {
            if (!node_json["segments_by_core"].is_object())
            {
                return Result<void>::failure("node '" + id + "' field 'segments_by_core' must be an object");
            }
            for (const auto &[key, arr] : node_json["segments_by_core"].items())
            {
                int cid = -1;
                if (!parse_core_id_key(key, cid))
                {
                    return Result<void>::failure("node '" + id +
                                                 "' segments_by_core keys must be canonical integer core IDs");
                }
                std::vector<tdg::TaskSegment> segs;
                auto r = parse_explicit_segments_array(arr, id, segs);
                if (!r)
                {
                    return r;
                }
                if (!task.segments_by_core.emplace(cid, std::move(segs)).second)
                {
                    return Result<void>::failure("node '" + id + "' segments_by_core has duplicate core ID");
                }
            }
        }
        if (node_json.contains("allowed_cores"))
        {
            if (!node_json["allowed_cores"].is_array())
            {
                return Result<void>::failure("node '" + id + "' field 'allowed_cores' must be an array");
            }
            task.has_allowed_cores = true;
            for (const auto &ac : node_json["allowed_cores"])
            {
                int c = 0;
                if (!checked_int(ac, c))
                {
                    return Result<void>::failure("node '" + id + "' allowed_cores entries must be integers");
                }
                task.allowed_cores.push_back(c);
            }
        }
        if (node_json.contains("allowed_core_types"))
        {
            if (!node_json["allowed_core_types"].is_array())
            {
                return Result<void>::failure("node '" + id + "' field 'allowed_core_types' must be an array");
            }
            task.has_allowed_core_types = true;
            for (const auto &act : node_json["allowed_core_types"])
            {
                if (!act.is_string())
                {
                    return Result<void>::failure("node '" + id + "' allowed_core_types entries must be strings");
                }
                task.allowed_core_types.push_back(act.get<std::string>());
            }
        }
        if (!task.has_core && (task.has_allowed_cores || task.has_allowed_core_types))
        {
            const std::vector<int> eff = graph.effective_allowed_cores(task);
            if (!eff.empty() && eff.front() >= 0 && eff.front() < graph.platform.num_cpus)
            {
                task.core = eff.front();
            }
        }
        if (node_json.contains("wcet_kind"))
        {
            if (!node_json["wcet_kind"].is_string())
            {
                return Result<void>::failure("node '" + id + "' field 'wcet_kind' must be a string");
            }
            task.wcet.kind = node_json["wcet_kind"].get<std::string>();
        }
        if (node_json.contains("wcet_method"))
        {
            if (!node_json["wcet_method"].is_string())
            {
                return Result<void>::failure("node '" + id + "' field 'wcet_method' must be a string");
            }
            task.wcet.method = node_json["wcet_method"].get<std::string>();
        }
        if (node_json.contains("wcet_artifact"))
        {
            if (!node_json["wcet_artifact"].is_string())
            {
                return Result<void>::failure("node '" + id + "' field 'wcet_artifact' must be a string");
            }
            task.wcet.artifact = node_json["wcet_artifact"].get<std::string>();
        }
        if (node_json.contains("preemptible"))
        {
            if (!node_json["preemptible"].is_boolean())
            {
                return Result<void>::failure("node '" + id + "' field 'preemptible' must be a boolean");
            }
            task.preemptible = node_json["preemptible"].get<bool>();
        }
        const auto parse_join_policy = [&](const nlohmann::json &val, const char *key,
                                           tdg::JoinPolicy &out_jp) -> Result<void> {
            if (!val.is_string())
            {
                return Result<void>::failure("node '" + id + "' field '" + key + "' must be a string");
            }
            const std::string jp = val.get<std::string>();
            if (jp == "and" || jp == "all")
            {
                out_jp = tdg::JoinPolicy::And;
                return Result<void>::success();
            }
            if (jp == "or" || jp == "any")
            {
                out_jp = tdg::JoinPolicy::Or;
                return Result<void>::success();
            }
            return Result<void>::failure("node '" + id + "' unknown " + key + ": '" + jp + "'");
        };
        const bool has_join_policy = node_json.contains("join_policy");
        const bool has_join = node_json.contains("join");
        if (has_join_policy || has_join)
        {
            tdg::JoinPolicy jp1 = tdg::JoinPolicy::Or;
            tdg::JoinPolicy jp2 = tdg::JoinPolicy::Or;
            if (has_join_policy)
            {
                auto r = parse_join_policy(node_json["join_policy"], "join_policy", jp1);
                if (!r)
                {
                    return r;
                }
            }
            if (has_join)
            {
                auto r = parse_join_policy(node_json["join"], "join", jp2);
                if (!r)
                {
                    return r;
                }
            }
            if (has_join_policy && has_join && jp1 != jp2)
            {
                return Result<void>::failure("node '" + id + "' specifies conflicting 'join_policy' and 'join'");
            }
            task.join_policy = has_join_policy ? jp1 : jp2;
        }

        // Optional inline triggers (e.g. ISR triggering deferred bottom-half tasks).
        if (node_json.contains("triggers"))
        {
            if (!node_json["triggers"].is_array())
            {
                return Result<void>::failure("node '" + id + "' field 'triggers' must be an array of task IDs");
            }
            for (const auto &tgt : node_json["triggers"])
            {
                if (!tgt.is_string())
                {
                    return Result<void>::failure("node '" + id + "' triggers entries must be strings");
                }
                tdg::EdgeSpec e;
                e.source = id;
                e.target = tgt.get<std::string>();
                e.kind = tdg::EdgeKind::Precedence;
                graph.edges.push_back(std::move(e));
            }
        }

        // Optional inline periodic/sporadic/start bindings (especially convenient on `interrupts` entries).
        const bool has_period = node_json.contains("period");
        const bool has_min1 = node_json.contains("min_interarrival");
        const bool has_min2 = node_json.contains("min_inter_arrival");
        if (has_period || has_min1 || has_min2)
        {
            tdg::PeriodicBinding pb;
            pb.task = id;
            int p_val = 0;
            int m1_val = 0;
            int m2_val = 0;
            if (has_period && !checked_int(node_json["period"], p_val))
            {
                return Result<void>::failure("node '" + id + "' field 'period' must be an integer");
            }
            if (has_min1 && !checked_int(node_json["min_interarrival"], m1_val))
            {
                return Result<void>::failure("node '" + id + "' field 'min_interarrival' must be an integer");
            }
            if (has_min2 && !checked_int(node_json["min_inter_arrival"], m2_val))
            {
                return Result<void>::failure("node '" + id + "' field 'min_inter_arrival' must be an integer");
            }
            if (has_min1 && has_min2 && m1_val != m2_val)
            {
                return Result<void>::failure("node '" + id +
                                             "' specifies conflicting 'min_interarrival' and 'min_inter_arrival'");
            }
            const bool has_min = has_min1 || has_min2;
            const int min_val = has_min1 ? m1_val : m2_val;
            if (has_period && has_min && p_val != min_val)
            {
                return Result<void>::failure("node '" + id +
                                             "' specifies conflicting 'period' and 'min_interarrival'");
            }
            pb.period = has_min ? min_val : p_val;
            if (node_json.contains("sporadic"))
            {
                if (!node_json["sporadic"].is_boolean())
                {
                    return Result<void>::failure("node '" + id + "' field 'sporadic' must be a boolean");
                }
                const bool sp = node_json["sporadic"].get<bool>();
                if (has_min && !sp)
                {
                    return Result<void>::failure("node '" + id +
                                                 "' sets 'min_interarrival' with 'sporadic: false'");
                }
                pb.sporadic = sp;
            }
            else if (has_min)
            {
                pb.sporadic = true;
            }
            if (node_json.contains("offset") && !checked_int(node_json["offset"], pb.offset))
            {
                return Result<void>::failure("node '" + id + "' field 'offset' must be an integer");
            }
            if (node_json.contains("jitter") && !checked_int(node_json["jitter"], pb.jitter))
            {
                return Result<void>::failure("node '" + id + "' field 'jitter' must be an integer");
            }
            graph.periodic_bindings.push_back(std::move(pb));
        }
        else if (node_json.contains("sporadic") && !node_json["sporadic"].is_boolean())
        {
            return Result<void>::failure("node '" + id + "' field 'sporadic' must be a boolean");
        }
        else if (node_json.contains("offset") || node_json.contains("jitter") || node_json.contains("sporadic"))
        {
            return Result<void>::failure("node '" + id +
                                         "' specifies inline 'offset'/'jitter'/'sporadic' without 'period' or "
                                         "'min_interarrival'");
        }
        if (node_json.contains("start"))
        {
            if (node_json["start"].is_boolean())
            {
                if (node_json["start"].get<bool>())
                {
                    graph.start_bindings.push_back(tdg::StartBinding{id, 1});
                }
            }
            else
            {
                int toks = 0;
                if (!checked_int(node_json["start"], toks))
                {
                    return Result<void>::failure("node '" + id + "' field 'start' must be a boolean or integer");
                }
                if (toks != 0)
                {
                    graph.start_bindings.push_back(tdg::StartBinding{id, toks});
                }
            }
        }

        graph.add_task(std::move(task));
        return Result<void>::success();
    };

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
            if (!node_json.contains("id") || !node_json["id"].is_string() || node_json["id"].get<std::string>().empty())
            {
                return fail_schema("each node must have a non-empty string 'id'", "config:nodes",
                                   "add a non-empty string 'id' field to every node");
            }
            const std::string id = node_json["id"].get<std::string>();
            if (!node_json.contains("type") || !node_json["type"].is_string())
            {
                return fail_schema("node '" + id + "' must have a string 'type'", "node:" + id,
                                   "add \"type\": \"task\" | \"isr\" | \"fork\" | \"join\" | \"empty\"");
            }
            const std::string type = node_json["type"].get<std::string>();

            std::vector<tdg::TimeSegment> parsed_time;
            if (node_json.contains("time"))
            {
                auto r = parse_time_segments_array(node_json["time"], id, parsed_time);
                if (!r)
                {
                    return fail_schema(r.error(), "node:" + id, "use [min, max] or {min, max} time intervals");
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

            if (type == "task" || type == "isr" || type == "interrupt")
            {
                auto r = parse_task_or_isr(node_json, id, type != "task", std::move(parsed_time),
                                           std::move(parsed_locks));
                if (!r)
                {
                    return fail_schema(r.error(), "task:" + id, "check task/isr field types and values");
                }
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

    const auto parse_interrupts_array = [&](const nlohmann::json &irqs_json) -> Result<void> {
        if (!irqs_json.is_array())
        {
            return Result<void>::failure("'interrupts' must be an array");
        }
        for (const auto &irq_json : irqs_json)
        {
            if (!irq_json.is_object() || !irq_json.contains("id") || !irq_json["id"].is_string() ||
                irq_json["id"].get<std::string>().empty())
            {
                return Result<void>::failure("each entry in 'interrupts' must be an object with non-empty string 'id'");
            }
            const std::string id = irq_json["id"].get<std::string>();
            std::vector<tdg::TimeSegment> parsed_time;
            if (irq_json.contains("time"))
            {
                auto r = parse_time_segments_array(irq_json["time"], id, parsed_time);
                if (!r)
                {
                    return r;
                }
            }
            std::vector<std::string> parsed_locks;
            if (irq_json.contains("locks"))
            {
                if (!irq_json["locks"].is_array())
                {
                    return Result<void>::failure("interrupt '" + id + "' field 'locks' must be an array");
                }
                for (const auto &lk : irq_json["locks"])
                {
                    if (!lk.is_string())
                    {
                        return Result<void>::failure("interrupt '" + id + "' lock names must be strings");
                    }
                    parsed_locks.push_back(lk.get<std::string>());
                }
            }
            auto r = parse_task_or_isr(irq_json, id, /*is_isr=*/true, std::move(parsed_time), std::move(parsed_locks));
            if (!r)
            {
                return r;
            }
        }
        return Result<void>::success();
    };
    if (root.contains("configuration") && root["configuration"].is_object() &&
        root["configuration"].contains("interrupts"))
    {
        auto r = parse_interrupts_array(root["configuration"]["interrupts"]);
        if (!r)
        {
            return fail_schema(r.error(), "config:interrupts", "provide interrupts as [{id, core, irq_priority, ...}]");
        }
    }
    if (root.contains("interrupts"))
    {
        auto r = parse_interrupts_array(root["interrupts"]);
        if (!r)
        {
            return fail_schema(r.error(), "config:interrupts", "provide interrupts as [{id, core, irq_priority, ...}]");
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
            const std::string edge_subject = "edge:" + edge.source + "->" + edge.target;
            if (edge_json.contains("label"))
            {
                if (!edge_json["label"].is_string())
                {
                    return fail_schema("edge '" + edge.source + " -> " + edge.target + "' field 'label' must be a string",
                                       edge_subject, "set edge 'label' to a string (e.g. \"[min, max]\")");
                }
                edge.label = edge_json["label"].get<std::string>();
            }
            if (edge_json.contains("style"))
            {
                if (!edge_json["style"].is_string())
                {
                    return fail_schema("edge '" + edge.source + " -> " + edge.target + "' field 'style' must be a string",
                                       edge_subject, "set edge 'style' to a string (e.g. \"dashed\")");
                }
                edge.style = edge_json["style"].get<std::string>();
            }
            if (edge_json.contains("kind"))
            {
                if (!edge_json["kind"].is_string())
                {
                    return fail_schema("edge '" + edge.source + " -> " + edge.target + "' kind must be a string",
                                       "edge:" + edge.source + "->" + edge.target,
                                       "use \"precedence\", \"branch\", \"dataflow\", or \"channel\"");
                }
                edge.raw_kind = edge_json["kind"].get<std::string>();
                if (edge.raw_kind.empty())
                {
                    edge.kind = tdg::EdgeKind::Unknown;
                }
                else if (edge.raw_kind == "branch" || edge.raw_kind == "xor" || edge.raw_kind == "choice")
                {
                    edge.kind = tdg::EdgeKind::Branch;
                }
                else if (edge.raw_kind == "precedence" || edge.raw_kind == "and" || edge.raw_kind == "default" ||
                         edge.raw_kind == "control" || edge.raw_kind == "event")
                {
                    edge.kind = tdg::EdgeKind::Precedence;
                }
                else
                {
                    edge.kind = tdg::parse_edge_kind(edge.raw_kind);
                }
            }
            if (edge_json.contains("delay"))
            {
                const auto &dj = edge_json["delay"];
                if (dj.is_array() && dj.size() == 2)
                {
                    int dmin = 0;
                    int dmax = 0;
                    if (!checked_int(dj[0], dmin) || !checked_int(dj[1], dmax))
                    {
                        return fail_schema("edge delay must be [min, max] integers",
                                           "edge:" + edge.source + "->" + edge.target, "use integer [min, max]");
                    }
                    edge.delay_min = dmin;
                    edge.delay_max = dmax;
                }
                else
                {
                    int d = 0;
                    if (!checked_int(dj, d))
                    {
                        return fail_schema("edge delay must be an integer or [min, max] array",
                                           "edge:" + edge.source + "->" + edge.target, "use integer or [min, max]");
                    }
                    edge.delay_min = d;
                    edge.delay_max = d;
                }
                ParsedIntervalLabel parsed_label;
                if (!edge.label.empty() && try_parse_numeric_interval_label(edge.label, parsed_label))
                {
                    const bool conflicts = parsed_label.lo_inf || parsed_label.hi_inf ||
                                           parsed_label.eff_lo > parsed_label.eff_hi ||
                                           parsed_label.eff_lo != static_cast<std::int64_t>(*edge.delay_min) ||
                                           parsed_label.eff_hi != static_cast<std::int64_t>(*edge.delay_max);
                    if (conflicts)
                    {
                        return fail_schema("edge '" + edge.source + " -> " + edge.target +
                                               "' specifies conflicting 'delay' and numeric 'label'",
                                           "edge:" + edge.source + "->" + edge.target,
                                           "use only 'delay' or ensure 'label' matches 'delay'");
                    }
                }
            }
            if (edge_json.contains("buffer_size") || edge_json.contains("capacity"))
            {
                int b1 = 1;
                int b2 = 1;
                if (edge_json.contains("buffer_size") && !checked_int(edge_json["buffer_size"], b1))
                {
                    return fail_schema("edge 'buffer_size' must be an integer",
                                       "edge:" + edge.source + "->" + edge.target,
                                       "set buffer_size to a positive integer");
                }
                if (edge_json.contains("capacity") && !checked_int(edge_json["capacity"], b2))
                {
                    return fail_schema("edge 'capacity' must be an integer",
                                       "edge:" + edge.source + "->" + edge.target,
                                       "set capacity to a positive integer");
                }
                if (edge_json.contains("buffer_size") && edge_json.contains("capacity") && b1 != b2)
                {
                    return fail_schema("edge '" + edge.source + " -> " + edge.target +
                                           "' specifies conflicting 'buffer_size' and 'capacity'",
                                       "edge:" + edge.source + "->" + edge.target,
                                       "specify only 'buffer_size' (or matching values)");
                }
                edge.buffer_size = edge_json.contains("buffer_size") ? b1 : b2;
            }
            if (edge_json.contains("initial_tokens"))
            {
                if (!checked_int(edge_json["initial_tokens"], edge.initial_tokens))
                {
                    return fail_schema("edge 'initial_tokens' must be an integer",
                                       "edge:" + edge.source + "->" + edge.target, "set initial_tokens >= 0");
                }
            }
            if (edge_json.contains("overrun_policy"))
            {
                if (!edge_json["overrun_policy"].is_string())
                {
                    return fail_schema("edge 'overrun_policy' must be a string",
                                       "edge:" + edge.source + "->" + edge.target, "use \"drop\", \"queue\", or \"abort\"");
                }
                edge.raw_overrun_policy = edge_json["overrun_policy"].get<std::string>();
                edge.overrun_policy = tdg::parse_overrun_policy(edge.raw_overrun_policy);
            }
            if (edge_json.contains("payload_bytes"))
            {
                int pb = 0;
                if (!checked_int(edge_json["payload_bytes"], pb))
                {
                    return fail_schema("edge 'payload_bytes' must be an integer",
                                       "edge:" + edge.source + "->" + edge.target, "set payload_bytes >= 0");
                }
                edge.payload_bytes = pb;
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
            if (item.contains("semantics") || item.contains("metric"))
            {
                std::string s1;
                std::string s2;
                if (item.contains("semantics"))
                {
                    if (!item["semantics"].is_string())
                    {
                        return Result<void>::failure("chain '" + chain.id + "' semantics must be a string");
                    }
                    s1 = item["semantics"].get<std::string>();
                }
                if (item.contains("metric"))
                {
                    if (!item["metric"].is_string())
                    {
                        return Result<void>::failure("chain '" + chain.id + "' metric must be a string");
                    }
                    s2 = item["metric"].get<std::string>();
                }
                if (item.contains("semantics") && item.contains("metric") &&
                    (tdg::parse_chain_semantics(s1) != tdg::parse_chain_semantics(s2) ||
                     (tdg::parse_chain_semantics(s1) == tdg::ChainSemantics::Unknown && s1 != s2)))
                {
                    return Result<void>::failure("chain '" + chain.id +
                                                 "' specifies conflicting 'semantics' and 'metric'");
                }
                chain.raw_semantics = item.contains("semantics") ? s1 : s2;
                chain.semantics = tdg::parse_chain_semantics(chain.raw_semantics);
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
        // Validate raw policy names, per-core policy ranges, and core_policies vs
        // configuration.cores[].policy consistency BEFORE clearing/overwriting them
        // so --policy never silently masks invalid policy fields in the source JSON.
        std::string first_policy_error;
        const auto record_policy_error = [&](const std::string &code, const std::string &msg,
                                             const std::string &subject, const std::string &fix) {
            if (first_policy_error.empty())
            {
                first_policy_error = msg;
            }
            emit_syntax_error(diagnostics, code, msg, subject, SourceLocation{src_file, 0, 0, 0}, fix);
        };
        constexpr const char *kPolicyFix =
            "use fixed, fixed_prior_with_restart, fixed_prior_with_resume, fifo, rm, dm, edf, "
            "llf, pip, pcp, or srp";

        if (graph.has_policy && graph.policy == tdg::SchedulePolicy::Unknown)
        {
            record_policy_error("E-VAL-034", "Unknown scheduling policy: '" + graph.raw_policy + "'", "config:policy",
                                kPolicyFix);
        }

        const int max_core = std::max(0, graph.platform.num_cpus - 1);
        for (const tdg::CoreSpec &cs : graph.platform.cores)
        {
            if (!cs.policy.has_value())
            {
                continue;
            }
            if (*cs.policy == tdg::SchedulePolicy::Unknown)
            {
                record_policy_error("E-VAL-034",
                                    "Unknown scheduling policy for core " + std::to_string(cs.id) + ": '" +
                                        cs.raw_policy + "'",
                                    "config:cores", kPolicyFix);
            }
            else if (const auto cp_it = graph.core_policies.find(cs.id);
                     cp_it != graph.core_policies.end() && cp_it->second != *cs.policy)
            {
                record_policy_error("E-VAL-034",
                                    "Core " + std::to_string(cs.id) +
                                        " policy conflicts between configuration.cores and configuration.core_policies",
                                    "config:cores", "specify consistent per-core policies");
            }
        }

        std::vector<int> sorted_core_ids;
        sorted_core_ids.reserve(graph.core_policies.size());
        for (const auto &[core_id, cp] : graph.core_policies)
        {
            (void)cp;
            sorted_core_ids.push_back(core_id);
        }
        std::sort(sorted_core_ids.begin(), sorted_core_ids.end());
        for (const int core_id : sorted_core_ids)
        {
            const tdg::SchedulePolicy cp = graph.core_policies.at(core_id);
            if (core_id < 0 || core_id > max_core)
            {
                record_policy_error("E-VAL-006",
                                    "Invalid core number in core_policies: " + std::to_string(core_id) +
                                        " (valid range: 0-" + std::to_string(max_core) + ")",
                                    "config:core_policies", "set core keys to integers in [0, num_cpus-1]");
            }
            if (cp == tdg::SchedulePolicy::Unknown)
            {
                const auto raw_it = graph.raw_core_policies.find(core_id);
                const std::string raw = raw_it != graph.raw_core_policies.end() ? raw_it->second : "unknown";
                record_policy_error("E-VAL-034",
                                    "Unknown scheduling policy in core_policies[" + std::to_string(core_id) + "]: '" +
                                        raw + "'",
                                    "config:core_policies", kPolicyFix);
            }
        }
        if (!first_policy_error.empty())
        {
            return Result<tdg::Graph>::failure(first_policy_error);
        }

        graph.policy = *options.policy_override;
        graph.has_policy = true;
        graph.raw_policy = tdg::to_string(*options.policy_override);
        graph.core_policies.clear();
        graph.raw_core_policies.clear();
        for (tdg::CoreSpec &cs : graph.platform.cores)
        {
            cs.policy.reset();
            cs.raw_policy.clear();
        }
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
