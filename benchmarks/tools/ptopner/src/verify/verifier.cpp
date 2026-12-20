#include "ptopner/verify/verifier.hpp"

#include <cstdlib>
#include <cstring>

#include "ptopner/config.hpp"
#include "ptopner/tctl/runtime_sync.hpp"
#include "ptopner/state.hpp"
#include "ptopner/tctl/sat.hpp"

namespace ptopner {

namespace {

void free_state_list(marking_to_marking* states) {
  while (states != nullptr) {
    marking_to_marking* next = states->next;
    std::free(states);
    states = next;
  }
}

bool initial_state_satisfies(marking_to_marking* states) {
  return states != nullptr && states->marking_num == 0;
}

int count_states(marking_to_marking* states) {
  int count = 0;
  for (marking_to_marking* node = states; node != nullptr; node = node->next) {
    count++;
  }
  return count;
}

bool verify_bound_if_needed(marking_to_marking* all_states, formula** formulas, formula* root,
                            int root_index, bool& valid_in_ptopn) {
  for (int i = 1; i <= root_index; i++) {
    if (formulas[i] == nullptr || formulas[i]->time != -1) {
      continue;
    }

    formula* bound = formulas[i];

    if (std::strcmp(bound->math, "<") == 0 || std::strcmp(bound->math, "<=") == 0) {
      int lower = 0;
      for (int probe = kMaxTime; probe != 0; probe /= 2) {
        bound->time = probe;
        marking_to_marking* result = Sat(all_states, root);
        const bool ok = result != nullptr && initial_state_satisfies(result);
        free_state_list(result);
        if (!ok) {
          break;
        }
        lower = probe;
      }

      if (lower == 0) {
        valid_in_ptopn = false;
        return true;
      }

      int upper = 2 * lower + 1;
      while (upper != lower + 1) {
        const int mid = (lower + upper) / 2;
        bound->time = mid;
        marking_to_marking* result = Sat(all_states, root);
        const bool ok = result != nullptr && initial_state_satisfies(result);
        free_state_list(result);
        if (!ok) {
          lower = mid;
        } else {
          upper = mid;
        }
      }

      valid_in_ptopn = true;
      return true;
    }

    if (std::strcmp(bound->math, ">") == 0 || std::strcmp(bound->math, ">=") == 0) {
      int upper = kMaxTime;
      for (int probe = kMaxTime; probe != 0; probe /= 2) {
        bound->time = probe;
        marking_to_marking* result = Sat(all_states, root);
        const bool ok = initial_state_satisfies(result);
        free_state_list(result);
        if (ok) {
          break;
        }
        upper = probe;
      }

      if (upper == kMaxTime) {
        valid_in_ptopn = true;
        return true;
      }

      int high = 2 * upper + 1;
      while (high != upper + 1) {
        const int mid = (upper + high) / 2;
        bound->time = mid;
        marking_to_marking* result = Sat(all_states, root);
        const bool ok = initial_state_satisfies(result);
        free_state_list(result);
        if (ok) {
          upper = mid;
        } else {
          high = mid;
        }
      }

      valid_in_ptopn = true;
      return true;
    }

    return true;
  }

  return false;
}

FormulaVerdict verify_one(marking_to_marking* all_states, formula** formulas, formula* root,
                          int root_index, int state_count) {
  FormulaVerdict verdict;
  if (root == nullptr) {
    return verdict;
  }

  for (int i = 0; i < kMaxMarkings; i++) {
    min_TCTL_time[i] = initial_TCTL_time[i];
    max_TCTL_time[i] = initial_TCTL_time[i];
  }

  bool valid_in_ptopn = false;
  if (verify_bound_if_needed(all_states, formulas, root, root_index, valid_in_ptopn)) {
    verdict.initial_valid = valid_in_ptopn;
    verdict.all_states_valid = valid_in_ptopn;
    return verdict;
  }

  marking_to_marking* result = Sat(all_states, root);
  verdict.satisfying_count = count_states(result);
  verdict.initial_valid = initial_state_satisfies(result);
  verdict.all_states_valid = verdict.initial_valid && verdict.satisfying_count == state_count;
  verdict.some_states_only =
      verdict.initial_valid && verdict.satisfying_count > 0 && !verdict.all_states_valid;
  free_state_list(result);
  return verdict;
}

marking_to_marking* build_universe_list(int state_count) {
  marking_to_marking* universe = nullptr;
  marking_to_marking* tail = nullptr;
  for (int i = 0; i < state_count; i++) {
    auto* node = static_cast<marking_to_marking*>(std::malloc(sizeof(marking_to_marking)));
    node->marking_num = i;
    node->next = nullptr;
    if (universe == nullptr) {
      universe = tail = node;
    } else {
      tail->next = node;
      tail = node;
    }
  }
  return universe;
}

}  // namespace

std::vector<FormulaVerdict> verify_model(const std::string& /*model_path*/,
                                         const PtopnModel& model, const StateGraph& graph) {
  reset_model_state();
  prepare_tctl_runtime(graph, model);

  const int state_count = graph.state_count();
  marking_to_marking* universe = build_universe_list(state_count);

  std::vector<FormulaVerdict> verdicts;
  verdicts.reserve(model.formulas().size());

  for (std::size_t i = 0; i < model.formulas().size(); i++) {
    formula** storage = i == 0 ? phi : (i == 1 ? phi2 : phi3);
    const int root_index = model.formulas()[i].root_index;
    verdicts.push_back(
        verify_one(universe, storage, TCTL[static_cast<std::size_t>(i)], root_index, state_count));
  }

  free_state_list(universe);
  return verdicts;
}

}  // namespace ptopner
