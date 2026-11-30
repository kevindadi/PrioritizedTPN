#include "engine/semantics.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ptpn::engine {

namespace {

void enumerate_combinations(const std::vector<std::size_t>& group, std::size_t k, std::size_t start,
                            std::vector<std::size_t>& current, std::vector<TransitionSet>& out) {
  if (current.size() == k) {
    out.push_back(current);
    return;
  }
  const std::size_t remaining = k - current.size();
  for (std::size_t i = start; i + remaining <= group.size(); ++i) {
    current.push_back(group[i]);
    enumerate_combinations(group, k, i + 1, current, out);
    current.pop_back();
  }
}

}  // namespace

bool ISchedulerRule::admissible(const PolicyContext& /*context*/, std::size_t /*transition*/) const {
  return true;
}

void ISchedulerRule::ensure_admission_index(const petri::Net& net,
                                            std::span<const JobClockProbe> probes) const {
  if (admission_net_ == &net && admission_probes_ptr_ == probes.data() &&
      admission_probes_size_ == probes.size()) {
    return;
  }
  admission_task_.assign(net.num_transitions(), -1);
  for (std::size_t ordinal = 0; ordinal < probes.size(); ++ordinal) {
    for (const TransitionId tid : probes[ordinal].probe_transitions) {
      if (tid.index() < admission_task_.size()) {
        admission_task_[tid.index()] = static_cast<int>(ordinal);
      }
    }
  }
  admission_net_ = &net;
  admission_probes_ptr_ = probes.data();
  admission_probes_size_ = probes.size();
}

std::optional<bool> ISchedulerRule::job_admitted(const PolicyContext& context,
                                                 std::size_t transition) const {
  if (context.state == nullptr || context.probes.empty()) {
    return std::nullopt;
  }
  ensure_admission_index(context.net, context.probes);
  if (transition >= admission_task_.size()) {
    return std::nullopt;
  }
  const int ordinal = admission_task_[transition];
  if (ordinal < 0 || static_cast<std::size_t>(ordinal) >= context.probes.size()) {
    return std::nullopt;
  }
  const JobClockProbe& probe = context.probes[static_cast<std::size_t>(ordinal)];
  if (!probe.entry_place.is_valid() || probe.entry_place.index() >= context.state->marking.size()) {
    return std::nullopt;
  }
  return probe_admitted(probe, context.state->marking);
}

std::vector<PolicyBranch> ISchedulerRule::branches(const TransitionSet& struct_enabled,
                                                   const petri::Net& net,
                                                   const PolicyContext& context) const {
  std::vector<TransitionSet> actives = priority_branches(struct_enabled, net, *this, context);
  std::vector<PolicyBranch> out;
  out.reserve(actives.size());
  for (TransitionSet& active : actives) {
    out.push_back(PolicyBranch{std::move(active), {}});
  }
  return out;
}

int DefaultPtpnRule::effective_priority(const PolicyContext& context,
                                          std::size_t transition) const {
  return context.net.transition(TransitionId{transition}).priority;
}

std::vector<PolicyBranch> combine_core_choices(
    const TransitionSet& control, const std::map<int, std::vector<CoreChoice>>& by_core) {
  std::vector<PolicyBranch> combined(1);
  for (const auto& [core, choices] : by_core) {
    if (choices.empty()) {
      throw std::invalid_argument("combine_core_choices: core " + std::to_string(core) +
                                  " has no feasible scheduling choice");
    }
    std::vector<PolicyBranch> next;
    next.reserve(combined.size() * choices.size());
    for (const PolicyBranch& prefix : combined) {
      for (const CoreChoice& choice : choices) {
        PolicyBranch branch;
        branch.active = prefix.active;
        branch.active.insert(branch.active.end(), choice.active.begin(), choice.active.end());
        branch.constraints = prefix.constraints;
        branch.constraints.insert(branch.constraints.end(), choice.constraints.begin(),
                                  choice.constraints.end());
        next.push_back(std::move(branch));
      }
    }
    combined = std::move(next);
  }

  for (PolicyBranch& branch : combined) {
    branch.active.insert(branch.active.end(), control.begin(), control.end());
    std::sort(branch.active.begin(), branch.active.end());
  }

  std::vector<PolicyBranch> unique;
  unique.reserve(combined.size());
  for (PolicyBranch& branch : combined) {
    if (std::find(unique.begin(), unique.end(), branch) == unique.end()) {
      unique.push_back(std::move(branch));
    }
  }
  return unique;
}

TransitionSet structural_enabled(const petri::Net& net, std::span<const int> marking) {
  TransitionSet enabled;
  const std::size_t nt = net.num_transitions();
  for (std::size_t t = 0; t < nt; ++t) {
    if (net.is_enabled(marking, TransitionId{t})) {
      enabled.push_back(t);
    }
  }
  return enabled;
}

std::vector<TransitionSet> priority_branches(const TransitionSet& struct_enabled,
                                             const petri::Net& net, const ISchedulerRule& rule,
                                             const PolicyContext& context) {
  std::map<int, std::vector<std::size_t>> per_core;
  for (const std::size_t t : struct_enabled) {
    if (!rule.admissible(context, t)) {
      continue;
    }
    per_core[net.transition(TransitionId{t}).core].push_back(t);
  }

  std::vector<TransitionSet> branches(1);
  for (auto& [core, group] : per_core) {
    std::vector<std::size_t> sorted = group;
    std::sort(sorted.begin(), sorted.end(), [&](std::size_t a, std::size_t b) {
      const int pa = rule.effective_priority(context, a);
      const int pb = rule.effective_priority(context, b);
      if (pa != pb) {
        return pa > pb;
      }
      return a < b;
    });

    std::vector<TransitionSet> choices;
    const int capacity = net.parallelism_of_core(core);
    if (capacity <= 0) {
      const int max_priority = rule.effective_priority(context, sorted.front());
      TransitionSet top;
      for (const std::size_t t : sorted) {
        if (rule.effective_priority(context, t) == max_priority) {
          top.push_back(t);
        }
      }
      choices.push_back(std::move(top));
    } else {
      TransitionSet keep;
      if (context.running != nullptr && rule.tie_mode() == petri::TieMode::Fifo) {
        const int max_priority = rule.effective_priority(context, sorted.front());
        for (const std::size_t t : sorted) {
          if (contains(*context.running, t) &&
              rule.effective_priority(context, t) == max_priority) {
            keep.push_back(t);
          }
        }
      }

      std::vector<std::size_t> candidates;
      candidates.reserve(sorted.size() - keep.size());
      for (const std::size_t t : sorted) {
        if (!contains(keep, t)) {
          candidates.push_back(t);
        }
      }

      const std::size_t free_slots =
          keep.size() >= static_cast<std::size_t>(capacity)
              ? 0
              : static_cast<std::size_t>(capacity) - keep.size();
      std::vector<TransitionSet> fills;
      if (free_slots == 0) {
        fills.emplace_back();
      } else if (candidates.size() <= free_slots) {
        fills.push_back(candidates);
      } else {
        const int cutoff = rule.effective_priority(context, candidates[free_slots - 1]);
        TransitionSet mandatory;
        std::vector<std::size_t> tied;
        for (const std::size_t t : candidates) {
          const int priority = rule.effective_priority(context, t);
          if (priority > cutoff) {
            mandatory.push_back(t);
          } else if (priority == cutoff) {
            tied.push_back(t);
          }
        }
        const std::size_t need = free_slots - mandatory.size();
        std::vector<std::size_t> current;
        std::vector<TransitionSet> tie_choices;
        if (rule.tie_mode() == petri::TieMode::Fifo) {
          std::vector<std::size_t> admitted_cutoff;
          std::vector<std::size_t> other_cutoff;
          for (const std::size_t t : tied) {
            const std::optional<bool> admitted = rule.job_admitted(context, t);
            if (admitted.has_value() && *admitted) {
              admitted_cutoff.push_back(t);
            } else {
              other_cutoff.push_back(t);
            }
          }
          if (admitted_cutoff.size() >= need) {
            enumerate_combinations(admitted_cutoff, need, 0, current, tie_choices);
          } else {
            const std::size_t rest = need - admitted_cutoff.size();
            std::vector<TransitionSet> extra;
            enumerate_combinations(other_cutoff, rest, 0, current, extra);
            for (TransitionSet& subset : extra) {
              TransitionSet choice = admitted_cutoff;
              choice.insert(choice.end(), subset.begin(), subset.end());
              std::sort(choice.begin(), choice.end());
              tie_choices.push_back(std::move(choice));
            }
          }
        } else {
          enumerate_combinations(tied, need, 0, current, tie_choices);
        }
        for (TransitionSet& subset : tie_choices) {
          TransitionSet fill = mandatory;
          fill.insert(fill.end(), subset.begin(), subset.end());
          std::sort(fill.begin(), fill.end());
          fills.push_back(std::move(fill));
        }
      }

      for (TransitionSet& fill : fills) {
        TransitionSet choice = keep;
        choice.insert(choice.end(), fill.begin(), fill.end());
        std::sort(choice.begin(), choice.end());
        choices.push_back(std::move(choice));
      }
    }

    std::vector<TransitionSet> next;
    next.reserve(branches.size() * choices.size());
    for (const TransitionSet& prefix : branches) {
      for (const TransitionSet& choice : choices) {
        TransitionSet merged = prefix;
        merged.insert(merged.end(), choice.begin(), choice.end());
        std::sort(merged.begin(), merged.end());
        next.push_back(std::move(merged));
      }
    }
    branches = std::move(next);
  }

  std::sort(branches.begin(), branches.end());
  branches.erase(std::unique(branches.begin(), branches.end()), branches.end());
  return branches;
}

}  // namespace ptpn::engine
