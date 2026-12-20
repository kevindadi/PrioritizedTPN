#pragma once

#include <vector>

namespace ptopner {

class MarkingSet {
 public:
  MarkingSet() = default;
  explicit MarkingSet(std::vector<int> ids);

  const std::vector<int>& ids() const { return ids_; }
  bool empty() const { return ids_.empty(); }

  static MarkingSet intersection(const MarkingSet& a, const MarkingSet& b);
  static MarkingSet union_set(const MarkingSet& a, const MarkingSet& b);
  static MarkingSet complement(const MarkingSet& universe, const MarkingSet& subset);

  void insert_sorted(int id);
  bool contains(int id) const;

 private:
  std::vector<int> ids_;
};

}  // namespace ptopner
