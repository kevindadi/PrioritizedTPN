#include "ptopner/tctl/runtime_sync.hpp"

#include <cstring>

#include "ptopner/model/types.hpp"
#include "ptopner/state.hpp"
#include "ptopner/types.hpp"

namespace ptopner {

namespace {

void free_formula_storage(formula** storage) {
  for (int i = 0; i < kMaxFormulas; i++) {
    if (storage[i] != nullptr) {
      std::free(storage[i]);
      storage[i] = nullptr;
    }
  }
}

void sync_places_and_transitions(const PtopnModel& model) {
  for (int i = 0; i < kPtNum; i++) {
    const auto& src = model.transitions()[static_cast<std::size_t>(i)];
    if (src.name.empty()) {
      t[i].name[0] = '\0';
      continue;
    }
    std::strncpy(t[i].name, src.name.c_str(), sizeof(t[i].name) - 1);
    t[i].name[sizeof(t[i].name) - 1] = '\0';
    std::memcpy(t[i].preset, src.preset.data(), sizeof(t[i].preset));
    std::memcpy(t[i].postset, src.postset.data(), sizeof(t[i].postset));
    t[i].time = src.time;
    t[i].prior = src.prior;
    t[i].is_suspend = src.is_suspend;
  }

  for (int i = 0; i < kPtNum; i++) {
    const auto& src = model.places()[static_cast<std::size_t>(i)];
    if (src.name.empty()) {
      p[i].name[0] = '\0';
      p[i].token = -1;
      continue;
    }
    std::strncpy(p[i].name, src.name.c_str(), sizeof(p[i].name) - 1);
    p[i].name[sizeof(p[i].name) - 1] = '\0';
    p[i].token = src.token;
  }
}

void sync_formulas(const PtopnModel& model) {
  free_formula_storage(phi);
  free_formula_storage(phi2);
  free_formula_storage(phi3);
  for (int i = 0; i < kMaxTctlFormulas; i++) {
    TCTL[i] = nullptr;
  }

  for (std::size_t block = 0; block < model.formulas().size() && block < 3; block++) {
    formula** storage = block == 0 ? phi : (block == 1 ? phi2 : phi3);
    const auto& root = model.formulas()[block];

    for (std::size_t index = 1; index < root.nodes.size(); index++) {
      storage[index] = static_cast<formula*>(std::calloc(1, sizeof(formula)));
    }

    for (std::size_t index = 1; index < root.nodes.size(); index++) {
      const auto& node = root.nodes[index];
      formula* slot = storage[index];
      std::memcpy(slot->math, node.math, sizeof(slot->math));
      slot->time = node.time;
      std::strncpy(slot->operators, node.operators, sizeof(slot->operators));
      slot->operators[sizeof(slot->operators) - 1] = '\0';
      slot->former = node.former_index == 0 ? nullptr : storage[node.former_index];
      slot->latter = node.latter_index == 0 ? nullptr : storage[node.latter_index];
    }

    if (root.root_index > 0 && static_cast<std::size_t>(root.root_index) < root.nodes.size()) {
      TCTL[block] = storage[root.root_index];
    }
  }
}

void copy_marking(const Marking& src, marking& dst) {
  std::memcpy(dst.place, src.place.data(), sizeof(dst.place));
  std::memcpy(dst.place_token, src.place_token.data(), sizeof(dst.place_token));
  std::memcpy(dst.enable_t, src.enable_t.data(), sizeof(dst.enable_t));
  std::memcpy(dst.h, src.h.data(), sizeof(dst.h));
  std::memcpy(dst.suspend_t, src.suspend_t.data(), sizeof(dst.suspend_t));
  std::memcpy(dst.H, src.H.data(), sizeof(dst.H));
}

void copy_edges(const MarkingEdges& src, marking_relation& dst) {
  std::memcpy(dst.next, src.next.data(), sizeof(dst.next));
  std::memcpy(dst.time, src.time.data(), sizeof(dst.time));
}

void sync_graph_markings(const StateGraph& graph) {
  const int state_count = graph.state_count();
  for (int i = 0; i < kMaxMarkings; i++) {
    if (i < state_count) {
      copy_marking(graph.markings()[static_cast<std::size_t>(i)], markings[i]);
      copy_edges(graph.edges()[static_cast<std::size_t>(i)], one_marking[i]);
    } else {
      markings[i].place[0] = -1;
      for (int j = 0; j < kPtNum; j++) {
        one_marking[i].next[j] = -1;
        one_marking[i].time[j] = -1;
      }
    }
  }
}

}  // namespace

void prepare_tctl_runtime(const StateGraph& graph, const PtopnModel& model) {
  sync_places_and_transitions(model);
  sync_formulas(model);
  sync_graph_markings(graph);
}

}  // namespace ptopner
