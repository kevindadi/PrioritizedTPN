#include "ptopner/core/marking_set.hpp"

#include <algorithm>
#include <iterator>

namespace ptopner {

MarkingSet::MarkingSet(std::vector<int> ids) : ids_(std::move(ids)) {
  std::sort(ids_.begin(), ids_.end());
  ids_.erase(std::unique(ids_.begin(), ids_.end()), ids_.end());
}

void MarkingSet::insert_sorted(int id) {
  const auto pos = std::lower_bound(ids_.begin(), ids_.end(), id);
  if (pos != ids_.end() && *pos == id) {
    return;
  }
  ids_.insert(pos, id);
}

bool MarkingSet::contains(int id) const {
  return std::binary_search(ids_.begin(), ids_.end(), id);
}

MarkingSet MarkingSet::intersection(const MarkingSet& a, const MarkingSet& b) {
  std::vector<int> out;
  out.reserve(std::min(a.ids_.size(), b.ids_.size()));
  std::set_intersection(a.ids_.begin(), a.ids_.end(), b.ids_.begin(), b.ids_.end(),
                        std::back_inserter(out));
  return MarkingSet(std::move(out));
}

MarkingSet MarkingSet::union_set(const MarkingSet& a, const MarkingSet& b) {
  std::vector<int> out;
  out.reserve(a.ids_.size() + b.ids_.size());
  std::set_union(a.ids_.begin(), a.ids_.end(), b.ids_.begin(), b.ids_.end(),
                 std::back_inserter(out));
  return MarkingSet(std::move(out));
}

MarkingSet MarkingSet::complement(const MarkingSet& universe,
                                   const MarkingSet& subset) {
  std::vector<int> out;
  out.reserve(universe.ids_.size());
  std::set_difference(universe.ids_.begin(), universe.ids_.end(), subset.ids_.begin(),
                      subset.ids_.end(), std::back_inserter(out));
  return MarkingSet(std::move(out));
}

}  // namespace ptopner
