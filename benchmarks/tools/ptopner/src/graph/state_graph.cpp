#include "ptopner/graph/state_graph.hpp"

#include <memory>
#include <vector>

#include "ptopner/net/net_ops.hpp"

namespace ptopner {

namespace {

struct HashNode {
  int number = 0;
  std::unique_ptr<HashNode> next;
};

int marking_hash(const Marking& marking, int hash_size) {
  int hashvalue = 0;
  for (int k = 0; k < kDefaultMaxPlaces && marking.place[static_cast<std::size_t>(k)] != -1; k++) {
    hashvalue += marking.place[static_cast<std::size_t>(k)];
  }
  return hashvalue % hash_size;
}

}  // namespace

StateGraph StateGraph::build(const PtopnModel& model, const RuntimeConfig& config) {
  StateGraph graph;
  graph.markings_.assign(static_cast<std::size_t>(config.max_markings), Marking{});
  graph.edges_.assign(static_cast<std::size_t>(config.max_markings), MarkingEdges{});

  for (auto& marking : graph.markings_) {
    reset_marking(marking);
  }
  for (auto& edge : graph.edges_) {
    edge.next.fill(-1);
    edge.time.fill(-1);
  }

  Marking initial;
  reset_marking(initial);

  int hashvalue = 0;
  int place_count = 0;
  for (int i = 0; i < config.max_places; i++) {
    if (model.places()[static_cast<std::size_t>(i)].name.empty()) {
      break;
    }
    if (model.places()[static_cast<std::size_t>(i)].token == 0) {
      continue;
    }
    initial.place[static_cast<std::size_t>(place_count)] = static_cast<short>(i);
    initial.place_token[static_cast<std::size_t>(place_count)] =
        model.places()[static_cast<std::size_t>(i)].token;
    place_count++;
    hashvalue += i;
  }

  std::array<int, kDefaultMaxPlaces> enabled{};
  enable_transitions(model, initial.place.data(), enabled);
  for (int i = 0; enabled[static_cast<std::size_t>(i)] != -1; i++) {
    const int transition_index = enabled[static_cast<std::size_t>(i)];
    initial.enable_t[static_cast<std::size_t>(i)] = static_cast<short>(transition_index);
    initial.h[static_cast<std::size_t>(i)] =
        model.transitions()[static_cast<std::size_t>(transition_index)].time;
  }

  graph.markings_[0] = initial;
  hashvalue %= config.hash_size;

  std::vector<std::unique_ptr<HashNode>> hash_buckets(
      static_cast<std::size_t>(config.hash_size));
  hash_buckets[static_cast<std::size_t>(hashvalue)] = std::make_unique<HashNode>();
  hash_buckets[static_cast<std::size_t>(hashvalue)]->number = 0;

  int marking_num = 0;
  for (int i = 0; i < config.max_markings &&
                  graph.markings_[static_cast<std::size_t>(i)].place[0] != -1;
       i++) {
    if (marking_num == config.max_markings) {
      graph.hit_marking_limit_ = true;
      break;
    }

    int next_num = 0;
    const FireSelection firing = select_firing(model, graph.markings_[static_cast<std::size_t>(i)]);
    if (firing.fire_transitions[0] == -1) {
      continue;
    }

    for (int j = 0; firing.fire_transitions[static_cast<std::size_t>(j)] != -1; j++) {
      int to_next_time = 0;
      const int transition_index = firing.fire_transitions[static_cast<std::size_t>(j)];
      Marking new_marking =
          fire_transition(model, graph.markings_[static_cast<std::size_t>(i)], transition_index,
                          to_next_time);

      const int bucket_index = marking_hash(new_marking, config.hash_size);
      int marking_latter = 0;

      if (hash_buckets[static_cast<std::size_t>(bucket_index)] != nullptr) {
        HashNode* tail = hash_buckets[static_cast<std::size_t>(bucket_index)].get();
        bool found = false;
        while (tail->next != nullptr) {
          if (markings_equal(model, new_marking,
                             graph.markings_[static_cast<std::size_t>(tail->number)])) {
            marking_latter = tail->number;
            found = true;
            break;
          }
          tail = tail->next.get();
        }
        if (!found) {
          if (markings_equal(model, new_marking,
                             graph.markings_[static_cast<std::size_t>(tail->number)])) {
            marking_latter = tail->number;
          } else {
            marking_num++;
            if (marking_num == config.max_markings) {
              graph.hit_marking_limit_ = true;
              break;
            }
            graph.markings_[static_cast<std::size_t>(marking_num)] = new_marking;
            marking_latter = marking_num;
            tail->next = std::make_unique<HashNode>();
            tail->next->number = marking_num;
          }
        }
      } else {
        marking_num++;
        if (marking_num == config.max_markings) {
          graph.hit_marking_limit_ = true;
          break;
        }
        graph.markings_[static_cast<std::size_t>(marking_num)] = new_marking;
        marking_latter = marking_num;
        hash_buckets[static_cast<std::size_t>(bucket_index)] = std::make_unique<HashNode>();
        hash_buckets[static_cast<std::size_t>(bucket_index)]->number = marking_num;
      }

      if (next_num < kDefaultMaxPlaces) {
        graph.edges_[static_cast<std::size_t>(i)].next[static_cast<std::size_t>(next_num)] =
            marking_latter;
        graph.edges_[static_cast<std::size_t>(i)].time[static_cast<std::size_t>(next_num)] =
            to_next_time;
        next_num++;
      }
    }
  }

  graph.marking_count_ = marking_num;
  for (int i = 0; graph.markings_[static_cast<std::size_t>(i)].place[0] != -1 &&
                  i < config.max_markings;
       i++) {
    graph.state_count_++;
  }

  graph.markings_.resize(static_cast<std::size_t>(graph.state_count_));
  graph.edges_.resize(static_cast<std::size_t>(graph.state_count_));
  return graph;
}

MarkingSet StateGraph::all_states() const {
  std::vector<int> ids;
  ids.reserve(static_cast<std::size_t>(state_count_));
  for (int i = 0; i < state_count_; i++) {
    ids.push_back(i);
  }
  return MarkingSet(std::move(ids));
}

}  // namespace ptopner
