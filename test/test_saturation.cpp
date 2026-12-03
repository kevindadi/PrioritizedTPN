#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "common/ids.h"
#include "io/tdg_json_reader.h"
#include "model/ptpn/interval.h"
#include "model/ptpn/net.h"
#include "tdg_test_helpers.h"

namespace
{

using namespace ptpn;

petri::Net make_producer_net(bool saturating_dst)
{
    petri::Net net;
    const PlaceId src = net.add_place("src", 2);
    const PlaceId dst = net.add_place("dst", 1, saturating_dst);
    const TransitionId t = net.add_transition("t", petri::TimeInterval(0, 0));
    net.set_pre_arc(src, t, 1);
    net.set_post_arc(t, dst, 1);
    net.set_initial_marking(src, 2);
    net.set_initial_marking(dst, 1);
    return net;
}

TEST(SaturationTest, NonSaturatingFullPlaceKeepsProducerEnabledAndClampsTokens)
{
    const petri::Net net = make_producer_net(/*saturating_dst=*/false);
    ASSERT_TRUE(net.is_enabled(net.initial_marking(), TransitionId{0}));

    std::vector<PlaceId> overflows;
    const petri::Marking after = net.fire(net.initial_marking(), TransitionId{0}, &overflows);
    EXPECT_EQ(after[0], 1);
    EXPECT_EQ(after[1], 1);
    EXPECT_EQ(overflows, (std::vector<PlaceId>{PlaceId{1}}));
}

TEST(SaturationTest, SaturatingFullPlaceKeepsProducerEnabledAndClampsTokens)
{
    const petri::Net net = make_producer_net(/*saturating_dst=*/true);
    ASSERT_TRUE(net.is_enabled(net.initial_marking(), TransitionId{0}));

    std::vector<PlaceId> overflows;
    const petri::Marking after = net.fire(net.initial_marking(), TransitionId{0}, &overflows);
    EXPECT_EQ(after[0], 1);
    EXPECT_EQ(after[1], 1);
    EXPECT_TRUE(overflows.empty());
}

TEST(SaturationTest, SaturatingPlaceBelowCapacityAccumulatesNormally)
{
    petri::Net net;
    const PlaceId src = net.add_place("src", 2);
    const PlaceId dst = net.add_place("dst", 2, /*saturate=*/true);
    const TransitionId t = net.add_transition("t", petri::TimeInterval(0, 0));
    net.set_pre_arc(src, t, 1);
    net.set_post_arc(t, dst, 1);
    net.set_initial_marking(src, 2);
    net.set_initial_marking(dst, 1);

    petri::Marking m = net.fire(net.initial_marking(), TransitionId{0});
    EXPECT_EQ(m[dst.index()], 2);
    m = net.fire(m, TransitionId{0});
    EXPECT_EQ(m[dst.index()], 2);
    EXPECT_EQ(m[src.index()], 0);
}

TEST(JsonTaskPlaceCapacityTest, ParsesConfiguredValueAndDefault)
{
    const std::string with_value = R"({
    "graph": {"name": "CapTest"},
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "task_place_capacity": 2},
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0, "time": [[1, 2]], "locks": []}
    ],
    "edges": []
  })";

    auto res = io::read_tdg_json_string(with_value);
    ASSERT_TRUE(res.ok()) << res.error();
    EXPECT_EQ(res.value().platform.task_place_capacity, 2);

    const std::string without_value = R"({
    "graph": {"name": "CapDefault"},
    "configuration": {"num_cpus": 1},
    "nodes": [], "edges": []
  })";
    auto def_res = io::read_tdg_json_string(without_value);
    ASSERT_TRUE(def_res.ok()) << def_res.error();
    EXPECT_EQ(def_res.value().platform.task_place_capacity, 1);
}

TEST(JsonTaskPlaceCapacityTest, RejectsNonPositiveCapacity)
{
    const std::string json = R"({
    "graph": {"name": "CapBad"},
    "configuration": {"num_cpus": 1, "task_place_capacity": 0},
    "nodes": [], "edges": []
  })";

    auto res = io::read_tdg_json_string(json);
    EXPECT_FALSE(res.ok());
}

lower::LoweredSystem lower_periodic_net(int task_place_capacity)
{
    const std::string json = R"({
    "graph": {"name": "PeriodicSaturation"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "task_place_capacity": )" +
                             std::to_string(task_place_capacity) + R"(,
      "start": [{"task": "A", "tokens": 1}],
      "end": ["A"],
      "periodic": [{"task": "A", "period": 5}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0, "time": [[20, 20]], "locks": []}
    ],
    "edges": []
  })";

    return ptpn_test::lower_tdg_json(json);
}

TEST(PeriodicSaturationTest, ReleaseStaysEnabledWhenEntryIsFull)
{
    const lower::LoweredSystem sys = lower_periodic_net(/*task_place_capacity=*/1);
    const auto *task = sys.trace.find_task("A");
    ASSERT_NE(task, nullptr);
    ASSERT_TRUE(task->periodic_transition.has_value());
    const PlaceId entry = task->entry_place;
    const TransitionId fire = *task->periodic_transition;

    const auto &entry_place = sys.net.place(entry);
    EXPECT_TRUE(entry_place.saturate);
    EXPECT_EQ(entry_place.capacity, 1);

    ASSERT_EQ(sys.net.initial_marking()[entry.index()], 1);
    ASSERT_TRUE(sys.net.is_enabled(sys.net.initial_marking(), fire));

    const petri::Marking after = sys.net.fire(sys.net.initial_marking(), fire);
    EXPECT_EQ(after[entry.index()], 1);
    EXPECT_TRUE(sys.net.is_enabled(after, fire));
}

TEST(PeriodicSaturationTest, CapacityTwoAllowsOnePendingRelease)
{
    const lower::LoweredSystem sys = lower_periodic_net(/*task_place_capacity=*/2);
    const auto *task = sys.trace.find_task("A");
    ASSERT_NE(task, nullptr);
    ASSERT_TRUE(task->periodic_transition.has_value());
    const PlaceId entry = task->entry_place;
    const TransitionId fire = *task->periodic_transition;
    EXPECT_EQ(sys.net.place(entry).capacity, 2);

    petri::Marking m = sys.net.initial_marking();
    ASSERT_EQ(m[entry.index()], 1);
    m = sys.net.fire(m, fire);
    EXPECT_EQ(m[entry.index()], 2);
    m = sys.net.fire(m, fire);
    EXPECT_EQ(m[entry.index()], 2);
}

} // namespace
