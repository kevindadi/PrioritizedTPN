#include <algorithm>
#include <gtest/gtest.h>
#include <set>
#include <string>
#include <vector>

#include "engine/explorer.h"
#include "engine/semantics.h"
#include "engine/state_class.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"
#include "passes/probes.h"
#include "passes/symmetry.h"
#include "verify/metrics.h"

namespace
{

using namespace ptpn;

struct TaskSpec
{
    std::string name;
    int core = 0;
    int priority = 1;
    int earliest = 3;
    int latest = 5;
    std::vector<std::string> locks;
};

void add_task(lower::LoweredSystem &sys, const TaskSpec &spec)
{
    petri::Net &net = sys.net;
    const PlaceId entry = net.add_place(spec.name + "_entry", 1);
    const TransitionId get_core =
        net.add_transition(spec.name + "_get_core", petri::TimeInterval(0, 0), spec.priority, spec.core, false);
    const PlaceId ready = net.add_place(spec.name + "_ready", 1);
    const TransitionId exec = net.add_transition(spec.name + "_exec", petri::TimeInterval(spec.earliest, spec.latest),
                                                 spec.priority, spec.core, false);
    const PlaceId exit = net.add_place(spec.name + "_exit", 1);
    const TransitionId consume =
        net.add_transition(spec.name + "_consume", petri::TimeInterval(0, 0), 0, kControlCore, false);
    const PlaceId done = net.add_place(spec.name + "_done", 1);

    net.set_initial_marking(entry, 1);
    net.set_pre_arc(entry, get_core, 1);
    net.set_post_arc(get_core, ready, 1);
    net.set_pre_arc(ready, exec, 1);
    net.set_post_arc(exec, exit, 1);
    net.set_pre_arc(exit, consume, 1);
    net.set_post_arc(consume, done, 1);

    lower::TaskTrace trace;
    trace.name = spec.name;
    trace.core = spec.core;
    trace.priority = spec.priority;
    trace.wcet = spec.latest;
    trace.bcet = spec.earliest;
    trace.locks = spec.locks;
    trace.entry_place = entry;
    trace.exit_place = exit;
    trace.all_places = {entry, ready, exit};
    trace.in_flight_places = {entry, ready};
    trace.admitted_places = {ready};
    trace.all_transitions = {get_core, exec};
    trace.exec_transitions = {exec};
    trace.completion_transitions = {exec};
    sys.trace.tasks.push_back(std::move(trace));
    sys.trace.node_spans[spec.name] = {NetNodeRef::of(entry), NetNodeRef::of(exit)};
    sys.trace.rebuild_index();
}

lower::LoweredSystem make_net(const std::vector<TaskSpec> &specs)
{
    lower::LoweredSystem sys;
    for (const TaskSpec &spec : specs)
    {
        add_task(sys, spec);
    }
    return sys;
}

class SymmetryRun
{
  public:
    SymmetryRun(const lower::LoweredSystem &sys, bool symmetry_enabled)
        : sym_(sys.net, sys.trace), applied_(symmetry_enabled && sym_.has_nontrivial_group()),
          explorer_(sys.net, engine::ExplorationConfig{}, std::make_unique<engine::DefaultPtpnRule>(),
                    passes::build_job_probes(sys.net, sys.trace),
                    applied_ ? sym_.as_canonicalizer() : engine::StateCanonicalizerFn{})
    {
        explorer_.build(100000);
    }

    [[nodiscard]] std::size_t states() const
    {
        return explorer_.statistics().total_states;
    }
    [[nodiscard]] std::size_t edges() const
    {
        return explorer_.statistics().total_transitions;
    }
    [[nodiscard]] bool applied() const
    {
        return applied_;
    }
    [[nodiscard]] std::size_t group_order() const
    {
        return applied_ ? sym_.group_order() : 1u;
    }
    [[nodiscard]] const std::vector<std::vector<std::string>> &groups() const
    {
        static const std::vector<std::vector<std::string>> empty;
        return applied_ ? sym_.task_groups() : empty;
    }
    [[nodiscard]] const engine::ZoneGraph &graph() const
    {
        return explorer_.graph();
    }
    [[nodiscard]] engine::SCVertex initial() const
    {
        return explorer_.initial_vertex();
    }

  private:
    passes::TaskSymmetry sym_;
    bool applied_;
    engine::StateClassExplorer explorer_;
};

verify::MetricsReport analyze(const lower::LoweredSystem &sys, bool symmetry)
{
    SymmetryRun run(sys, symmetry);
    verify::MetricsAnalyzer analyzer(run.graph(), sys.net, run.initial(), &sys.trace, /*exact=*/true);
    analyzer.set_symmetry_task_groups(run.groups());
    return analyzer.analyze();
}

const verify::TaskMetrics *find_task(const verify::MetricsReport &report, const std::string &name)
{
    for (const verify::TaskMetrics &task : report.tasks)
    {
        if (task.name == name)
        {
            return &task;
        }
    }
    return nullptr;
}

lower::LoweredSystem make_symmetric_pair()
{
    return make_net({
        {"T1", 0, 1, 3, 5, {}},
        {"T2", 1, 1, 3, 5, {}},
    });
}

void expect_canonical_invariants(const lower::LoweredSystem &sys, const engine::ZoneGraph &graph)
{
    const auto probes = passes::build_job_probes(sys.net, sys.trace);
    for (std::size_t v = 0; v < graph.num_vertices(); ++v)
    {
        const engine::StateClass state = graph.vertex(v);
        const auto expected = engine::structural_enabled(sys.net, state.marking);
        ASSERT_EQ(state.struct_enabled, expected);

        engine::StateClass rebuilt = state;
        engine::build_clock_layout(rebuilt, sys.net.num_transitions(), probes);
        ASSERT_EQ(rebuilt.clock_vars.size(), state.clock_vars.size());
        for (std::size_t i = 0; i < rebuilt.clock_vars.size(); ++i)
        {
            ASSERT_EQ(rebuilt.clock_vars[i].kind, state.clock_vars[i].kind);
            ASSERT_EQ(rebuilt.clock_vars[i].transition, state.clock_vars[i].transition);
            ASSERT_EQ(rebuilt.clock_vars[i].task, state.clock_vars[i].task);
        }
        ASSERT_EQ(state.zone.size(), state.clock_vars.size());
    }
}

TEST(SymmetryTest, IdenticalTasksOnDistinctCoresAreQuotiented)
{
    const auto sys = make_symmetric_pair();

    SymmetryRun off(sys, false);
    SymmetryRun on(sys, true);

    EXPECT_FALSE(off.applied());
    EXPECT_TRUE(on.applied());
    EXPECT_EQ(on.group_order(), 2u);
    ASSERT_EQ(on.groups().size(), 1u);
    EXPECT_EQ(on.groups().front(), (std::vector<std::string>{"T1", "T2"}));

    EXPECT_LT(on.states(), off.states());
    EXPECT_LT(on.edges(), off.edges());
    expect_canonical_invariants(sys, on.graph());

    const verify::MetricsReport report_off = analyze(sys, false);
    const verify::MetricsReport report_on = analyze(sys, true);
    const verify::TaskMetrics *off1 = find_task(report_off, "T1");
    const verify::TaskMetrics *off2 = find_task(report_off, "T2");
    const verify::TaskMetrics *on1 = find_task(report_on, "T1");
    const verify::TaskMetrics *on2 = find_task(report_on, "T2");
    ASSERT_NE(off1, nullptr);
    ASSERT_NE(off2, nullptr);
    ASSERT_NE(on1, nullptr);
    ASSERT_NE(on2, nullptr);

    ASSERT_TRUE(off1->observed);
    ASSERT_TRUE(off2->observed);
    EXPECT_TRUE(on1->observed);
    EXPECT_TRUE(on2->observed);

    EXPECT_EQ(on1->wcrt.value, off1->wcrt.value);
    EXPECT_EQ(on2->wcrt.value, off2->wcrt.value);
    EXPECT_EQ(on1->wcrt_lb.value, off1->wcrt_lb.value);
    EXPECT_EQ(on2->wcrt_lb.value, off2->wcrt_lb.value);
    EXPECT_EQ(off1->wcrt_lb.value, 5);
    EXPECT_EQ(off2->wcrt_lb.value, 5);
    EXPECT_EQ(on1->bcrt.value, off1->bcrt.value);
    EXPECT_EQ(on2->bcrt.value, off2->bcrt.value);
}

TEST(SymmetryTest, HeterogeneousTasksAreNotMerged)
{
    const auto sys = make_net({
        {"T1", 0, 1, 3, 5, {}},
        {"T2", 1, 1, 2, 4, {}},
    });

    SymmetryRun off(sys, false);
    SymmetryRun on(sys, true);

    EXPECT_FALSE(on.applied());
    EXPECT_EQ(on.group_order(), 1u);
    EXPECT_TRUE(on.groups().empty());
    EXPECT_EQ(on.states(), off.states());
    EXPECT_EQ(on.edges(), off.edges());

    const verify::MetricsReport report_off = analyze(sys, false);
    const verify::MetricsReport report_on = analyze(sys, true);
    const verify::TaskMetrics *off1 = find_task(report_off, "T1");
    const verify::TaskMetrics *off2 = find_task(report_off, "T2");
    const verify::TaskMetrics *on1 = find_task(report_on, "T1");
    const verify::TaskMetrics *on2 = find_task(report_on, "T2");
    ASSERT_NE(off1, nullptr);
    ASSERT_NE(off2, nullptr);
    ASSERT_NE(on1, nullptr);
    ASSERT_NE(on2, nullptr);
    EXPECT_EQ(on1->wcrt.value, off1->wcrt.value);
    EXPECT_EQ(on2->wcrt.value, off2->wcrt.value);
    EXPECT_NE(off1->wcrt.value, off2->wcrt.value);
}

TEST(SymmetryTest, NonIsomorphicLockUserBlocksGrouping)
{
    const auto sys = make_net({
        {"T1", 0, 1, 3, 5, {"L"}},
        {"T2", 1, 1, 3, 5, {"L"}},
        {"T3", 2, 1, 1, 2, {"L"}},
    });

    SymmetryRun off(sys, false);
    SymmetryRun on(sys, true);

    EXPECT_FALSE(on.applied());
    EXPECT_EQ(on.group_order(), 1u);
    EXPECT_TRUE(on.groups().empty());
    EXPECT_EQ(on.states(), off.states());
    EXPECT_EQ(on.edges(), off.edges());
}

TEST(SymmetryTest, DistinctIsolatedLockGroupsAreQuotiented)
{
    const auto sys = make_net({
        {"A1", 0, 1, 3, 5, {"LA"}},
        {"A2", 1, 1, 3, 5, {"LA"}},
        {"B1", 2, 1, 1, 2, {"LB"}},
        {"B2", 3, 1, 1, 2, {"LB"}},
    });

    SymmetryRun off(sys, false);
    SymmetryRun on(sys, true);

    EXPECT_TRUE(on.applied());
    EXPECT_EQ(on.groups().size(), 2u);
    EXPECT_GE(on.group_order(), 2u);
    EXPECT_LT(on.states(), off.states());
    EXPECT_LT(on.edges(), off.edges());

    const verify::MetricsReport report_off = analyze(sys, false);
    const verify::MetricsReport report_on = analyze(sys, true);
    for (const std::string &name : {"A1", "A2", "B1", "B2"})
    {
        const verify::TaskMetrics *off_task = find_task(report_off, name);
        const verify::TaskMetrics *on_task = find_task(report_on, name);
        ASSERT_NE(off_task, nullptr);
        ASSERT_NE(on_task, nullptr);
        EXPECT_EQ(on_task->wcrt.value, off_task->wcrt.value) << name;
        EXPECT_EQ(on_task->wcrt_lb.value, off_task->wcrt_lb.value) << name;
    }
}

TEST(SymmetryTest, ReductionIsOffByDefault)
{
    const auto sys = make_symmetric_pair();
    engine::StateClassExplorer graph(sys.net);
    graph.build(100000);
    EXPECT_GT(graph.statistics().total_states, 0u);
}

} // namespace
