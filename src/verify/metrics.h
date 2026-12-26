/// @file metrics.h
/// @brief Symbolic State-Class Graph (SCG) verification report types and `MetricsAnalyzer`.
///
/// Computes formally sound verification metrics over `(ZoneGraph, petri::Net)`
/// with optional `LoweringTrace` semantic provenance:
/// - Structural boundedness, channel occupancy/overflow, and LP-certified deadlocks
/// - Per-task and end-to-end chain exact polyhedral WCRT/BCRT/jitter/verdicts
/// - Certified local deadlock / starvation SCCs (`compute_local_deadlocks`)
/// - Continuous post-service suspension duration verification (`compute_suspension_metrics`)
/// - Per-lock hold/contention bounds (`compute_locks`) and core utilization (`compute_utilisation`).

#ifndef PTPN_VERIFY_METRICS_H
#define PTPN_VERIFY_METRICS_H

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/ids.h"
#include "engine/state_class.h"
#include "engine/zone_graph.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "verify/path_witness_lp.h"

namespace ptpn::verify
{

/// Scalar timing bound or duration that may be finite or unbounded (`infinite`).
struct TimeValue
{
    long long value = 0;
    bool infinite = false;

    [[nodiscard]] std::string to_string() const;
};

/// Per-task or per-chain deadline verification verdict.
enum class DeadlineVerdict
{
    Meets,
    Misses,
    Unknown
};

/// System-level schedulability summary across all tasks and chains.
enum class Schedulability
{
    Schedulable,
    Unschedulable,
    Unknown
};

[[nodiscard]] inline const char *deadline_verdict_to_string(DeadlineVerdict verdict) noexcept
{
    switch (verdict)
    {
    case DeadlineVerdict::Meets:
        return "meets";
    case DeadlineVerdict::Misses:
        return "misses";
    case DeadlineVerdict::Unknown:
    default:
        return "unknown";
    }
}

[[nodiscard]] inline const char *schedulability_to_string(Schedulability value) noexcept
{
    switch (value)
    {
    case Schedulability::Schedulable:
        return "schedulable";
    case Schedulability::Unschedulable:
        return "unschedulable";
    case Schedulability::Unknown:
    default:
        return "unknown";
    }
}

enum class SuspensionVerdict
{
    Safe,
    Violated,
    Undecided,
};

[[nodiscard]] inline const char *suspension_verdict_to_string(SuspensionVerdict verdict) noexcept
{
    switch (verdict)
    {
    case SuspensionVerdict::Safe:
        return "safe";
    case SuspensionVerdict::Violated:
        return "violated";
    case SuspensionVerdict::Undecided:
    default:
        return "undecided";
    }
}

struct NonCompletionStep
{
    std::size_t transition_id = 0;
    std::string transition;
    double delay = 0.0;
};

struct WitnessStep
{
    std::string transition;
    double duration = 0.0;
};

struct WitnessStepRecord
{
    std::size_t source_compact_id = 0;
    std::size_t target_compact_id = 0;
    std::size_t transition_id = 0;
    double duration = 0.0;
};

struct WitnessDecompositionEvent
{
    std::size_t step_index = 0;
    std::string transition;
    std::string category;
    double t_start = 0.0;
    double t_end = 0.0;
    double duration = 0.0;
};

struct WitnessDecomposition
{
    bool available = false;
    bool completed = true;
    int recovery_cost_param = 0;
    double total_response = 0.0;
    double initial_queue = 0.0;
    double service_time = 0.0;
    double interruption_time = 0.0;
    double recovery_time = 0.0;
    double spin_wait = 0.0;
    double lock_wait = 0.0;
    double inter_segment_wait = 0.0;
    double other_wait = 0.0;
    double first_dispatch_time = 0.0;
    double first_dispatch_to_completion = 0.0;
    double identity_residual = 0.0;
    int true_resumptions = 0;
    int recovery_firings = 0;
    int preemption_episodes = 0;
    std::vector<WitnessDecompositionEvent> events;
};

struct SuspensionEpisodeWitness
{
    bool ongoing = false;
    bool permanent = false;
    bool unbounded = false;
    double duration = 0.0;
    double prior_service = 0.0;
    std::string attainment = "none";
    std::string segment_transition;
    std::vector<WitnessStep> steps;
};

struct SuspensionMetrics
{
    bool evaluated = false;
    bool has_threshold = false;
    double threshold = 0.0;
    bool has_max_continuous_ub = false;
    bool max_continuous_ub_infinite = false;
    double max_continuous_ub = 0.0;
    bool has_max_continuous_lb = false;
    double max_continuous_lb = 0.0;
    std::string attainment = "none";
    bool has_raw_clock_ub = false;
    double raw_clock_ub = 0.0;
    bool raw_vs_merged_discrepancy = false;
    bool ongoing_violation_found = false;
    bool permanent_suspension_certified = false;
    std::size_t lp_queries_used = 0;
    bool prefix_verified = true;
    SuspensionVerdict verdict = SuspensionVerdict::Undecided;
    std::string verdict_reason;
    std::optional<SuspensionEpisodeWitness> witness;
};

struct NonCompletionCertificate
{
    std::size_t initial_state = 0;
    std::vector<NonCompletionStep> prefix;
    std::vector<NonCompletionStep> cycle;
    double cycle_duration = 0.0;
};

/// Aggregated per-task timing, blocking, spin-wait, and schedulability metrics.
struct TaskMetrics
{
    std::string name;
    int core = kControlCore;
    int priority = 0;
    int wcet = 0;
    int bcet = 0;
    int period = 0;
    int deadline = 0;
    bool is_isr = false;
    int irq_priority = 0;
    bool maskable = true;
    bool nested = false;

    bool observed = false;
    int activations = 0;

    TimeValue wcrt;
    TimeValue wcrt_lb;
    TimeValue raw_dbm_wcrt;
    TimeValue raw_dbm_wcrt_lb;
    TimeValue raw_dbm_bcrt;
    TimeValue r_disp_min;
    TimeValue r_disp_max;
    bool has_completing_branch_bounds = false;
    TimeValue completing_branch_min;
    TimeValue completing_branch_max;
    bool prefix_verified = true;
    std::string prefix_status = "verified";
    std::size_t window_states = 0;
    std::size_t window_edges = 0;
    bool wcrt_interval_tight = false;
    bool wcrt_exact = false;
    bool wcrt_capped = false;
    bool has_completed_wcrt_lb = false;
    TimeValue completed_wcrt_lb;
    bool has_completed_wcrt_ub = false;
    TimeValue completed_wcrt_ub;
    bool non_completion_certified = false;
    std::optional<NonCompletionCertificate> non_completion_certificate;
    std::string wcrt_evidence;
    std::string undecided_reason;
    TimeValue bcrt;
    TimeValue jitter;
    TimeValue worst_interference;
    TimeValue worst_blocking;
    TimeValue worst_initial_wait;
    TimeValue worst_spin_wait;
    int max_preemptions = 0;
    int max_in_flight = 0;

    bool has_deadline = false;
    bool deadline_missed = false;
    DeadlineVerdict verdict = DeadlineVerdict::Unknown;
    bool has_max_response_jitter = false;
    int max_response_jitter = 0;
    DeadlineVerdict jitter_verdict = DeadlineVerdict::Unknown;
    bool jitter_violated = false;
    bool has_max_suspension_bound = false;
    std::vector<std::string> worst_case_path;
    std::vector<WitnessStep> worst_case_trace;
    TimeValue slack;
    int jobs_per_hyperperiod = 0;

    bool local_deadlock = false;
    std::size_t local_deadlock_scc_size = 0;
    std::size_t candidate_scc_count = 0;
    struct PeriodicStep
    {
        std::size_t transition_id = 0;
        std::string transition;
        int delay = 0;
        std::vector<std::size_t> active_after;
    };
    struct PeriodicCertificate
    {
        std::vector<std::size_t> initial_active;
        std::vector<PeriodicStep> prefix;
        std::vector<PeriodicStep> cycle;
        long long cycle_duration = 0;
    };
    std::optional<PeriodicCertificate> periodic_certificate;
    SuspensionMetrics suspension;
    WitnessDecomposition wcrt_decomposition;
};

/// Per-lock hold and contention timing bounds over the symbolic SCG.
/// - `worst_hold`: longest contiguous hold duration (`avail < held_baseline`) via
///   Tarjan SCC + DAG longest-path DP accumulating edge `dwell_max` (including split
///   multi-segment critical sections and preemption while held; `inf` on hold cycles/sinks).
/// - `total_hold`: graph-wide sum of per-state max dwells across held SCG states
///   (aggregate coverage metric, bounded by `inf` whenever `worst_hold` is infinite;
///   guaranteed `>= worst_hold`).
/// - `total_wait`: longest contiguous contended-wait duration (`avail == 0` with at least
///   one task at a `name`-specific request/spin-wait place from `TaskTrace::lock_spans`),
///   computed via the same SCC + DAG longest-path DP so it is invariant to zone splitting.
struct LockMetrics
{
    std::string name;
    TimeValue worst_hold;
    TimeValue total_hold;
    TimeValue total_wait;
};

struct CoreMetrics
{
    int core = kControlCore;
    std::string core_type;
    double speed = 1.0;
    int capacity = 1;
    std::string policy;
    double util_min = 0.0;
    double util_max = 0.0;
    double graph_busy_fraction = 0.0;
};

struct ChannelMetrics
{
    std::string source;
    std::string target;
    int buffer_size = 1;
    int initial_tokens = 0;
    int max_occupancy = 0;
    bool overflow = false;
    /// True iff `overflow` was certified on a non-over-approximated graph (and LP-verified on stopwatch nets).
    bool overflow_certified = false;
    bool drop_on_full = false;
    std::optional<int> payload_bytes;
};

struct HorizonInfo
{
    bool enabled = false;
    long long bound = 0;
    bool truncated = false;
    std::size_t pruned_states = 0;
};

struct TargetTaskAblation
{
    bool evaluated = false;
    std::string task;
    std::size_t window_states = 0;
    std::size_t window_edges = 0;
    double engine_dbm_ms = 0.0;
    double engine_local_lp_ms = 0.0;
    double engine_full_lp_ms = 0.0;
    TimeValue dbm_bcrt;
    TimeValue dbm_wcrt;
    TimeValue local_lp_wcrt;
    TimeValue lp_bcrt;
    TimeValue lp_wcrt;
    bool prefix_verified = false;
    std::string prefix_status;
};

/// End-to-end multi-task chain timing and deadline verdict summary.
struct ChainMetrics
{
    std::string id;
    std::vector<std::string> tasks;
    tdg::ChainSemantics semantics = tdg::ChainSemantics::Precedence;
    int deadline = 0;
    bool has_deadline = false;
    bool observed = false;
    TimeValue bcrt;
    TimeValue wcrt;
    TimeValue wcrt_lb;
    TimeValue jitter;
    TimeValue slack;
    bool wcrt_exact = false;
    bool wcrt_interval_tight = false;
    bool has_completed_wcrt_lb = false;
    TimeValue completed_wcrt_lb;
    bool has_completed_wcrt_ub = false;
    TimeValue completed_wcrt_ub;
    bool non_completion_certified = false;
    std::optional<NonCompletionCertificate> non_completion_certificate;
    std::string wcrt_evidence;
    std::string undecided_reason;
    DeadlineVerdict verdict = DeadlineVerdict::Unknown;
    bool deadline_missed = false;
    std::vector<std::string> worst_case_path;
    std::vector<WitnessStep> worst_case_trace;
};

/// Complete verification report produced by `MetricsAnalyzer::analyze()`.
struct MetricsReport
{
    bool periodic_certification = false;
    std::string response_task;
    std::string response_kind;
    std::size_t response_dominated = 0;
    bool exact = true;
    bool wcrt_lb_valid = true;
    bool wcrt_exact = false;
    std::size_t states = 0;
    std::size_t transitions = 0;
    std::size_t net_places = 0;
    std::size_t net_transitions = 0;
    std::size_t t1_transitions = 0;
    std::size_t t2_transitions = 0;
    std::size_t uniform_2t_clock_slots = 0;
    std::size_t formal_clock_slots = 0;
    std::size_t max_active_clocks = 0;
    std::size_t scg_table_bytes = 0;
    std::size_t peak_clock_dim = 0;
    std::size_t peak_memory_kb = 0;
    double lowering_ms = 0.0;
    double exploration_ms = 0.0;
    double metrics_ms = 0.0;
    double scg_build_ms = 0.0;
    double dbm_query_ms = 0.0;
    double path_lp_ms = 0.0;
    double scc_starv_ms = 0.0;
    TargetTaskAblation target_ablation;
    bool suspension_clocks_projected = true;
    std::size_t peak_projected_suspension_dims = 0;
    std::size_t peak_kept_suspension_dims = 0;
    std::size_t states_with_projected_suspension = 0;
    int recovery_cost = 0;
    std::string time_unit;
    bool truncated = false;

    HorizonInfo horizon;
    bool deadlock_analysis_certified = true;

    bool bounded = true;
    std::vector<int> max_tokens_per_place;
    std::vector<std::string> overflow_places;

    std::vector<std::size_t> deadlock_states;
    bool schedulable = true;
    Schedulability schedulability = Schedulability::Schedulable;

    std::vector<TaskMetrics> tasks;
    std::vector<ChainMetrics> chains;
    std::vector<ChannelMetrics> channels;
    std::vector<LockMetrics> locks;
    std::vector<CoreMetrics> cores;

    bool has_steady_cycle = false;
    std::size_t recurrent_scc_size = 0;
    long long hyperperiod = 0;
};

[[nodiscard]] inline bool is_inf(int value) noexcept
{
    return value == kInfTime;
}

[[nodiscard]] inline DeadlineVerdict deadline_verdict_from_bounds(const TaskMetrics &task, bool graph_complete,
                                                                  bool wcrt_lb_valid, bool infinite_proven = false,
                                                                  bool upper_bound_complete = true) noexcept
{
    if (!task.has_deadline)
    {
        return DeadlineVerdict::Unknown;
    }
    if (infinite_proven || task.non_completion_certified)
    {
        return DeadlineVerdict::Misses;
    }
    if (wcrt_lb_valid && !task.wcrt_lb.infinite && task.wcrt_lb.value > task.deadline)
    {
        return DeadlineVerdict::Misses;
    }
    if (graph_complete && upper_bound_complete && !task.wcrt.infinite && task.wcrt.value <= task.deadline)
    {
        return DeadlineVerdict::Meets;
    }
    return DeadlineVerdict::Unknown;
}

[[nodiscard]] std::vector<long long> tarjan_components(const std::vector<std::vector<std::size_t>> &adjacency,
                                                       const std::vector<char> &in_subgraph);

// Pure state-class metrics analyzer over (ZoneGraph, petri::Net).
// When `trace == nullptr`, yields structural metrics (bounds, sinks, states)
// without assuming any TDG chain structure.
class MetricsAnalyzer
{
  public:
    MetricsAnalyzer(const engine::ZoneGraph &graph, const petri::Net &net, engine::SCVertex initial,
                    const lower::LoweringTrace *trace = nullptr, bool exact = true, bool wcrt_lb_valid = true);
    MetricsAnalyzer(const engine::ZoneGraph &graph, const petri::Net &net,
                    std::span<const engine::SCVertex> initial_vertices, const lower::LoweringTrace *trace = nullptr,
                    bool exact = true, bool wcrt_lb_valid = true);

    void set_horizon_info(HorizonInfo info);
    void set_completion_observation(bool enabled, bool saturate = true);
    void set_exact_wcrt(bool enabled);
    void set_lp_query_budget(std::size_t max_queries);
    void set_graph_truncated(bool truncated);
    void set_certified_deadlock_vertex(std::optional<engine::SCVertex> vertex);
    void set_periodic_certification(bool enabled);
    void set_overflowed_places(std::span<const PlaceId> places);
    void set_symmetry_task_groups(std::vector<std::vector<std::string>> groups);
    void set_suspension_clocks_projected(bool projected);
    void set_check_max_suspension(bool enabled);
    void set_suspension_threshold(std::optional<double> threshold);
    void set_suspension_focus_task(std::string task_name);
    void set_ablate_target_task(std::string task_name);

    [[nodiscard]] MetricsReport analyze();

  private:
    struct TaskTopology
    {
        std::string name;
        int core = kControlCore;
        int priority = 0;
        int wcet = 0;
        int bcet = 0;
        int suspend_min = 0;
        int period = 0;
        int deadline = 0;
        int preemption_cost = 0;
        bool is_isr = false;
        int irq_priority = 0;
        bool maskable = true;
        bool nested = false;
        std::optional<int> max_response_jitter;
        std::optional<double> max_suspension;
        std::vector<std::string> locks;
        std::vector<std::size_t> lock_places;
        std::vector<std::size_t> lock_request_places;
        /// Pairs `(lock_place, request_place)` from `TaskTrace::lock_spans` (both mutex & spinlock).
        std::vector<std::pair<std::size_t, std::size_t>> lock_request_bindings;
        std::vector<std::size_t> all_places;
        std::vector<std::size_t> in_flight_places;
        std::vector<std::size_t> admitted_places;
        std::vector<std::size_t> entry_places;
        std::vector<std::size_t> all_transitions;
        std::vector<std::size_t> exec_transitions;
        std::vector<std::size_t> suspend_transitions;
        std::vector<std::size_t> recovery_transitions;
        std::vector<std::size_t> completion_transitions;
        std::vector<std::size_t> spin_wait_places;
        std::vector<std::size_t> spin_acquire_transitions;
        std::size_t entry_place = 0;
        std::size_t end_place = 0;
        bool has_entry = false;
        bool has_end = false;
        std::optional<std::size_t> periodic_transition;
    };

    struct Edge
    {
        std::size_t target = 0;
        int transition_id = -1;
        int dwell_min = 0;
        int dwell_max = 0;
        int observed_response = -1;
    };

    struct CompletionObservation
    {
        bool has_completion = false;
        bool infinite = false;
        bool capped = false;
        long long value = -1;
        std::size_t witness_target = 0;
        std::size_t witness_transition = 0;
    };

    struct WindowEvalResult
    {
        bool reachable = false;
        bool infinite = false;
        bool exact = true;
        long long value = 0;
        std::vector<std::string> witness_path;
        std::vector<WitnessStep> witness_trace;
        std::vector<WitnessStepRecord> witness_step_records;
        bool has_verified_lb = false;
        long long verified_lb = 0;
        bool has_upper_bound = false;
        long long upper_bound = 0;
        bool has_completing_branch = false;
        long long completing_branch_min = 0;
        long long completing_branch_max = 0;
        bool unbounded_completing = false;
        bool non_completion_certified = false;
        std::optional<NonCompletionCertificate> non_completion_certificate;
        bool budget_exceeded = false;
        bool prefix_unverified = false;
        bool unverified_cycle = false;
        bool has_deadlock_branch = false;
        std::size_t window_states = 0;
        std::size_t window_edges = 0;
    };

    const engine::ZoneGraph &graph_;
    const petri::Net &net_;
    const lower::LoweringTrace *trace_ = nullptr;
    std::vector<engine::SCVertex> initial_vertices_;
    bool exact_ = true;
    bool wcrt_lb_valid_ = true;
    bool exact_wcrt_ = true;
    std::size_t lp_query_budget_ = 4096;
    HorizonInfo horizon_;
    bool observation_ = false;
    bool saturate_observation_ = true;
    bool graph_truncated_ = false;
    std::optional<engine::SCVertex> certified_deadlock_vertex_;
    bool periodic_certification_ = false;
    std::vector<PlaceId> overflowed_places_;
    std::vector<std::vector<std::string>> symmetry_task_groups_;
    bool suspension_clocks_projected_ = true;
    bool check_max_suspension_ = false;
    std::optional<double> suspension_threshold_;
    std::string suspension_focus_task_;
    std::string ablate_target_task_;
    std::vector<engine::JobClockProbe> probes_;

    struct CachedPrefix
    {
        std::size_t initial_id = 0;
        std::vector<ScgPathStep> steps;
    };

    struct CachedPrefixEntry
    {
        std::vector<CachedPrefix> prefixes;
        /// True iff A* prefix search hit depth/count/expansion limits before exhausting all paths.
        bool search_truncated = false;
        /// True iff a cycle was encountered along vertices that can reach the target.
        bool has_cycle_on_reach = false;
    };

    std::size_t num_vertices_ = 0;
    std::vector<std::vector<Edge>> out_edges_;
    std::vector<const engine::DiscreteLayout *> discrete_of_;
    std::vector<std::size_t> scvertex_of_;
    std::vector<std::size_t> initial_compact_ids_;
    std::unordered_set<std::size_t> initial_compact_set_;
    mutable std::vector<std::vector<std::size_t>> graph_rev_adj_;
    mutable bool graph_rev_built_ = false;
    mutable std::unordered_map<std::size_t, CachedPrefixEntry> prefix_cache_;
    std::vector<bool> channel_overflow_certified_;
    std::unordered_map<std::string, bool> task_bcrt_lb_complete_;
    std::unordered_map<std::string, bool> task_bcrt_verified_;
    std::unordered_map<std::string, long long> task_verified_bcrt_ub_;
    bool pre_horizon_lb_valid_ = true;
    std::vector<TaskTopology> tasks_;
    std::vector<int> transition_task_;
    std::vector<bool> transition_is_exec_;

    [[nodiscard]] bool graph_complete() const noexcept
    {
        return !graph_truncated_ && !horizon_.truncated;
    }

    [[nodiscard]] bool has_valid_zones() const noexcept;
    [[nodiscard]] const CachedPrefixEntry &find_simple_prefixes(std::size_t target_v) const;

    void flatten_graph();
    void build_topology();

    [[nodiscard]] bool task_at_entry(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool edge_releases_task(const TaskTopology &task, std::size_t v, const Edge &e) const;
    [[nodiscard]] bool edge_completes_task(const TaskTopology &task, std::size_t v, const Edge &e) const;
    [[nodiscard]] int count_task_in_flight(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_in_flight(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_pending(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_active(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_has_active_recovery(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_suspended(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_interfered(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_waiting_initial(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool task_spinning(const TaskTopology &task, std::size_t v) const;
    [[nodiscard]] bool core_busy(int core, std::size_t v) const;
    [[nodiscard]] bool task_blocked_by_lower(const TaskTopology &task, std::size_t v) const;

    void compute_structural(MetricsReport &report);
    void compute_schedulability(MetricsReport &report);
    void compute_task_timing(MetricsReport &report);
    void compute_chain_timing(MetricsReport &report);
    void apply_symmetry_groups(MetricsReport &report);
    void compute_local_deadlocks(MetricsReport &report);
    void compute_locks(MetricsReport &report);
    void compute_utilisation(MetricsReport &report);
    void compute_suspension_metrics(MetricsReport &report);

    [[nodiscard]] CompletionObservation observe_completions(const TaskTopology &task, int cap) const;
    [[nodiscard]] std::vector<std::string> build_witness_path(const std::vector<std::size_t> &release_states,
                                                              std::size_t target_vertex) const;
    [[nodiscard]] std::vector<std::size_t> collect_release_states(const TaskTopology &task,
                                                                  int *activations_out = nullptr) const;
    [[nodiscard]] WindowEvalResult evaluate_window_lp(
        const std::vector<const TaskTopology *> &stage_tasks, const std::vector<std::size_t> &starts,
        const std::function<double(std::size_t, const Edge &)> &weight_fn,
        const std::function<int(std::size_t, const Edge &)> &ub_fn,
        const std::function<int(std::size_t, const Edge &)> &lb_fn, bool maximize, bool track_witness,
        bool verify_prefixes, bool certify_cycles, bool compute_branch_min = false, double stop_at_lb = -1.0,
        long long active_time_cap = -1, tdg::ChainSemantics semantics = tdg::ChainSemantics::Precedence,
        std::span<const std::optional<std::size_t>> commit_transitions = {},
        bool start_wait_next_release = false, std::span<const char> hop_is_dataflow = {},
        bool track_deadlocks = true) const;
};

} // namespace ptpn::verify

#endif // PTPN_VERIFY_METRICS_H
