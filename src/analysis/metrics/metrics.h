#ifndef ANALYSIS_METRICS_METRICS_H
#define ANALYSIS_METRICS_METRICS_H

#include <optional>
#include <string>
#include <vector>

#include "analysis/reachability/ptpn_analysis.h"
#include "model/petri.h"

namespace state_class {

// A possibly-unbounded non-negative time value. `infinite` overrides `value`.
struct TimeValue {
  long long value = 0;
  bool infinite = false;

  [[nodiscard]] std::string to_string() const;
};

// Three-valued deadline verdict: `Misses` and `Meets` are certified by the
// analysis, `Unknown` means neither could be proven (incomplete graph, or the
// certified bounds straddle the deadline).
enum class DeadlineVerdict { Meets, Misses, Unknown };

// Overall schedulability verdict. `Schedulable` requires every observed
// deadline to be met on a complete analysis; `Unschedulable` requires a proven
// counterexample (deadline miss, starvation, or deadlock); everything else is
// `Unknown`.
enum class Schedulability { Schedulable, Unschedulable, Unknown };

inline const char* deadline_verdict_to_string(DeadlineVerdict verdict) {
  switch (verdict) {
    case DeadlineVerdict::Meets:
      return "meets";
    case DeadlineVerdict::Misses:
      return "misses";
    case DeadlineVerdict::Unknown:
    default:
      return "unknown";
  }
}

inline const char* schedulability_to_string(Schedulability value) {
  switch (value) {
    case Schedulability::Schedulable:
      return "schedulable";
    case Schedulability::Unschedulable:
      return "unschedulable";
    case Schedulability::Unknown:
    default:
      return "unknown";
  }
}

// Per-task performance metrics derived from the reachability graph. All times
// are sound bounds over the symbolic state classes; `wcrt_exact` marks the
// values that are certified exact (see docs/usage.md, "Metrics and verdicts").
struct TaskMetrics {
  std::string name;
  int core = -1;
  int priority = 0;
  int wcet = 0;
  int bcet = 0;
  int period = 0;
  int deadline = 0;

  bool observed = false;  // at least one activation seen in the graph
  int activations = 0;    // number of release events observed

  TimeValue wcrt;     // worst-case response time (exact when wcrt_exact)
  TimeValue wcrt_lb;  // certified lower bound for the same quantity
  // True when the certified interval collapses (wcrt_lb == wcrt). A false
  // value does NOT prove that `wcrt` is inexact; it only means the interval
  // did not certify exactness.
  bool wcrt_interval_tight = false;
  // True when `wcrt` is the exact worst-case response time: the complete,
  // unreduced graph carries release-clock observations and the value did not
  // reach the analysis cap. False means `wcrt` is a bound.
  bool wcrt_exact = false;
  // True when the observed response reached the analysis cap (the task's
  // deadline + 1): the true WCRT is at least `wcrt_lb`, but the analysis
  // stopped refining once the deadline was exceeded.
  bool wcrt_capped = false;
  TimeValue bcrt;                // best-case response time
  TimeValue jitter;              // wcrt - bcrt
  TimeValue worst_interference;  // max time suspended by higher priority
  TimeValue worst_blocking;      // max time blocked by lower priority (inversion)
  int max_preemptions = 0;       // max active->suspended transitions per activation
  int max_in_flight = 0;         // max simultaneous tokens across this task's chain

  bool has_deadline = false;
  // Proven deadline miss: the certified lower bound exceeds the deadline, the
  // observed response reached the cap, or the job provably never completes.
  // An upper bound that merely exceeds the deadline does not set this.
  bool deadline_missed = false;
  // Three-valued deadline verdict. `Unknown` when neither a miss nor a meet can
  // be certified (incomplete graph, or the bounds straddle the deadline).
  DeadlineVerdict verdict = DeadlineVerdict::Unknown;
  // Witness for a proven miss: transition names from a release to the
  // worst-case completion edge (empty when not applicable).
  std::vector<std::string> worst_case_path;
  TimeValue slack;               // deadline - wcrt (only when has_deadline)
  int jobs_per_hyperperiod = 0;  // hyperperiod / period (0 if aperiodic)

  // Periodic local deadlock: the current instance stays pending forever while
  // the system keeps making periodic progress (see the paper's SCC criterion).
  bool local_deadlock = false;
  size_t local_deadlock_scc_size = 0;
  struct PeriodicStep {
    size_t transition_id;
    std::string transition;
    int delay;
    std::vector<size_t> active_after;
  };
  struct PeriodicCertificate {
    std::vector<size_t> initial_active;
    std::vector<PeriodicStep> prefix;
    std::vector<PeriodicStep> cycle;
    long long cycle_duration = 0;
  };
  std::optional<PeriodicCertificate> periodic_certificate;
};

// Per-lock contention metrics.
struct LockMetrics {
  std::string name;
  TimeValue worst_hold;  // longest single critical-section dwell
  TimeValue total_hold;  // total time the lock is held (graph-wide upper bound)
  TimeValue total_wait;  // total time some task waits for the held lock
};

// Per-core utilisation. `graph_busy_fraction` is an approximate state-class
// average; the [util_min, util_max] interval is the analytic C/T bound.
struct CoreMetrics {
  int core = -1;
  double util_min = 0.0;
  double util_max = 0.0;
  double graph_busy_fraction = 0.0;
};

// Horizon metadata carried from the reachability builder. When the horizon
// actually pruned expansions, every conclusion that needs the complete graph
// (deadlocks, schedulability, SCCs, steady-cycle utilisation) is uncertified:
// state classes at the horizon boundary intentionally have no outgoing edges,
// so they must not be mistaken for deadlocks.
struct HorizonInfo {
  bool enabled = false;
  long long bound = 0;
  bool truncated = false;
  size_t pruned_states = 0;
};

struct MetricsReport {
  bool periodic_certification = false;
  // Present for a task-scoped response query.
  std::string response_task;
  std::string response_kind;
  size_t response_dominated = 0;
  bool exact = true;  // built under EQUALITY canonicalization
  // False when the graph was built with a state-merging reduction (for
  // example ReductionMode::UPPER_BOUND). In that case `wcrt` remains a sound
  // upper bound, but the lower bounds derived from the same over-approximated
  // graph (notably `wcrt_lb`) are not certified for the original state space
  // and are reported as unavailable.
  bool wcrt_lb_valid = true;
  // True when every observed task's `wcrt` is the exact worst-case response
  // time (see TaskMetrics::wcrt_exact).
  bool wcrt_exact = false;
  size_t states = 0;
  size_t transitions = 0;
  bool truncated = false;

  HorizonInfo horizon;
  // False when horizon pruned expansions, so deadlock/schedulability/SCC
  // results were not computed. WCRT bounds remain valid only under the
  // documented assumption that the horizon is an upper bound on WCRT.
  bool deadlock_analysis_certified = true;

  bool bounded = true;
  std::vector<int> max_tokens_per_place;     // index -> max tokens observed
  std::vector<std::string> overflow_places;  // places exceeding capacity

  std::vector<size_t> deadlock_states;  // ids of illegitimate sinks
  // True only when the system is proven schedulable: no proven miss, no
  // deadlock, and a complete analysis. Use `schedulability` for the tri-state.
  bool schedulable = true;
  Schedulability schedulability = Schedulability::Schedulable;

  std::vector<TaskMetrics> tasks;
  std::vector<LockMetrics> locks;
  std::vector<CoreMetrics> cores;

  bool has_steady_cycle = false;
  size_t recurrent_scc_size = 0;
  long long hyperperiod = 0;  // lcm of task periods (0 if none)
};

// Computes performance metrics from an already-built state-class graph plus the
// lowered net. Task-level metrics rely on net.task_info and the TDG naming
// conventions; a direct .ptpn net (empty task_info) yields structural metrics
// only.
class MetricsAnalyzer {
 public:
  // `wcrt_lb_valid` is false for graphs built with a state-merging reduction:
  // WCRT stays a certified upper bound, but lower bounds obtained from the same
  // over-approximated graph must not be reported (they are serialized as null).
  //
  // The single-vertex overload treats `initial` as the only initial class.
  // Pass every vertex from StateClassReachabilityGraph::get_initial_vertices()
  // through the vector overload so that nondeterministic initial active sets
  // (equal-priority transitions, EDF/FIFO/LLF ties) are all covered.
  MetricsAnalyzer(const SCGraph& graph, const petri::PTPN& net, SCVertex initial, bool exact,
                  bool wcrt_lb_valid = true);
  MetricsAnalyzer(const SCGraph& graph, const petri::PTPN& net,
                  const std::vector<SCVertex>& initial_vertices, bool exact,
                  bool wcrt_lb_valid = true);

  // Records the reachability builder's horizon configuration. Call before
  // analyze(). The analyzer will refuse to certify deadlock/SCC results when
  // the horizon truncated expansion.
  void set_horizon_info(HorizonInfo info);

  // Declares that the graph carries completion observations
  // (FiringEdge::observed_response from release clocks). WCRT is then read
  // from the completion edges instead of the dwell DP.
  void set_completion_observation(bool enabled, bool saturate = true);

  // Records that the reachability graph was truncated at the max-states bound.
  // "Meets" verdicts and starvation conclusions are then uncertifiable; proven
  // misses stay valid because they are witnessed by the explored prefix.
  void set_graph_truncated(bool truncated);
  void set_certified_deadlock_vertex(std::optional<SCVertex> vertex);

  // Use the symbolic SCCs only to find candidates, then require a concrete
  // positive-time replay to certify periodic noncompletion.
  void set_periodic_certification(bool enabled);

  // Declares task groups that the reachability graph proved interchangeable
  // (StateClassReachabilityGraph::symmetry_task_groups()). Timing values are
  // pooled within each group: the members are symmetric, so they share the
  // same true WCRT/BCRT, and the representative-labelled quotient may expose
  // only part of the group's paths to any single member. Leave empty for an
  // unreduced graph.
  void set_symmetry_task_groups(std::vector<std::vector<std::string>> groups);

  [[nodiscard]] MetricsReport analyze();


 private:
  // Flattened view of one task's static topology in the net.
  struct TaskTopology {
    std::string name;
    int core = -1;
    int priority = 0;
    std::vector<size_t> chain_places;       // entry, ready, seg_done, hold, exit
    std::vector<size_t> chain_transitions;  // get_core, exec*, lock*
    std::vector<size_t> exec_transitions;   // timed execution segments
    size_t entry_place = 0;
    size_t end_place = 0;
    bool has_end = false;
  };

  // Flattened, DP-friendly view of one edge. dwell_* use INF_TIME for infinity.
  struct Edge {
    size_t target = 0;
    int transition_id = -1;
    int dwell_min = 0;
    int dwell_max = 0;
    int observed_response = INF_TIME;
  };

  const SCGraph& graph_;
  const petri::PTPN& net_;
  // All initial state classes. Timing paths start from every one of them; a
  // t=0 release is still a single activation even when several initial classes
  // carry the task's entry token.
  std::vector<SCVertex> initial_vertices_;
  bool exact_;
  bool wcrt_lb_valid_;
  HorizonInfo horizon_;
  bool observation_ = false;
  bool saturate_observation_ = true;
  bool graph_truncated_ = false;
  std::optional<SCVertex> certified_deadlock_vertex_;
  bool periodic_certification_ = false;
  std::vector<std::vector<std::string>> symmetry_task_groups_;

  // True when the explored graph is complete (no max-states or horizon cut):
  // only then are "meets" verdicts and starvation conclusions certifiable.
  [[nodiscard]] bool graph_complete() const {
    return !graph_truncated_ && !horizon_.truncated;
  }

  size_t num_vertices_ = 0;
  std::vector<std::vector<Edge>> out_edges_;         // per vertex
  std::vector<const DiscreteLayout*> discrete_of_;   // per vertex (arena-interned)
  std::vector<TaskTopology> tasks_;
  std::vector<int> transition_task_;  // transition -> task index
  std::vector<bool> transition_is_exec_;
  std::vector<std::string> place_lock_;  // place -> lock name ("" none)

  void flatten_graph();
  void build_topology();

  // Predicates over a vertex.
  [[nodiscard]] bool task_in_flight(const TaskTopology& task, size_t v) const;
  [[nodiscard]] bool task_pending(const TaskTopology& task, size_t v) const;
  [[nodiscard]] bool task_active(const TaskTopology& task, size_t v) const;
  [[nodiscard]] bool task_suspended(const TaskTopology& task, size_t v) const;
  [[nodiscard]] bool core_busy(int core, size_t v) const;
  [[nodiscard]] bool task_blocked_by_lower(const TaskTopology& task, size_t v) const;

  void compute_structural(MetricsReport& report);
  void compute_schedulability(MetricsReport& report);
  void compute_task_timing(MetricsReport& report);
  // Pools per-task results within verified symmetry groups. Runs after the
  // per-task passes and before schedulability so deadline/slack and
  // local-deadlock verdicts see the pooled values.
  void apply_symmetry_groups(MetricsReport& report);
  void compute_local_deadlocks(MetricsReport& report);
  void compute_locks(MetricsReport& report);
  void compute_utilisation(MetricsReport& report);

  // Completion observation for one task: the worst response over its completion
  // edges (release-clock sup recorded by the reachability builder).
  struct CompletionObservation {
    bool has_completion = false;
    bool infinite = false;
    bool capped = false;
    long long value = -1;           // worst finite response (-1 = none)
    size_t witness_target = 0;      // successor vertex of the worst completion edge
    size_t witness_transition = 0;  // its transition
  };
  [[nodiscard]] CompletionObservation observe_completions(const TaskTopology& task,
                                                          int cap) const;
  // Transition names along a shortest graph path from any release state to the
  // worst completion edge; the witness for a proven deadline miss.
  [[nodiscard]] std::vector<std::string> build_witness_path(
      const std::vector<size_t>& release_states, size_t target_vertex) const;
};

}  // namespace state_class

#endif  // ANALYSIS_METRICS_METRICS_H
