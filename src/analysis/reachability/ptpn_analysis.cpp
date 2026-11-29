#include "analysis/reachability/ptpn_analysis.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <queue>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <utility>

#include "analysis/dbm/clock_state.h"
#include "analysis/dbm/dbm_simd.h"
#include "common/unsupported_class.h"

namespace state_class {

namespace {
void hash_combine(size_t& seed, size_t value) {
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

void validate_response_net(const petri::PTPN& net) {
  const auto unsupported = [](const char* reason) {
    return ptpn::UnsupportedClassError(reason, "option:response-dominance");
  };
  const auto policy = net.schedule_policy();
  if ((policy != SchedulePolicy::FIXED && policy != SchedulePolicy::FIXED_PRIOR_WITH_RESUME) ||
      net.tie_mode() != TieMode::FIFO || !net.lock_places().empty()) {
    throw unsupported("--response-dominance requires fixed-priority resume, FIFO ties and no locks");
  }

  // Acyclic and conflict-free, with each place filled at most once. Thus
  // every transition, including each target release, can fire at most once.
  const size_t places = net.num_places();
  const size_t nodes = places + net.num_transitions();
  std::vector<std::vector<size_t>> outgoing(nodes);
  std::vector<size_t> incoming(nodes, 0);
  const auto& initial = net.get_marking();
  if (std::any_of(initial.begin(), initial.end(), [](int tokens) { return tokens > 1; })) {
    throw unsupported("--response-dominance requires at most one initial token per place");
  }
  long long duration_bound = 0;
  for (size_t t = 0; t < net.num_transitions(); ++t) {
    const auto& interval = net.get_transition(petri::TransitionId{t}).time_interval;
    duration_bound += interval.latest;
    if (interval.left_open || interval.right_open || duration_bound >= INF_TIME ||
        net.pre_arcs()[t].empty()) {
      throw unsupported("--response-dominance requires closed times and a finite execution budget");
    }
    for (const auto& [p, weight] : net.pre_arcs()[t]) {
      if (weight != 1 || !outgoing[p].empty()) {
        throw unsupported("--response-dominance requires conflict-free unit input arcs");
      }
      outgoing[p].push_back(places + t);
      ++incoming[places + t];
    }
    for (const auto& [p, weight] : net.post_arcs()[t]) {
      if (weight != 1 || initial[p] != 0 || incoming[p] != 0) {
        throw unsupported("--response-dominance requires at most one token source per place");
      }
      outgoing[places + t].push_back(p);
      ++incoming[p];
    }
  }
  std::vector<size_t> order;
  for (size_t node = 0; node < nodes; ++node) {
    if (incoming[node] == 0) {
      order.push_back(node);
    }
  }
  for (size_t i = 0; i < order.size(); ++i) {
    for (size_t successor : outgoing[order[i]]) {
      if (--incoming[successor] == 0) {
        order.push_back(successor);
      }
    }
  }
  if (order.size() != nodes) {
    throw unsupported("--response-dominance requires an acyclic net");
  }
}
}  // namespace

StateClassReachabilityGraph::StateClassReachabilityGraph(const petri::PTPN& net) : net_(net) {
  set_firing_rule(make_firing_rule(net.schedule_policy(), net));
}

void StateClassReachabilityGraph::set_firing_rule(std::unique_ptr<FiringRule> rule) {
  if (!rule) {
    throw std::invalid_argument("firing rule must not be null");
  }
  if (extrapolation_enabled_ && rule->uses_job_clocks()) {
    throw ptpn::UnsupportedClassError(
        "k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states; disable "
        "extrapolation before installing this rule",
        "option:extrapolation");
  }
  firing_rule_ = std::move(rule);
}

void StateClassReachabilityGraph::set_canonicalization_mode(CanonicalizationMode mode) {
  mode_ = mode;
}

void StateClassReachabilityGraph::set_suspension_clock_projection(bool enabled) {
  suspension_clock_projection_ = enabled;
}

void StateClassReachabilityGraph::set_completion_observation(bool enabled, bool saturate) {
  completion_observation_ = enabled;
  saturate_observation_ = saturate;
}

void StateClassReachabilityGraph::set_response_dominance(const std::string& task) {
  validate_response_net(net_);
  const auto& chains = task_chains();
  const auto it = std::find_if(chains.begin(), chains.end(), [&](const TaskChain& chain) {
    return chain.name == task;
  });
  if (it == chains.end()) {
    throw ptpn::UnsupportedClassError("unknown response-dominance task: " + task, "task:" + task);
  }
  response_dominance_task_ = static_cast<size_t>(it - chains.begin());
  set_completion_observation(true, /*saturate=*/false);
}

bool StateClassReachabilityGraph::observation_active() const {
  return completion_observation_ && firing_rule_ && firing_rule_->supports_completion_observation();
}

bool StateClassReachabilityGraph::include_release_clocks() const {
  return firing_rule_ &&
         (firing_rule_->uses_release_clocks() || observation_active());
}

bool StateClassReachabilityGraph::job_clock_layout() const {
  return include_release_clocks() ||
         (firing_rule_ && firing_rule_->uses_laxity_clocks());
}

int StateClassReachabilityGraph::observation_cap(size_t task) const {
  if (!saturate_observation_) {
    return INF_TIME;
  }
  const std::vector<TaskChain>& tasks = task_chains();
  if (task >= tasks.size()) {
    return INF_TIME;
  }
  const int per_task = task_observation_cap(tasks[task].deadline, tasks[task].period);
  if (per_task != INF_TIME) {
    return per_task;
  }
  // No deadline and no period: fall back to the structural cap so a starved
  // job cannot make the zone space infinite.
  return fallback_observation_cap(net_);
}

int StateClassReachabilityGraph::observe_completion(const StateClass& elapsed, size_t transition,
                                                    const petri::Marking& target_marking) const {
  const std::vector<TaskChain>& tasks = task_chains();
  for (size_t ordinal = 0; ordinal < tasks.size(); ++ordinal) {
    if (response_dominance_task_ != NO_TASK && ordinal != response_dominance_task_) {
      continue;
    }
    const TaskChain& task = tasks[ordinal];
    if (task.exit_place >= target_marking.size() ||
        task.exit_place >= elapsed.marking.size()) {
      continue;
    }
    if (target_marking[task.exit_place] <= elapsed.marking[task.exit_place]) {
      continue;  // this firing does not complete the task
    }
    const int release = elapsed.release_index(ordinal);
    if (release <= 0) {
      return INF_TIME;
    }
    // Fired zone: the elapsed zone intersected with the firing domain
    // h_t >= downSI(t). Surviving clocks keep these values in the successor, so
    // the release-clock sup here is the response time at the firing instant.
    DBM fired = elapsed.zone;
    const size_t hidx = static_cast<size_t>(elapsed.exec_index(transition));
    if (hidx <= 0) {
      return INF_TIME;
    }
    if (!fired.tighten(0, hidx, -effective_earliest(transition))) {
      return INF_TIME;
    }
    return fired.get_constraint(static_cast<size_t>(release), 0);
  }
  return INF_TIME;
}

void StateClassReachabilityGraph::set_reduction_mode(ReductionMode mode) {
  reduction_mode_ = mode;
}

ReductionMode StateClassReachabilityGraph::get_reduction_mode() const {
  return reduction_mode_;
}

size_t StateClassReachabilityGraph::hash_state_with_layout(uint32_t layout_id,
                                                           const DBM& zone) const noexcept {
  size_t seed = ankerl::unordered_dense::detail::wyhash::hash(
      zone.raw_matrix().data(), zone.raw_matrix().size() * sizeof(int));
  hash_combine(seed, layout_id);
  hash_combine(seed, zone.size());
  for (size_t frozen : zone.frozen_clocks()) {
    hash_combine(seed, frozen);
  }
  return seed;
}

void StateClassReachabilityGraph::record_task_overlap(const petri::Marking& marking) {
  if (!stop_on_miss_) {
    return;
  }
  const std::vector<TaskChain>& tasks = task_chains();
  if (task_overlapped_.size() != tasks.size()) {
    task_overlapped_.assign(tasks.size(), 0);
  }
  for (size_t ordinal = 0; ordinal < tasks.size(); ++ordinal) {
    if (task_overlapped_[ordinal] != 0) {
      continue;
    }
    int in_flight = 0;
    for (size_t p : tasks[ordinal].places) {
      if (p == tasks[ordinal].exit_place) {
        continue;
      }
      if (p < marking.size()) {
        in_flight += marking[p];
      }
    }
    if (in_flight > 1) {
      task_overlapped_[ordinal] = 1;
    }
  }
}

bool StateClassReachabilityGraph::check_stop_on_miss_edge(const StateClass& source, size_t transition,
                                                          const petri::Marking& target_marking,
                                                          int observed_response) const {
  (void)transition;
  if (!stop_on_miss_ || !observation_active() || mode_ != CanonicalizationMode::EQUALITY ||
      reduction_mode_ != ReductionMode::NONE || extrapolation_enabled_) {
    return false;
  }
  const std::vector<TaskChain>& tasks = task_chains();
  for (size_t ordinal = 0; ordinal < tasks.size(); ++ordinal) {
    const TaskChain& task = tasks[ordinal];
    if (task.deadline <= 0 || task.exit_place >= target_marking.size() ||
        task.exit_place >= source.marking.size()) {
      continue;
    }
    if (target_marking[task.exit_place] <= source.marking[task.exit_place]) {
      continue;
    }
    if (ordinal < task_overlapped_.size() && task_overlapped_[ordinal] != 0) {
      continue;
    }
    const int cap = observation_cap(ordinal);
    if (observed_response == INF_TIME) {
      return cap != INF_TIME;
    }
    if (observed_response > task.deadline || (cap != INF_TIME && observed_response >= cap)) {
      return true;
    }
  }
  return false;
}

bool StateClassReachabilityGraph::has_work_remaining(SCVertex v) const {
  const auto& marking = graph_.discrete(v).marking;
  for (const TaskChain& task : task_chains()) {
    if (task_in_flight(task, marking)) {
      return true;
    }
  }
  return false;
}

void StateClassReachabilityGraph::set_extrapolation(bool enabled) {
  if (enabled && job_clock_layout()) {
    throw ptpn::UnsupportedClassError(
        "k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states: relaxing "
        "job-clock bounds can merge different scheduling orderings",
        "option:extrapolation");
  }
  extrapolation_enabled_ = enabled;
  if (!enabled) {
    return;
  }
  // Uniform bound k: the largest finite endpoint of any static interval. Any
  // clock value beyond k can never influence a future firing decision.
  int k = 0;
  for (size_t t = 0; t < net_.num_transitions(); ++t) {
    k = std::max(k, effective_earliest(t));
    const int latest = effective_latest(t);
    if (latest != INF_TIME) {
      k = std::max(k, latest);
    }
  }
  extrapolation_k_ = k;
}

CanonicalizationMode StateClassReachabilityGraph::get_canonicalization_mode() const {
  return mode_;
}

void StateClassReachabilityGraph::set_time_horizon(int horizon) {
  if (horizon < 0) {
    throw std::invalid_argument("time horizon must be non-negative");
  }
  horizon_enabled_ = true;
  horizon_ = horizon;
}

void StateClassReachabilityGraph::set_symmetry_reduction(bool enabled) {
  symmetry_enabled_ = enabled;
  symmetry_.reset();
  if (!enabled) {
    return;
  }
  symmetry_ = std::make_unique<TaskSymmetry>(net_);
  spdlog::info(
      "[SCG] Symmetry reduction requested: group_order={}, task_groups={}, "
      "applied={}",
      symmetry_->group_order(), symmetry_->task_groups().size(),
      symmetry_->has_nontrivial_group() ? "true" : "false");
  if (!symmetry_->has_nontrivial_group()) {
    spdlog::info(
        "[SCG] No verified permutations of isomorphic tasks on distinct real "
        "cores; graph is not reduced");
  }
}

bool StateClassReachabilityGraph::symmetry_applied() const {
  return symmetry_ != nullptr && symmetry_->has_nontrivial_group();
}

size_t StateClassReachabilityGraph::symmetry_group_order() const {
  return symmetry_ != nullptr ? symmetry_->group_order() : 1;
}

const std::vector<std::vector<std::string>>& StateClassReachabilityGraph::symmetry_task_groups()
    const {
  static const std::vector<std::vector<std::string>> kEmpty;
  return symmetry_ != nullptr ? symmetry_->task_groups() : kEmpty;
}

void StateClassReachabilityGraph::canonicalize_state(StateClass& state) const {
  if (symmetry_ != nullptr && symmetry_->has_nontrivial_group()) {
    state = symmetry_->canonicalize(std::move(state));
  }
}

bool StateClassReachabilityGraph::find_match(const StateClass& state, uint32_t layout_id,
                                             size_t zone_hash, SCVertex& match) const {
  const size_t dim = state.zone.size();
  const auto& raw = state.zone.raw_matrix();
  const int* cand_ptr = raw.data();
  const size_t total = raw.size();

  if (reduction_mode_ == ReductionMode::UPPER_BOUND) {
    // One-sided merging: a candidate is absorbed only when an already
    // discovered class with the same layout and selected active set has a
    // zone that contains the candidate's zone.
    const uint32_t ma_id = graph_.layouts().get(layout_id).marking_active_id;
    auto it = vertices_by_marking_and_active_.find(ma_id);
    if (it == vertices_by_marking_and_active_.end()) {
      return false;
    }
    for (SCVertex candidate : it->second) {
      if (graph_.layout_id(candidate) != layout_id || graph_.zone_dim(candidate) != dim) {
        continue;
      }
      if (total == 0 || detail::zone_included_in(cand_ptr, graph_.zone_data(candidate), total)) {
        match = candidate;
        return true;
      }
    }
    return false;
  }

  if (mode_ == CanonicalizationMode::EQUALITY) {
    auto it = vertices_by_hash_.find(zone_hash);
    if (it == vertices_by_hash_.end()) {
      return false;
    }
    const size_t byte_len = total * sizeof(int);
    const auto& cand_frozen = state.zone.frozen_clocks();
    for (SCVertex candidate : it->second) {
      if (graph_.layout_id(candidate) != layout_id || graph_.zone_dim(candidate) != dim) {
        continue;
      }
      if (byte_len > 0 && std::memcmp(cand_ptr, graph_.zone_data(candidate), byte_len) != 0) {
        continue;
      }
      const auto* ef = graph_.frozen_clocks(candidate);
      if (ef == nullptr ? !cand_frozen.empty() : *ef != cand_frozen) {
        continue;
      }
      match = candidate;
      return true;
    }
    return false;
  }

  const uint32_t m_id = graph_.layouts().get(layout_id).marking_id;
  auto it = vertices_by_marking_.find(m_id);
  if (it == vertices_by_marking_.end()) {
    return false;
  }
  for (SCVertex candidate : it->second) {
    if (graph_.layout_id(candidate) != layout_id || graph_.zone_dim(candidate) != dim) {
      continue;
    }
    if (total == 0 || detail::zone_included_in(cand_ptr, graph_.zone_data(candidate), total)) {
      match = candidate;
      return true;
    }
  }
  return false;
}

SCVertex StateClassReachabilityGraph::add_state(StateClass state,
                                                std::optional<uint32_t> known_layout_id,
                                                std::optional<size_t> known_zone_hash) {
  state.id = next_id_++;
  record_task_overlap(state.marking);
  const uint32_t lid = known_layout_id.value_or(graph_.layouts().intern(state));
  const auto& layout = graph_.layouts().get(lid);
  const uint32_t m_id = layout.marking_id;
  const uint32_t ma_id = layout.marking_active_id;

  if (reduction_mode_ == ReductionMode::UPPER_BOUND) {
    SCVertex v = graph_.add_compact_vertex(state.id, lid, state.zone);
    vertices_by_marking_and_active_[ma_id].push_back(v);
    return v;
  }
  if (mode_ == CanonicalizationMode::EQUALITY) {
    const size_t hash = known_zone_hash.value_or(hash_state_with_layout(lid, state.zone));
    SCVertex v = graph_.add_compact_vertex(state.id, lid, state.zone);
    vertices_by_hash_[hash].push_back(v);
    if (response_dominance_task_ != NO_TASK &&
        graph_.discrete(v).release_index(response_dominance_task_) > 0) {
      vertices_by_marking_and_active_[ma_id].push_back(v);
    }
    return v;
  }
  SCVertex v = graph_.add_compact_vertex(state.id, lid, state.zone);
  vertices_by_marking_[m_id].push_back(v);
  return v;
}

bool StateClassReachabilityGraph::response_dominated(const StateClass& state,
                                                     uint32_t layout_id) const {
  if (response_dominance_task_ == NO_TASK) {
    return false;
  }
  const int age = state.release_index(response_dominance_task_);
  if (age <= 0) {
    return false;
  }
  const uint32_t ma_id = graph_.layouts().get(layout_id).marking_active_id;
  const auto bucket = vertices_by_marking_and_active_.find(ma_id);
  if (bucket == vertices_by_marking_and_active_.end()) {
    return false;
  }
  const size_t dim = state.zone.size();
  const auto& raw = state.zone.raw_matrix();
  const size_t relaxed_col = static_cast<size_t>(age);
  if (relaxed_col >= dim) {
    return false;
  }

  for (SCVertex v : bucket->second) {
    if (graph_.layout_id(v) != layout_id || graph_.zone_dim(v) != dim) {
      continue;
    }
    const int* existing = graph_.zone_data(v);
    bool dominated = true;
    for (size_t i = 0; i < dim && dominated; ++i) {
      const size_t row = i * dim;
      for (size_t j = 0; j < dim; ++j) {
        if (j == relaxed_col || existing[row + j] == INF_TIME) {
          continue;
        }
        if (raw[row + j] > existing[row + j]) {
          dominated = false;
          break;
        }
      }
    }
    if (dominated) {
      return true;
    }
  }
  return false;
}

std::vector<StateClassReachabilityGraph::ExpansionRecord>
StateClassReachabilityGraph::expand_vertex(SCVertex u, size_t max_states) {
  std::vector<ExpansionRecord> records;

  struct EntryBounds {
    bool has_clock = false;
    int low = 0;
    int high = 0;
  };

  std::vector<size_t> enabled;
  std::vector<EntryBounds> entry_bounds;
  StateClass elapsed;
  {
    const StateClass& current = graph_.vertex(u);
    elapsed = time_elapse(current);
    enabled.assign(current.priority_enabled.begin(), current.priority_enabled.end());
    entry_bounds.resize(enabled.size());
    // The entry range of h_t comes from the pre-elapse zone (same layout, same
    // index as the elapsed zone).
    for (size_t k = 0; k < enabled.size(); ++k) {
      const int hcidx = current.exec_index(enabled[k]);
      if (hcidx > 0) {
        const size_t cidx = static_cast<size_t>(hcidx);
        entry_bounds[k] = {true, -current.zone.get_constraint(0, cidx),
                           current.zone.get_constraint(cidx, 0)};
      }
    }
  }

  for (size_t k = 0; k < enabled.size(); ++k) {
    const size_t t = enabled[k];
    if (!is_firable(elapsed, t)) {
      continue;
    }

    // The real firing window of h_t: intersect its feasible range in the
    // time-elapsed zone with the static interval [downSI, upSI].
    const size_t hidx = static_cast<size_t>(elapsed.exec_index(t));
    const int h_low = -elapsed.zone.get_constraint(0, hidx);
    const int h_high = elapsed.zone.get_constraint(hidx, 0);
    const int up = effective_latest(t);
    const int fire_min = std::max({0, effective_earliest(t), h_low});
    int fire_max = h_high;
    if (up != INF_TIME && (fire_max == INF_TIME || up < fire_max)) {
      fire_max = up;
    }

    // Global dwell in the source class before this firing. h_t advances at
    // rate 1 during the dwell, so dwell = fire_value - h_t(entry).
    int dwell_min = fire_min;
    int dwell_max = fire_max;
    if (entry_bounds[k].has_clock) {
      const int entry_low = entry_bounds[k].low;
      const int entry_high = entry_bounds[k].high;
      dwell_min = std::max(0, fire_min - entry_high);
      dwell_max = (fire_max == INF_TIME || entry_low == INF_TIME)
                      ? INF_TIME
                      : std::max(0, fire_max - entry_low);
    }
    FiringEdge edge(static_cast<int>(t), fire_min, fire_max);
    edge.dwell_min = dwell_min;
    edge.dwell_max = dwell_max;

    // One firing yields one successor per admissible target active set; the
    // edge weight is identical for all of them.
    std::vector<StateClass> successors = fire_all(elapsed, t);
    if (observation_active() && !successors.empty()) {
      // All successors share the same successor marking, so the completing job
      // (if any) is edge-level, not branch-level.
      edge.observed_response =
          observe_completion(elapsed, t, successors.front().marking);
    }
    for (StateClass& successor : successors) {
      if (extrapolation_enabled_) {
        successor.zone.extrapolate(extrapolation_k_);
      }
      canonicalize_state(successor);

      const uint32_t lid = graph_.layouts().intern(successor);
      const size_t zhash =
          (mode_ == CanonicalizationMode::EQUALITY && reduction_mode_ != ReductionMode::UPPER_BOUND)
              ? hash_state_with_layout(lid, successor.zone)
              : 0;

      SCVertex v;
      if (find_match(successor, lid, zhash, v)) {
        stats_.dedup_hits++;
        if (reduction_mode_ == ReductionMode::UPPER_BOUND) {
          stats_.zone_merges++;
          if (merge_targets_.insert(v).second) {
            stats_.merged_states++;
          }
        }
        graph_.add_edge(u, v, edge);
        stats_.total_transitions++;
        records.push_back({v, edge, false});
        if (check_stop_on_miss_edge(elapsed, t, graph_.discrete(v).marking, edge.observed_response)) {
          stats_.stopped_on_miss = true;
          stats_.truncated = true;
          return records;
        }
        continue;
      }

      if (response_dominated(successor, lid)) {
        ++stats_.response_dominated;
        continue;  // An older reachable history already covers every continuation.
      }

      if (stats_.total_states >= max_states) {
        stats_.truncated = true;
        continue;
      }

      v = add_state(std::move(successor), lid, zhash);
      stats_.total_states++;
      graph_.add_edge(u, v, edge);
      stats_.total_transitions++;
      records.push_back({v, edge, true});
      if (check_stop_on_miss_edge(elapsed, t, graph_.discrete(v).marking, edge.observed_response)) {
        stats_.stopped_on_miss = true;
        stats_.truncated = true;
        return records;
      }
    }
  }

  return records;
}

size_t StateClassReachabilityGraph::build(size_t max_states) {
  if (response_dominance_task_ != NO_TASK &&
      (!observation_active() || saturate_observation_ || firing_rule_->uses_job_clocks() ||
       mode_ != CanonicalizationMode::EQUALITY || reduction_mode_ != ReductionMode::NONE ||
       horizon_enabled_ || extrapolation_enabled_ || symmetry_enabled_)) {
    throw ptpn::UnsupportedClassError(
        "--response-dominance requires unsaturated observation and exact scheduling zones",
        "option:response-dominance");
  }
  // Job-clock states carry per-job deadlines/laxities in the DBM. Neither
  // k-extrapolation (which would relax those bounds) nor the task-symmetry
  // quotient (which would have to permute release/laxity clocks and tasks) is
  // implemented for them; reject rather than silently approximate.
  if (job_clock_layout()) {
    if (extrapolation_enabled_) {
      throw ptpn::UnsupportedClassError(
          "k-extrapolation is not sound for job-clock (EDF/FIFO/LLF) states",
          "option:extrapolation");
    }
    if (symmetry_applied()) {
      throw ptpn::UnsupportedClassError(
          "task-symmetry reduction is not implemented for job-clock "
          "(EDF/FIFO/LLF) states",
          "option:symmetry");
    }
  }
  graph_.clear();
  vertices_by_marking_.clear();
  vertices_by_hash_.clear();
  vertices_by_marking_and_active_.clear();
  merge_targets_.clear();
  task_overlapped_.clear();
  stats_ = Statistics();
  next_id_ = 0;
  initial_vertex_ = 0;
  initial_vertices_.clear();
  reset_dbm_instrumentation();
  petri::reset_overflow_recording();
  build_start_ = std::chrono::steady_clock::now();
  budget_check_counter_ = 0;

  std::vector<StateClass> initial_states = compute_initial_classes();
  if (initial_states.empty()) {
    return 0;
  }

  initial_vertices_.reserve(initial_states.size());
  for (StateClass& initial : initial_states) {
    canonicalize_state(initial);
    if (extrapolation_enabled_) {
      initial.zone.extrapolate(extrapolation_k_);
    }
    // Different admissible initial branches (e.g. one of two isomorphic tasks
    // being scheduled first on its own core) can share an orbit; keep one.
    // Guarded so runs without symmetry keep the previous initial-state
    // semantics exactly.
    if (symmetry_applied()) {
      const uint32_t lid = graph_.layouts().intern(initial);
      const size_t zhash =
          (mode_ == CanonicalizationMode::EQUALITY && reduction_mode_ != ReductionMode::UPPER_BOUND)
              ? hash_state_with_layout(lid, initial.zone)
              : 0;
      SCVertex existing;
      if (find_match(initial, lid, zhash, existing)) {
        stats_.dedup_hits++;
        continue;
      }
      SCVertex v = add_state(std::move(initial), lid, zhash);
      initial_vertices_.push_back(v);
      stats_.total_states++;
      continue;
    }
    SCVertex v = add_state(std::move(initial));
    initial_vertices_.push_back(v);
    stats_.total_states++;
  }
  if (!initial_vertices_.empty()) {
    initial_vertex_ = initial_vertices_.front();
  }

  if (!horizon_enabled_) {
    // Exhaustive breadth-first exploration: unchanged default semantics.
    std::vector<SCVertex> frontier = initial_vertices_;
    while (!frontier.empty()) {
      std::vector<SCVertex> next_frontier;

      for (SCVertex u : frontier) {
        if (stats_.total_states >= max_states) {
          stats_.truncated = true;
          break;
        }
        if (resource_budget_exhausted()) {
          break;
        }

        const std::vector<ExpansionRecord> expanded = expand_vertex(u, max_states);
        if (stop_on_miss_ && !stats_.stopped_on_miss && !stats_.truncated &&
            graph_.out_edges(u).empty() && has_work_remaining(u)) {
          stats_.certified_deadlock_vertex = u;
          stats_.stopped_on_miss = true;
          stats_.truncated = true;
          break;
        }
        for (const ExpansionRecord& record : expanded) {
          if (record.is_new) {
            next_frontier.push_back(record.target);
          }
        }

        if (stats_.stopped_on_miss || stats_.truncated) {
          break;
        }
      }

      if (stats_.stopped_on_miss || stats_.truncated) {
        break;
      }
      frontier = std::move(next_frontier);
    }
  } else {
    // Horizon mode: explore in increasing order of accumulated lower-bound
    // dwell. With non-negative edge weights the first pop of a vertex is its
    // minimum distance, so each class is expanded at most once and no path that
    // fits in the horizon can be missed. Classes whose minimum distance exceeds
    // the horizon are left in the graph (incoming edges and all) but never
    // expanded.
    struct QueueEntry {
      long long time = 0;
      SCVertex vertex = 0;
    };

    struct LaterFirst {
      bool operator()(const QueueEntry& left, const QueueEntry& right) const {
        return left.time > right.time;
      }
    };

    std::priority_queue<QueueEntry, std::vector<QueueEntry>, LaterFirst> queue;
    const size_t initial_count = graph_.num_vertices();
    std::vector<long long> min_time(initial_count, 0);
    std::vector<char> settled(initial_count, 0);
    for (SCVertex v : initial_vertices_) {
      queue.push({0, v});
    }

    while (!queue.empty()) {
      const QueueEntry entry = queue.top();
      queue.pop();

      const size_t u_index = static_cast<size_t>(entry.vertex);
      if (settled[u_index] != 0 || entry.time != min_time[u_index]) {
        continue;
      }
      if (stats_.total_states >= max_states) {
        stats_.truncated = true;
        break;
      }
      if (resource_budget_exhausted()) {
        break;
      }

      settled[u_index] = 1;
      if (entry.time > static_cast<long long>(horizon_)) {
        // Sound: every path to this class has accumulated at least this much
        // lower-bound dwell, so no continuation can fall back within the
        // horizon.
        stats_.horizon_pruned_states++;
        stats_.horizon_truncated = true;
        continue;
      }

      for (const ExpansionRecord& record : expand_vertex(entry.vertex, max_states)) {
        const size_t target_index = static_cast<size_t>(record.target);
        if (min_time.size() <= target_index) {
          min_time.resize(target_index + 1, 0);
          settled.resize(target_index + 1, 0);
        }
        const long long candidate = entry.time + static_cast<long long>(record.edge.dwell_min);
        if (record.is_new) {
          min_time[target_index] = candidate;
          queue.push({candidate, record.target});
        } else if (candidate < min_time[target_index]) {
          min_time[target_index] = candidate;
          queue.push({candidate, record.target});
        }
      }

      if (stats_.truncated) {
        break;
      }
    }
  }

  const std::string horizon_label =
      horizon_enabled_ ? std::to_string(horizon_) : std::string("off");
  spdlog::info(
      "[SCG] build complete: states={}, transitions={}, dedup_hits={}, "
      "zone_merges={}, merged_states={}, truncated={}, horizon={}, "
      "horizon_pruned={}, dbm_minimize_calls={}",
      stats_.total_states, stats_.total_transitions, stats_.dedup_hits, stats_.zone_merges,
      stats_.merged_states, stats_.truncated ? "true" : "false", horizon_label,
      stats_.horizon_pruned_states, get_dbm_instrumentation().minimize_calls);

  return stats_.total_states;
}

}  // namespace state_class
