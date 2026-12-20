#include <catch2/catch_test_macros.hpp>

#include "ptopner/core/marking_set.hpp"

using namespace ptopner;

TEST_CASE("MarkingSet intersection") {
  MarkingSet a({1, 3, 5});
  MarkingSet b({3, 4, 5});
  const auto z = MarkingSet::intersection(a, b);
  REQUIRE(z.ids() == std::vector<int>{3, 5});
}

TEST_CASE("MarkingSet union") {
  MarkingSet a({1, 3, 5});
  MarkingSet b({3, 4, 5});
  const auto z = MarkingSet::union_set(a, b);
  REQUIRE(z.ids() == std::vector<int>{1, 3, 4, 5});
}

TEST_CASE("MarkingSet complement") {
  MarkingSet universe({0, 1, 2, 3});
  MarkingSet subset({1, 3});
  const auto z = MarkingSet::complement(universe, subset);
  REQUIRE(z.ids() == std::vector<int>{0, 2});
}

TEST_CASE("MarkingSet insert_sorted deduplicates") {
  MarkingSet set;
  set.insert_sorted(2);
  set.insert_sorted(1);
  set.insert_sorted(2);
  REQUIRE(set.ids() == std::vector<int>{1, 2});
}

TEST_CASE("MarkingSet contains") {
  MarkingSet set({1, 3, 5});
  REQUIRE(set.contains(3));
  REQUIRE_FALSE(set.contains(4));
}
