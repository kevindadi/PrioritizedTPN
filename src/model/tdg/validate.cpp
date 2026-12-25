#include "model/tdg/validate.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace ptpn::tdg
{

namespace
{

bool is_valid_wcet_kind(std::string_view kind)
{
    return kind == "model" || kind == "certified" || kind == "measured" || kind == "estimated" || kind == "pending";
}

std::string format_segment(const TimeSegment &seg)
{
    return "[" + std::to_string(seg.min) + ", " + std::to_string(seg.max) + "]";
}

} // namespace

ValidationResult validate_graph(const Graph &graph, bool allow_pending_time, Diagnostics *diagnostics)
{
    ValidationResult result;
    if (diagnostics != nullptr)
    {
        diagnostics->remove_category("validation");
    }

    const auto add_error = [&](std::string code, std::string message, std::optional<std::string> subject = std::nullopt,
                               std::optional<std::string> fix = std::nullopt) {
        result.add_error(message);
        if (diagnostics != nullptr)
        {
            diagnostics->add(std::move(code), std::move(message), std::move(subject), std::nullopt, std::move(fix));
        }
    };

    const auto add_warning = [&](std::string code, std::string message,
                                 std::optional<std::string> subject = std::nullopt,
                                 std::optional<std::string> fix = std::nullopt) {
        result.add_warning(message);
        if (diagnostics != nullptr)
        {
            diagnostics->add_warning(std::move(code), std::move(message), std::move(subject), std::nullopt,
                                     std::move(fix));
        }
    };

    if (graph.platform.task_place_capacity < 1)
    {
        add_error(
            "E-VAL-001", "task_place_capacity must be >= 1, got " + std::to_string(graph.platform.task_place_capacity),
            "config:task_place_capacity", "set configuration.task_place_capacity to 1 (one in-flight job per task)");
    }

    if (graph.platform.has_overrun_policy && graph.platform.overrun_policy == OverrunPolicy::Unknown)
    {
        add_error("E-VAL-034", "Unknown overrun_policy: '" + graph.platform.raw_overrun_policy + "'",
                  "config:overrun_policy", "use 'drop', 'queue', or 'abort'");
    }
    if (graph.platform.queue_depth.has_value() && *graph.platform.queue_depth < 1)
    {
        add_error("E-VAL-001", "queue_depth must be >= 1, got " + std::to_string(*graph.platform.queue_depth),
                  "config:queue_depth", "set configuration.queue_depth to a positive integer");
    }
    if (graph.platform.has_overrun_policy && graph.platform.overrun_policy == OverrunPolicy::Drop)
    {
        if (graph.platform.queue_depth.has_value() && *graph.platform.queue_depth > 1)
        {
            add_error("E-VAL-001",
                      "overrun_policy 'drop' conflicts with queue_depth = " +
                          std::to_string(*graph.platform.queue_depth),
                      "config:overrun_policy", "use overrun_policy 'queue' for queue_depth > 1, or set queue_depth=1");
        }
        if (graph.platform.task_place_capacity > 1)
        {
            add_error("E-VAL-001",
                      "overrun_policy 'drop' conflicts with task_place_capacity = " +
                          std::to_string(graph.platform.task_place_capacity),
                      "config:overrun_policy", "use overrun_policy 'queue' for capacity > 1");
        }
    }
    if (graph.platform.has_overrun_policy && graph.platform.overrun_policy == OverrunPolicy::Queue &&
        graph.platform.queue_depth.has_value() && *graph.platform.queue_depth == 1)
    {
        add_error("E-VAL-001", "overrun_policy 'queue' requires queue_depth >= 2 (got 1)", "config:queue_depth",
                  "set queue_depth >= 2 or use overrun_policy 'drop'");
    }
    if (graph.platform.has_overrun_policy && graph.platform.overrun_policy == OverrunPolicy::Abort &&
        graph.platform.queue_depth.has_value() && *graph.platform.queue_depth > 1)
    {
        add_error("E-VAL-001",
                  "overrun_policy 'abort' conflicts with queue_depth = " +
                      std::to_string(*graph.platform.queue_depth),
                  "config:overrun_policy", "remove queue_depth or use overrun_policy 'queue'");
    }
    if (graph.platform.preemption_cost < 0)
    {
        add_error("E-VAL-016",
                  "preemption_cost must be >= 0, got " + std::to_string(graph.platform.preemption_cost),
                  "config:preemption_cost", "set configuration.preemption_cost to a non-negative integer");
    }
    if (graph.platform.tie_mode.has_value() && *graph.platform.tie_mode == TdgTieMode::Unknown)
    {
        add_error("E-VAL-034", "Unknown tie_mode: '" + graph.platform.raw_tie_mode + "'", "config:tie_mode",
                  "use 'fifo' or 'arbitrary'");
    }
    if (!graph.platform.time_unit.empty() && !is_valid_time_unit(graph.platform.time_unit))
    {
        add_error("E-VAL-034", "Unknown time_unit: '" + graph.platform.time_unit + "'", "config:time_unit",
                  "use one of: ns, us, ms, s, cycles, ticks");
    }

    if (graph.platform.num_cpus < 1)
    {
        add_error("E-VAL-002", "num_cpus must be >= 1, got " + std::to_string(graph.platform.num_cpus),
                  "config:num_cpus", "set configuration.num_cpus to at least 1");
    }

    if (graph.platform.cores_per_cpu < 1)
    {
        add_error("E-VAL-003", "cores_per_cpu must be >= 1, got " + std::to_string(graph.platform.cores_per_cpu),
                  "config:cores_per_cpu",
                  "set configuration.cores_per_cpu to a positive value (1 is the supported value)");
    }

    if (graph.has_policy && graph.policy == SchedulePolicy::Unknown)
    {
        add_error("E-VAL-034", "Unknown scheduling policy: '" + graph.raw_policy + "'", "config:policy",
                  "use fixed, fixed_prior_with_restart, fixed_prior_with_resume, fifo, rm, dm, edf, "
                  "llf, pip, pcp, or srp");
    }

    const int max_core = std::max(0, graph.platform.num_cpus - 1);
    std::set<int> seen_core_specs;
    std::set<std::string> defined_core_types;
    for (const CoreSpec &cs : graph.platform.cores)
    {
        if (cs.id < 0 || cs.id > max_core)
        {
            add_error("E-VAL-006",
                      "Invalid core id in configuration.cores: " + std::to_string(cs.id) + " (valid range: 0-" +
                          std::to_string(max_core) + ")",
                      "config:cores", "set core id to an integer in [0, num_cpus-1]");
        }
        else if (!seen_core_specs.insert(cs.id).second)
        {
            add_error("E-VAL-004", "Duplicate core descriptor id in configuration.cores: " + std::to_string(cs.id),
                      "config:cores", "declare each core id at most once");
        }
        if (!cs.type.empty())
        {
            defined_core_types.insert(cs.type);
        }
        if (!std::isfinite(cs.speed) || cs.speed <= 0.0)
        {
            add_error("E-VAL-016",
                      "Invalid speed factor for core " + std::to_string(cs.id) + " (must be finite and > 0)",
                      "config:cores", "set speed to a positive finite number (e.g. 1.0, 2.0)");
        }
        if (cs.capacity.has_value() && *cs.capacity < 1)
        {
            add_error("E-VAL-003",
                      "Invalid capacity for core " + std::to_string(cs.id) + ": " + std::to_string(*cs.capacity) +
                          " (must be >= 1)",
                      "config:cores", "set core capacity to a positive integer");
        }
        if (cs.preemption_cost.has_value() && *cs.preemption_cost < 0)
        {
            add_error("E-VAL-016",
                      "Invalid preemption_cost for core " + std::to_string(cs.id) + ": " +
                          std::to_string(*cs.preemption_cost) + " (must be >= 0)",
                      "config:cores", "set core preemption_cost to a non-negative integer");
        }
        if (cs.policy.has_value())
        {
            if (*cs.policy == SchedulePolicy::Unknown)
            {
                add_error("E-VAL-034",
                          "Unknown scheduling policy for core " + std::to_string(cs.id) + ": '" + cs.raw_policy + "'",
                          "config:cores",
                          "use fixed, fixed_prior_with_restart, fixed_prior_with_resume, fifo, rm, dm, edf, "
                          "llf, pip, pcp, or srp");
            }
            else if (const auto cp_it = graph.core_policies.find(cs.id);
                     cp_it != graph.core_policies.end() && cp_it->second != *cs.policy)
            {
                add_error("E-VAL-034",
                          "Core " + std::to_string(cs.id) + " policy conflicts between configuration.cores and "
                          "configuration.core_policies",
                          "config:cores", "specify consistent per-core policies");
            }
        }
    }

    for (const auto &[core_id, cp] : graph.core_policies)
    {
        if (core_id < 0 || core_id > max_core)
        {
            add_error("E-VAL-006",
                      "Invalid core number in core_policies: " + std::to_string(core_id) + " (valid range: 0-" +
                          std::to_string(max_core) + ")",
                      "config:core_policies", "set core keys to integers in [0, num_cpus-1]");
        }
        if (cp == SchedulePolicy::Unknown)
        {
            const auto raw_it = graph.raw_core_policies.find(core_id);
            const std::string raw = raw_it != graph.raw_core_policies.end() ? raw_it->second : "unknown";
            add_error("E-VAL-034",
                      "Unknown scheduling policy in core_policies[" + std::to_string(core_id) + "]: '" + raw + "'",
                      "config:core_policies",
                      "use fixed, fixed_prior_with_restart, fixed_prior_with_resume, fifo, rm, dm, edf, "
                      "llf, pip, pcp, or srp");
        }
    }

    std::set<std::string> defined_locks(graph.shared_locks.begin(), graph.shared_locks.end());
    std::set<std::string> seen_resource_ids;
    for (const ResourceSpec &res : graph.resources)
    {
        if (res.id.empty())
        {
            add_error("E-VAL-014", "Resource entry has empty id", "config:resources",
                      "give every resource a unique non-empty id");
            continue;
        }
        if (!seen_resource_ids.insert(res.id).second)
        {
            add_error("E-VAL-014", "Duplicate resource declaration: '" + res.id + "'", "lock:" + res.id,
                      "declare each resource id once");
            continue;
        }
        defined_locks.insert(res.id);
        if (res.kind == LockKind::Unknown)
        {
            add_error("E-VAL-014",
                      "Resource '" + res.id + "' has unknown lock kind '" + res.raw_kind +
                          "': expected 'mutex', 'spin', or 'semaphore'",
                      "lock:" + res.id, "set resource kind to 'mutex', 'spin', or 'semaphore'");
        }
        if (res.capacity < 1)
        {
            add_error("E-VAL-014",
                      "Resource '" + res.id + "' has invalid capacity " + std::to_string(res.capacity) +
                          " (must be >= 1)",
                      "lock:" + res.id, "set resource capacity to a positive integer");
        }
        else
        {
            if ((res.kind == LockKind::Mutex || res.kind == LockKind::Spin) && res.capacity != 1)
            {
                add_error("E-VAL-014",
                          "Resource '" + res.id + "' is a mutex/spinlock and must have capacity 1 (got " +
                              std::to_string(res.capacity) + ")",
                          "lock:" + res.id, "set kind to 'semaphore' for capacity > 1, or set capacity to 1");
            }
            if (res.initial_tokens.has_value())
            {
                if (*res.initial_tokens < 0 || *res.initial_tokens > res.capacity)
                {
                    add_error("E-VAL-014",
                              "Resource '" + res.id + "' has initial_tokens " + std::to_string(*res.initial_tokens) +
                                  " outside [0, " + std::to_string(res.capacity) + "]",
                              "lock:" + res.id, "set initial_tokens within [0, capacity]");
                }
                else if ((res.kind == LockKind::Mutex || res.kind == LockKind::Spin) && *res.initial_tokens != 1)
                {
                    add_error("E-VAL-014",
                              "Resource '" + res.id + "' is a mutex/spinlock and must start unlocked (initial_tokens=1)",
                              "lock:" + res.id, "set initial_tokens to 1 or use kind='semaphore'");
                }
            }
        }
        if (res.disable_irq && res.kind != LockKind::Spin)
        {
            add_error("E-VAL-014",
                      "Resource '" + res.id + "' sets disable_irq=true, which is only supported for 'spin' locks",
                      "lock:" + res.id, "set kind='spin' or remove disable_irq");
        }
    }
    std::set<std::string> node_ids;
    std::unordered_map<std::string, bool> is_task_by_id;

    for (const Node &node : graph.nodes())
    {
        const std::string &id = node_id(node);
        if (!node_ids.insert(id).second)
        {
            add_error("E-VAL-004", "Duplicate node ID: " + id, "node:" + id,
                      "rename one of the duplicate nodes or remove the duplicate");
        }

        if (const auto *task = as_task(node))
        {
            is_task_by_id.try_emplace(id, true);

            if (task->core < 0 || task->core > max_core)
            {
                add_error("E-VAL-006",
                          "Invalid core number for node " + id + ": " + std::to_string(task->core) +
                              " (valid range: 0-" + std::to_string(max_core) + ")",
                          "task:" + id, "set core to an integer in [0, num_cpus-1] (or remove it to use core 0)");
            }

            if (task->has_deadline && task->deadline < 0)
            {
                add_error("E-VAL-007",
                          "Invalid deadline for node " + id + ": " + std::to_string(task->deadline) + " (must be >= 0)",
                          "task:" + id, "set deadline to a non-negative value or remove the field");
            }
            if (task->preemption_cost.has_value() && *task->preemption_cost < 0)
            {
                add_error("E-VAL-016",
                          "Invalid preemption_cost for node " + id + ": " + std::to_string(*task->preemption_cost) +
                              " (must be >= 0)",
                          "task:" + id, "set preemption_cost to a non-negative integer");
            }
            if (task->max_response_jitter.has_value() && *task->max_response_jitter < 0)
            {
                add_error("E-VAL-007",
                          "Invalid max_response_jitter for node " + id + ": " +
                              std::to_string(*task->max_response_jitter) + " (must be >= 0)",
                          "task:" + id, "set max_response_jitter to a non-negative integer");
            }
            if (task->max_suspension.has_value() &&
                (!std::isfinite(*task->max_suspension) || *task->max_suspension < 0.0))
            {
                add_error("E-VAL-007", "Invalid max_suspension for node " + id + " (must be finite and >= 0)",
                          "task:" + id, "set max_suspension to a finite non-negative number");
            }
            if (task->overrun_policy.has_value() && *task->overrun_policy == OverrunPolicy::Unknown)
            {
                add_error("E-VAL-034",
                          "Unknown overrun_policy for node " + id + ": '" + task->raw_overrun_policy + "'",
                          "task:" + id, "use 'drop', 'queue', or 'abort'");
            }
            if (task->queue_depth.has_value() && *task->queue_depth < 1)
            {
                add_error("E-VAL-001",
                          "Invalid queue_depth for node " + id + ": " + std::to_string(*task->queue_depth) +
                              " (must be >= 1)",
                          "task:" + id, "set queue_depth to a positive integer");
            }
            if (task->overrun_policy.has_value() && *task->overrun_policy == OverrunPolicy::Drop &&
                task->queue_depth.has_value() && *task->queue_depth > 1)
            {
                add_error("E-VAL-001",
                          "Node " + id + " overrun_policy 'drop' conflicts with queue_depth = " +
                              std::to_string(*task->queue_depth),
                          "task:" + id, "use overrun_policy 'queue' for queue_depth > 1");
            }
            if (task->overrun_policy.has_value() && *task->overrun_policy == OverrunPolicy::Queue &&
                task->queue_depth.has_value() && *task->queue_depth == 1)
            {
                add_error("E-VAL-001", "Node " + id + " overrun_policy 'queue' requires queue_depth >= 2 (got 1)",
                          "task:" + id, "set queue_depth >= 2 or use overrun_policy 'drop'");
            }
            if (task->overrun_policy.has_value() && *task->overrun_policy == OverrunPolicy::Abort &&
                task->queue_depth.has_value() && *task->queue_depth > 1)
            {
                add_error("E-VAL-001",
                          "Node " + id + " overrun_policy 'abort' conflicts with queue_depth = " +
                              std::to_string(*task->queue_depth),
                          "task:" + id, "remove queue_depth or use overrun_policy 'queue'");
            }

            if (task->has_allowed_cores)
            {
                if (task->allowed_cores.empty())
                {
                    add_error("E-VAL-008", "Node " + id + " has an empty allowed_cores array", "task:" + id,
                              "list at least one core in allowed_cores or remove the field");
                }

                std::set<int> seen_cores;
                for (const int allowed_core : task->allowed_cores)
                {
                    if (allowed_core < 0 || allowed_core > max_core)
                    {
                        add_error("E-VAL-009",
                                  "Invalid allowed core for node " + id + ": " + std::to_string(allowed_core) +
                                      " (valid range: 0-" + std::to_string(max_core) + ")",
                                  "task:" + id, "list only cores in [0, num_cpus-1] in allowed_cores");
                    }
                    if (!seen_cores.insert(allowed_core).second)
                    {
                        add_error("E-VAL-010",
                                  "Duplicate allowed core for node " + id + ": " + std::to_string(allowed_core),
                                  "task:" + id, "remove duplicate entries from allowed_cores");
                    }
                }

                if (!task->allowed_cores.empty() && task->has_core && !seen_cores.contains(task->core))
                {
                    add_error("E-VAL-011",
                              "Core " + std::to_string(task->core) + " of node " + id +
                                  " is not in its allowed_cores domain",
                              "task:" + id, "include the task's core in allowed_cores or set core to an allowed one");
                }
            }

            if (task->has_allowed_core_types)
            {
                if (task->allowed_core_types.empty())
                {
                    add_error("E-VAL-008", "Node " + id + " has an empty allowed_core_types array", "task:" + id,
                              "list at least one core type or remove allowed_core_types");
                }
                std::set<std::string> seen_types;
                for (const std::string &ctype : task->allowed_core_types)
                {
                    if (ctype.empty() || !defined_core_types.contains(ctype))
                    {
                        add_error("E-VAL-009",
                                  "Node " + id + " references undeclared core type '" + ctype +
                                      "' in allowed_core_types",
                                  "task:" + id, "declare core types under configuration.cores");
                    }
                    if (!seen_types.insert(ctype).second)
                    {
                        add_error("E-VAL-010",
                                  "Duplicate core type '" + ctype + "' in allowed_core_types for node " + id,
                                  "task:" + id, "remove duplicate core types");
                    }
                }
                const std::vector<int> eff_domain = graph.effective_allowed_cores(*task);
                if (eff_domain.empty())
                {
                    add_error("E-VAL-008",
                              "Node " + id + " has an empty effective core domain after intersecting allowed_cores and "
                              "allowed_core_types",
                              "task:" + id, "ensure at least one core matches both allowed_cores and allowed_core_types");
                }
                else if (task->has_core &&
                         std::find(eff_domain.begin(), eff_domain.end(), task->core) == eff_domain.end())
                {
                    add_error("E-VAL-011",
                              "Core " + std::to_string(task->core) + " of node " + id +
                                  " does not match its allowed_core_types domain",
                              "task:" + id, "assign core to a matching core type or update allowed_core_types");
                }
            }

            const bool has_time_profiles = !task->time_by_core_type.empty() || !task->time_by_core.empty();
            const bool has_seg_profiles = !task->segments_by_core_type.empty() || !task->segments_by_core.empty();
            if (has_time_profiles && (task->uses_explicit_segments() || has_seg_profiles))
            {
                add_error("E-VAL-015",
                          "Node " + id + " mixes time_by_core* with explicit segments/segments_by_core*",
                          "task:" + id, "use either time/time_by_core* or segments/segments_by_core*");
            }
            for (const auto &[ctype, segs] : task->time_by_core_type)
            {
                (void)segs;
                if (!defined_core_types.contains(ctype))
                {
                    add_error("E-VAL-009",
                              "Node " + id + " time_by_core_type references undeclared core type '" + ctype + "'",
                              "task:" + id, "declare core type '" + ctype + "' in configuration.cores");
                }
            }
            for (const auto &[cid, segs] : task->time_by_core)
            {
                (void)segs;
                if (cid < 0 || cid > max_core)
                {
                    add_error("E-VAL-009",
                              "Node " + id + " time_by_core references invalid core " + std::to_string(cid),
                              "task:" + id, "use core ids in [0, num_cpus-1]");
                }
            }
            for (const auto &[ctype, segs] : task->segments_by_core_type)
            {
                (void)segs;
                if (!defined_core_types.contains(ctype))
                {
                    add_error("E-VAL-009",
                              "Node " + id + " segments_by_core_type references undeclared core type '" + ctype + "'",
                              "task:" + id, "declare core type '" + ctype + "' in configuration.cores");
                }
            }
            for (const auto &[cid, segs] : task->segments_by_core)
            {
                (void)segs;
                if (cid < 0 || cid > max_core)
                {
                    add_error("E-VAL-009",
                              "Node " + id + " segments_by_core references invalid core " + std::to_string(cid),
                              "task:" + id, "use core ids in [0, num_cpus-1]");
                }
            }

            if (!is_valid_wcet_kind(task->wcet.kind))
            {
                add_error("E-VAL-012",
                          "Invalid wcet_kind for node " + id + ": '" + task->wcet.kind +
                              "' (expected model, certified, measured, estimated, or pending)",
                          "task:" + id, "use model, certified, measured, estimated, or pending");
            }

            for (const std::string &lock : task->locks)
            {
                if (!defined_locks.contains(lock))
                {
                    add_error("E-VAL-013", "Node " + id + " uses undefined lock: " + lock, "lock:" + lock,
                              "add the lock to configuration.shared_locks or remove it from the task");
                }
                const LockKind lk = graph.lock_kind_of(lock);
                if (lk == LockKind::Unknown)
                {
                    add_error("E-VAL-014",
                              "Node " + id + " uses invalid lock prefix '" + lock +
                                  "': must start with 'mutex', 'spin', or 'sem', or declare kind in resources",
                              "lock:" + lock,
                              "rename the lock or declare kind in configuration.resources");
                }
                else if (task->is_isr && lk != LockKind::Spin)
                {
                    add_error("E-VAL-015",
                              "Interrupt (ISR) node " + id + " cannot acquire blocking lock '" + lock +
                                  "' (only spinlocks are permitted inside ISRs)",
                              "task:" + id, "use a spinlock or move blocking work to a deferred bottom-half task");
                }
            }

            const auto validate_explicit_seg_list = [&](const std::vector<TaskSegment> &segs,
                                                        const std::string &ctx_label) {
                std::set<std::string> held_locks;
                for (std::size_t si = 0; si < segs.size(); ++si)
                {
                    const TaskSegment &step = segs[si];
                    if (step.kind == SegmentKind::Unknown)
                    {
                        add_error("E-VAL-015",
                                  "Node " + id + ctx_label + " segment #" + std::to_string(si) +
                                      " has unknown kind '" + step.raw_kind + "'",
                                  "task:" + id, "use 'compute', 'suspend', 'acquire', or 'release'");
                    }
                    else if (step.kind == SegmentKind::Compute || step.kind == SegmentKind::Suspend)
                    {
                        if (step.min < 0 || step.min > step.max)
                        {
                            add_error("E-VAL-016",
                                      "Invalid time interval for node " + id + ctx_label + " segment #" +
                                          std::to_string(si) + ": [" + std::to_string(step.min) + ", " +
                                          std::to_string(step.max) + "]",
                                      "task:" + id, "ensure 0 <= min <= max");
                        }
                        if (step.kind == SegmentKind::Suspend)
                        {
                            if (task->is_isr)
                            {
                                add_error("E-VAL-015",
                                          "Interrupt (ISR) node " + id + " cannot contain self-suspension segments",
                                          "task:" + id, "move blocking/wait segments to a deferred task");
                            }
                            if (step.disable_irq)
                            {
                                add_error("E-VAL-015",
                                          "Node " + id + ctx_label + " segment #" + std::to_string(si) +
                                              " cannot set disable_irq on a suspend segment",
                                          "task:" + id, "remove disable_irq from off-CPU suspend segments");
                            }
                            for (const std::string &lk : held_locks)
                            {
                                if (graph.lock_kind_of(lk) == LockKind::Spin)
                                {
                                    add_error("E-VAL-015",
                                              "Node " + id + " cannot self-suspend while holding spinlock '" + lk + "'",
                                              "task:" + id, "release the spinlock before a suspend segment");
                                }
                            }
                        }
                    }
                    else if (step.kind == SegmentKind::Acquire)
                    {
                        if (!defined_locks.contains(step.lock))
                        {
                            add_error("E-VAL-013", "Node " + id + " acquires undefined lock: " + step.lock,
                                      "lock:" + step.lock, "declare the lock in configuration.resources/shared_locks");
                        }
                        const LockKind lk = graph.lock_kind_of(step.lock);
                        if (lk == LockKind::Unknown)
                        {
                            add_error("E-VAL-014",
                                      "Node " + id + " acquires lock '" + step.lock + "' with unknown kind",
                                      "lock:" + step.lock, "declare kind in configuration.resources");
                        }
                        else if (task->is_isr && lk != LockKind::Spin)
                        {
                            add_error("E-VAL-015",
                                      "Interrupt (ISR) node " + id + " cannot acquire blocking lock '" + step.lock +
                                          "' (only spinlocks are permitted inside ISRs)",
                                      "task:" + id, "use a spinlock or move blocking work to a deferred task");
                        }
                        if (!held_locks.insert(step.lock).second)
                        {
                            add_error("E-VAL-015",
                                      "Node " + id + " re-acquires lock '" + step.lock + "' while already holding it",
                                      "task:" + id, "release '" + step.lock + "' before acquiring it again");
                        }
                    }
                    else if (step.kind == SegmentKind::Release)
                    {
                        if (!defined_locks.contains(step.lock))
                        {
                            add_error("E-VAL-013", "Node " + id + " releases undefined lock: " + step.lock,
                                      "lock:" + step.lock, "declare the lock in configuration.resources/shared_locks");
                        }
                        if (held_locks.erase(step.lock) == 0)
                        {
                            add_error("E-VAL-015",
                                      "Node " + id + " releases lock '" + step.lock + "' without holding it",
                                      "task:" + id, "acquire '" + step.lock + "' before releasing it");
                        }
                    }
                }
                if (!held_locks.empty())
                {
                    add_error("E-VAL-015",
                              "Node " + id + ctx_label + " finishes without releasing held lock '" +
                                  *held_locks.begin() + "'",
                              "task:" + id, "add matching release segment(s) before task completion");
                }
            };

            if (task->uses_explicit_segments())
            {
                if (!task->time.empty() || !task->locks.empty())
                {
                    add_error("E-VAL-015",
                              "Node " + id + " mixes explicit 'segments' with legacy 'time'/'locks'", "task:" + id,
                              "use either 'segments' or legacy 'time'+'locks', not both");
                }
                if (!task->segments.empty())
                {
                    validate_explicit_seg_list(task->segments, "");
                }
                for (const auto &[ctype, segs] : task->segments_by_core_type)
                {
                    if (segs.empty())
                    {
                        add_error("E-VAL-015",
                                  "Node " + id + " segments_by_core_type['" + ctype + "'] is empty", "task:" + id,
                                  "provide at least one segment");
                    }
                    else
                    {
                        validate_explicit_seg_list(segs, " (core_type=" + ctype + ")");
                    }
                }
                for (const auto &[cid, segs] : task->segments_by_core)
                {
                    if (segs.empty())
                    {
                        add_error("E-VAL-015",
                                  "Node " + id + " segments_by_core[" + std::to_string(cid) + "] is empty",
                                  "task:" + id, "provide at least one segment");
                    }
                    else
                    {
                        validate_explicit_seg_list(segs, " (core=" + std::to_string(cid) + ")");
                    }
                }
                if (task->segments.empty())
                {
                    for (const int c : graph.effective_allowed_cores(*task))
                    {
                        if (graph.effective_segments_for_core(*task, c).empty())
                        {
                            add_error("E-VAL-015",
                                      "Node " + id + " has no segments profile covering allowed core " +
                                          std::to_string(c),
                                      "task:" + id, "provide default 'segments' or cover all allowed cores/types");
                        }
                    }
                }
            }
            else
            {
                const int expected_count = expected_time_segment_count(task->locks.size());
                const int actual_count = static_cast<int>(task->time.size());
                const bool is_pending = (task->wcet.kind == "pending" && task->time.empty() && !has_time_profiles);
                if (is_pending)
                {
                    if (!allow_pending_time)
                    {
                        add_error("E-VAL-015",
                                  "Node " + id + " has pending timing (wcet_kind='pending' with empty time; expected " +
                                      std::to_string(expected_count) + " interval(s))",
                                  "task:" + id, "fill time with 2*lock_count+1 [min, max] intervals and update wcet_kind");
                    }
                }
                else if (actual_count == 0 && has_time_profiles)
                {
                    for (const int c : graph.effective_allowed_cores(*task))
                    {
                        if (graph.effective_time_for_core(*task, c).empty())
                        {
                            add_error("E-VAL-015",
                                      "Node " + id + " has no time profile covering allowed core " +
                                          std::to_string(c),
                                      "task:" + id, "provide default 'time' or cover all allowed cores/types");
                        }
                    }
                }
                else if (actual_count != expected_count)
                {
                    add_error("E-VAL-015",
                              "Node " + id + " has " + std::to_string(task->locks.size()) + " lock(s) but " +
                                  std::to_string(actual_count) + " time interval(s) (expected " +
                                  std::to_string(expected_count) + ")",
                              "task:" + id, "provide 2*lock_count+1 time intervals (pre/CS/post per lock)");
                }

                const auto validate_time_list = [&](const std::vector<TimeSegment> &segs, const std::string &ctx_label,
                                                    bool allow_empty) {
                    if (segs.empty())
                    {
                        if (!allow_empty)
                        {
                            add_error("E-VAL-015",
                                      "Node " + id + ctx_label + " has an empty time profile (expected " +
                                          std::to_string(expected_count) + " interval(s))",
                                      "task:" + id, "provide 2*lock_count+1 time intervals");
                        }
                        return;
                    }
                    if (static_cast<int>(segs.size()) != expected_count)
                    {
                        add_error("E-VAL-015",
                                  "Node " + id + ctx_label + " has " + std::to_string(segs.size()) +
                                      " time interval(s) (expected " + std::to_string(expected_count) + ")",
                                  "task:" + id, "provide 2*lock_count+1 time intervals");
                    }
                    for (const TimeSegment &seg : segs)
                    {
                        if (seg.min < 0 || seg.min > seg.max)
                        {
                            add_error("E-VAL-016",
                                      "Invalid time interval for node " + id + ctx_label + ": " + format_segment(seg),
                                      "task:" + id, "ensure each interval is [min, max] with 0 <= min <= max");
                        }
                    }
                };
                validate_time_list(task->time, "", true);
                for (const auto &[ctype, segs] : task->time_by_core_type)
                {
                    validate_time_list(segs, " (core_type=" + ctype + ")", false);
                }
                for (const auto &[cid, segs] : task->time_by_core)
                {
                    validate_time_list(segs, " (core=" + std::to_string(cid) + ")", false);
                }
            }
            continue;
        }

        const auto &sync = std::get<SyncNodeSpec>(node);
        is_task_by_id.try_emplace(id, false);
        if (sync.kind == SyncNodeSpec::Kind::Unknown)
        {
            add_error("E-VAL-005", "Unknown node type: " + sync.raw_type + " for node " + id, "node:" + id,
                      "use one of: task, fork, join, empty");
        }

        for (const std::string &lock : sync.locks)
        {
            if (!defined_locks.contains(lock))
            {
                add_error("E-VAL-013", "Node " + id + " uses undefined lock: " + lock, "lock:" + lock,
                          "add the lock to configuration.shared_locks or remove it from the task");
            }
            if (graph.lock_kind_of(lock) == LockKind::Unknown)
            {
                add_error("E-VAL-014",
                          "Node " + id + " uses invalid lock prefix '" + lock +
                              "': must start with 'mutex', 'spin', or 'sem', or declare kind in resources",
                          "lock:" + lock, "rename the lock or declare kind in configuration.resources");
            }
        }

        if (sync.parsed_time_count > 0 && (sync.time.min < 0 || sync.time.min > sync.time.max))
        {
            add_error("E-VAL-016", "Invalid time interval for node " + id + ": " + format_segment(sync.time),
                      "task:" + id, "ensure each interval is [min, max] with 0 <= min <= max");
        }

        if (sync.kind == SyncNodeSpec::Kind::Fork || sync.kind == SyncNodeSpec::Kind::Join)
        {
            const std::string kind_str = sync.kind == SyncNodeSpec::Kind::Fork ? "fork" : "join";
            if (!sync.locks.empty())
            {
                add_warning("E-VAL-028", "Node " + id + " is " + kind_str + " but declares locks (ignored)",
                            "node:" + id, "remove locks from fork/join nodes");
            }
            if (sync.parsed_time_count > 1)
            {
                add_warning("E-VAL-029",
                            "Node " + id + " is " + kind_str + " with multiple time intervals; only the first is used",
                            "node:" + id, "keep at most one time interval for a fork/join node");
            }
            if (sync.has_core && sync.core != kControlCore && (sync.core < 0 || sync.core > max_core))
            {
                add_error("E-VAL-017",
                          "Invalid core number for " + kind_str + " node " + id + ": " + std::to_string(sync.core) +
                              " (valid: -1 for control core, or 0-" + std::to_string(max_core) + ")",
                          "node:" + id, "use -1 (control core) or a core in [0, num_cpus-1]");
            }
        }
    }

    for (const EdgeSpec &edge : graph.edges)
    {
        const std::string edge_subject = "edge:" + edge.source + "->" + edge.target;
        const bool src_known = node_ids.contains(edge.source);
        const bool tgt_known = node_ids.contains(edge.target);
        if (!src_known)
        {
            add_error("E-VAL-018", "Edge references unknown source node: " + edge.source, edge_subject,
                      "add a node with this id or fix the edge source");
        }
        if (!tgt_known)
        {
            add_error("E-VAL-019", "Edge references unknown target node: " + edge.target, edge_subject,
                      "add a node with this id or fix the edge target");
        }
        if (edge.kind == EdgeKind::Unknown)
        {
            add_error("E-VAL-034", "Unknown edge kind '" + edge.raw_kind + "' on edge " + edge.source + "->" + edge.target,
                      edge_subject, "use 'precedence', 'branch', 'dataflow', or 'channel'");
        }
        if (edge.delay_min.has_value() || edge.delay_max.has_value())
        {
            const int dmin = edge.delay_min.value_or(0);
            const int dmax = edge.delay_max.value_or(dmin);
            if (dmin < 0 || dmin > dmax)
            {
                add_error("E-VAL-016",
                          "Invalid edge delay [" + std::to_string(dmin) + ", " + std::to_string(dmax) + "] on " +
                              edge.source + "->" + edge.target,
                          edge_subject, "ensure 0 <= delay_min <= delay_max");
            }
        }
        if (edge.payload_bytes.has_value() && *edge.payload_bytes < 0)
        {
            add_error("E-VAL-016",
                      "Invalid payload_bytes (" + std::to_string(*edge.payload_bytes) + ") on edge " + edge.source +
                          "->" + edge.target,
                      edge_subject, "set payload_bytes >= 0");
        }
        if (edge.kind == EdgeKind::Channel)
        {
            if (src_known && !is_task_by_id.at(edge.source))
            {
                add_error("E-VAL-033", "Channel edge source must be a task/ISR node: " + edge.source, edge_subject,
                          "connect channel edges between task/ISR nodes");
            }
            if (tgt_known && !is_task_by_id.at(edge.target))
            {
                add_error("E-VAL-033", "Channel edge target must be a task/ISR node: " + edge.target, edge_subject,
                          "connect channel edges between task/ISR nodes");
            }
            const int cap = edge.buffer_size.value_or(1);
            if (edge.buffer_size.has_value() && *edge.buffer_size < 1)
            {
                add_error("E-VAL-001",
                          "Channel edge buffer_size must be >= 1 on " + edge.source + "->" + edge.target, edge_subject,
                          "set buffer_size to a positive integer");
            }
            if (edge.initial_tokens < 0 || (cap >= 1 && edge.initial_tokens > cap))
            {
                add_error("E-VAL-001",
                          "Channel edge initial_tokens (" + std::to_string(edge.initial_tokens) + ") outside [0, " +
                              std::to_string(cap) + "] on " + edge.source + "->" + edge.target,
                          edge_subject, "set initial_tokens within [0, buffer_size]");
            }
            if (edge.overrun_policy.has_value() && *edge.overrun_policy == OverrunPolicy::Unknown)
            {
                add_error("E-VAL-034",
                          "Unknown channel overrun_policy '" + edge.raw_overrun_policy + "' on " + edge.source + "->" +
                              edge.target,
                          edge_subject, "use 'drop', 'queue', or 'abort'");
            }
        }
        else
        {
            if (edge.buffer_size.has_value() || edge.initial_tokens != 0 || edge.overrun_policy.has_value())
            {
                add_error("E-VAL-033",
                          "buffer_size/initial_tokens/overrun_policy are only valid on kind='channel' edges (" +
                              edge.source + "->" + edge.target + ")",
                          edge_subject, "set edge kind to 'channel' or remove buffer fields");
            }
            if (edge.kind == EdgeKind::Dataflow)
            {
                if (src_known && !is_task_by_id.at(edge.source))
                {
                    add_error("E-VAL-033", "Dataflow edge source must be a task/ISR node: " + edge.source,
                              edge_subject, "connect dataflow edges between task/ISR nodes");
                }
                if (tgt_known && !is_task_by_id.at(edge.target))
                {
                    add_error("E-VAL-033", "Dataflow edge target must be a task/ISR node: " + edge.target,
                              edge_subject, "connect dataflow edges between task/ISR nodes");
                }
            }
        }
    }

    for (const StartBinding &start : graph.start_bindings)
    {
        if (!node_ids.contains(start.task))
        {
            add_error("E-VAL-020", "Start task references unknown node: " + start.task, "task:" + start.task,
                      "reference an existing node id");
            continue;
        }
        if (!is_task_by_id.at(start.task))
        {
            add_error("E-VAL-021", "Start task must reference a task node: " + start.task, "task:" + start.task,
                      "reference a node with type 'task'");
            continue;
        }
        if (start.tokens < 0)
        {
            add_error("E-VAL-022", "Start task token count must be non-negative: " + start.task, "task:" + start.task,
                      "set tokens to a non-negative integer");
        }
        if (start.tokens > 0 && graph.has_incoming_edge(start.task))
        {
            add_warning("E-VAL-030", "Start task " + start.task + " has predecessor edges", "task:" + start.task,
                        "remove predecessor edges or remove the start binding");
        }
    }

    for (const std::string &end_task : graph.end_tasks)
    {
        if (!node_ids.contains(end_task))
        {
            add_error("E-VAL-023", "End task references unknown node: " + end_task, "task:" + end_task,
                      "reference an existing node id");
            continue;
        }
        if (!is_task_by_id.at(end_task))
        {
            add_error("E-VAL-024", "End task must reference a task node: " + end_task, "task:" + end_task,
                      "reference a node with type 'task'");
            continue;
        }
        if (graph.has_outgoing_edge(end_task))
        {
            add_warning("E-VAL-031", "End task " + end_task + " has successor edges", "task:" + end_task,
                        "remove successor edges or remove the end binding");
        }
    }

    std::set<std::string> periodic_tasks_seen;
    for (const PeriodicBinding &periodic : graph.periodic_bindings)
    {
        if (!node_ids.contains(periodic.task))
        {
            add_error("E-VAL-025", "Periodic task references unknown node: " + periodic.task, "task:" + periodic.task,
                      "reference an existing node id");
            continue;
        }
        if (!is_task_by_id.at(periodic.task))
        {
            add_error("E-VAL-026", "Periodic task must reference a task node: " + periodic.task,
                      "task:" + periodic.task, "reference a node with type 'task'");
            continue;
        }
        if (!periodic_tasks_seen.insert(periodic.task).second)
        {
            add_error("E-VAL-027", "Duplicate periodic binding for task: " + periodic.task, "task:" + periodic.task,
                      "keep at most one periodic/sporadic release binding per task");
            continue;
        }
        if (periodic.period <= 0)
        {
            add_error("E-VAL-027", "Periodic task period must be positive: " + periodic.task, "task:" + periodic.task,
                      "set a positive period for the periodic binding");
        }
        if (periodic.offset < 0)
        {
            add_error("E-VAL-027", "Periodic task offset must be non-negative: " + periodic.task,
                      "task:" + periodic.task, "set offset >= 0");
        }
        if (periodic.jitter < 0)
        {
            add_error("E-VAL-027", "Periodic task jitter must be non-negative: " + periodic.task,
                      "task:" + periodic.task, "set jitter >= 0");
        }
    }

    std::set<std::string> chain_ids;
    for (const EndToEndChain &chain : graph.chains)
    {
        if (chain.id.empty() || !chain_ids.insert(chain.id).second)
        {
            add_error("E-VAL-004", "Duplicate or empty chain ID: " + chain.id, "chain:" + chain.id,
                      "give each end-to-end chain a unique non-empty id");
        }
        if (chain.tasks.empty())
        {
            add_error("E-VAL-033", "End-to-end chain '" + chain.id + "' has no tasks", "chain:" + chain.id,
                      "list at least one task id in chain.tasks");
        }
        for (const std::string &tname : chain.tasks)
        {
            if (!node_ids.contains(tname))
            {
                add_error("E-VAL-020", "Chain '" + chain.id + "' references unknown task: " + tname,
                          "chain:" + chain.id, "reference existing task IDs");
            }
            else if (!is_task_by_id.at(tname))
            {
                add_error("E-VAL-021", "Chain '" + chain.id + "' must reference task nodes: " + tname,
                          "chain:" + chain.id, "reference nodes with type 'task'");
            }
        }
        if (chain.has_deadline && chain.deadline < 0)
        {
            add_error("E-VAL-007", "Invalid deadline for chain '" + chain.id + "': " + std::to_string(chain.deadline),
                      "chain:" + chain.id, "set chain deadline >= 0");
        }
        if (chain.semantics == ChainSemantics::Unknown)
        {
            add_error("E-VAL-034",
                      "Unknown semantics '" + chain.raw_semantics + "' for chain '" + chain.id + "'",
                      "chain:" + chain.id, "use 'precedence', 'data_age', or 'reaction_time'");
        }
    }

    const bool has_tasks =
        std::any_of(graph.nodes().begin(), graph.nodes().end(), [](const Node &n) { return as_task(n) != nullptr; });
    if (!has_tasks && !graph.nodes().empty())
    {
        add_warning("E-VAL-032", "No task nodes found in graph", "system:nodes",
                    "add at least one node with type 'task'");
    }

    return result;
}

std::vector<PendingMeasurement> collect_pending_measurements(const Graph &graph)
{
    std::vector<PendingMeasurement> pending;
    for (const Node &node : graph.nodes())
    {
        const auto *task = as_task(node);
        if (task == nullptr || task->wcet.kind != "pending" || !task->time.empty() || !task->segments.empty() ||
            !task->time_by_core_type.empty() || !task->time_by_core.empty() ||
            !task->segments_by_core_type.empty() || !task->segments_by_core.empty())
        {
            continue;
        }
        PendingMeasurement entry;
        entry.task = task->id;
        entry.expected_segments = expected_time_segment_count(task->locks.size());
        entry.locks = task->locks;
        entry.wcet_method = task->wcet.method;
        entry.wcet_artifact = task->wcet.artifact;
        pending.push_back(std::move(entry));
    }
    return pending;
}

} // namespace ptpn::tdg
