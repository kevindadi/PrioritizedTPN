#include <algorithm>
#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "cli_test_helpers.h"
#include "common/ids.h"
#include "engine/dbm/clock_state.h"
#include "engine/dbm/dbm.h"
#include "engine/dbm/dbm_simd.h"
#include "engine/explorer.h"
#include "engine/semantics.h"
#include "io/tdg_json_reader.h"
#include "lower/lower.h"
#include "model/ptpn/interval.h"
#include "model/ptpn/net.h"
#include "model/tdg/validate.h"
#include "passes/priority_projection.h"
#include "passes/symmetry.h"
#include "tdg_test_helpers.h"
#include "verify/allocation.h"
#include "verify/lp_solver.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace
{

using namespace ptpn;

const verify::TaskMetrics *find_task(const verify::MetricsReport &report, const std::string &name)
{
    for (const auto &t : report.tasks)
    {
        if (t.name == name)
        {
            return &t;
        }
    }
    return nullptr;
}

verify::AnalysisWorkflowResult run_json_workflow(const std::string &json_text,
                                                 const verify::AnalysisOptions &opts = {})
{
    const std::string path = ptpn_test::write_temp_file("audit_reg_", ".json", json_text);
    auto graph_res = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    if (!graph_res.ok())
    {
        ADD_FAILURE() << graph_res.error();
        return {};
    }
    auto res = verify::run_analysis_workflow(graph_res.value(), opts);
    if (!res.ok())
    {
        ADD_FAILURE() << res.error();
        return {};
    }
    return std::move(res.value());
}

class NonPreemptiveTestRule final : public engine::ISchedulerRule
{
  public:
    int effective_priority(const engine::PolicyContext &context, std::size_t transition) const override
    {
        return context.net.transition(TransitionId{transition}).priority;
    }

    engine::PreemptionMode preemption_mode() const override
    {
        return engine::PreemptionMode::NonPreemptive;
    }
};

// ============================================================================
// 1. DBM & Model regressions
// ============================================================================

TEST(AuditRegressions, DbmContainsMatchesZoneContainmentAndFrozenSet)
{
    engine::DBM tight(2);
    tight.set_constraint(0, 1, -2);
    tight.set_constraint(1, 0, 4);
    tight.minimize();

    engine::DBM loose(2);
    loose.set_constraint(0, 1, -1);
    loose.set_constraint(1, 0, 6);
    loose.minimize();

    EXPECT_TRUE(loose.contains(tight));
    EXPECT_FALSE(tight.contains(loose));
    EXPECT_TRUE(tight.contains(tight));

    engine::DBM loose_frozen = loose;
    loose_frozen.freeze_clock(1);
    EXPECT_FALSE(loose_frozen.contains(tight));
    EXPECT_FALSE(loose.contains(loose_frozen));
}

TEST(AuditRegressions, DbmElapseTimeShiftsUnfrozenAgainstFrozen)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, 0);
    dbm.set_constraint(1, 0, 2);
    dbm.set_constraint(0, 2, -3);
    dbm.set_constraint(2, 0, 5);
    dbm.minimize();
    dbm.freeze_clock(2);

    dbm.elapse_time(4);

    // x1 shifts from [0, 2] to [4, 6]; frozen x2 stays [3, 5].
    // Therefore x1 - x2 in [4 - 5, 6 - 3] = [-1, 3].
    EXPECT_EQ(dbm.get_constraint(0, 1), -4);
    EXPECT_EQ(dbm.get_constraint(1, 0), 6);
    EXPECT_EQ(dbm.get_constraint(0, 2), -3);
    EXPECT_EQ(dbm.get_constraint(2, 0), 5);
    EXPECT_EQ(dbm.get_constraint(1, 2), 3);
    EXPECT_EQ(dbm.get_constraint(2, 1), 1);
}

TEST(AuditRegressions, DbmSynchronizeClocksIntersectsStrictNegativeBounds)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, 0);
    dbm.set_constraint(1, 0, 1);
    dbm.set_constraint(0, 2, -3);
    dbm.set_constraint(2, 0, 5);
    dbm.minimize();
    ASSERT_LT(dbm.get_constraint(1, 2), 0);

    // x1 <= 1 and x2 >= 3 are disjoint; synchronizing x1 == x2 must be inconsistent.
    dbm.synchronize_clocks({1, 2});
    EXPECT_FALSE(dbm.is_consistent());
}

TEST(AuditRegressions, DbmResizePrunesStaleFrozenAndPreservesCanonical)
{
    engine::DBM dbm(3);
    dbm.set_constraint(0, 1, -1);
    dbm.set_constraint(1, 0, 3);
    dbm.set_constraint(0, 2, -2);
    dbm.set_constraint(2, 0, 4);
    dbm.minimize();
    dbm.freeze_clock(2);

    dbm.resize(2);
    EXPECT_FALSE(dbm.is_frozen(2));
    EXPECT_TRUE(dbm.frozen_clocks().empty());

    dbm.resize(3);
    EXPECT_FALSE(dbm.is_frozen(2));
    EXPECT_EQ(dbm.get_constraint(0, 2), 0);
    EXPECT_EQ(dbm.get_constraint(2, 0), engine::INF_TIME);
    EXPECT_EQ(dbm.get_constraint(1, 2), 3);
    EXPECT_EQ(dbm.get_constraint(2, 1), engine::INF_TIME);
}

TEST(AuditRegressions, DbmTightenRejectsAlreadyInconsistentDbm)
{
    engine::DBM dbm(2);
    dbm.set_constraint(0, 1, -5);
    dbm.set_constraint(1, 0, 5);
    dbm.minimize();
    ASSERT_FALSE(dbm.tighten(1, 0, 2)); // x1 >= 5 and x1 <= 2 -> inconsistent
    EXPECT_FALSE(dbm.is_consistent());
    EXPECT_FALSE(dbm.tighten(1, 0, 10)); // must stay inconsistent
}

TEST(AuditRegressions, DbmSimdRelaxRowSkipsInfSource)
{
    std::vector<int> row_i = {0, 5, 10, 15, 20, 25, 30, 35};
    const std::vector<int> row_k = {0, -10, -20, -30, -40, -50, -60, -70};
    const std::vector<int> expected = row_i;
    engine::detail::relax_row(row_i.data(), engine::INF_TIME, row_k.data(), row_i.size());
    EXPECT_EQ(row_i, expected);
}

TEST(AuditRegressions, TimeIntervalRejectsEmptyOpenDomainAndGuardsInf)
{
    EXPECT_THROW(petri::TimeInterval(2, 3, true, true), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(kInfTime - 1, kInfTime, true, false), std::invalid_argument);
    EXPECT_THROW(petri::TimeInterval(kInfTime, kInfTime, true, false), std::invalid_argument);
    const petri::TimeInterval max_finite_open(kInfTime - 2, kInfTime, true, false);
    EXPECT_EQ(max_finite_open.effective_earliest(), kInfTime - 1);
    const petri::TimeInterval inf_closed(kInfTime, kInfTime, false, false);
    EXPECT_EQ(inf_closed.effective_earliest(), kInfTime);
}

TEST(AuditRegressions, NetBuilderPreservesRecoveryAndBoundsChecksFire)
{
    petri::NetBuilder builder;
    const PlaceId p0 = builder.add_place("p0", 1);
    const PlaceId p1 = builder.add_place("p1", 1);
    const TransitionId t0 = builder.add_transition("t0", petri::TimeInterval(2, 2), 1, 0, true);
    const TransitionId rec = builder.add_recovery_transition("t0_rec", t0.index(), 3, 1, 0);
    builder.set_initial_marking(p0, 1);
    builder.add_pre_arc(p0, t0);
    builder.add_post_arc(t0, p1);
    const petri::Net net = builder.build();

    ASSERT_TRUE(net.recovery_transition_of(t0.index()).has_value());
    EXPECT_EQ(*net.recovery_transition_of(t0.index()), rec.index());
    EXPECT_THROW(static_cast<void>(net.fire(net.initial_marking(), TransitionId{99})), std::out_of_range);
}

// ============================================================================
// 2. Engine & Semantics regressions
// ============================================================================

TEST(AuditRegressions, NonPreemptiveRuleRetainsRunningCoreSlot)
{
    petri::Net net;
    const PlaceId p_l = net.add_place("p_l", 1);
    const PlaceId p_h = net.add_place("p_h", 1);
    const TransitionId t_l = net.add_transition("L", petri::TimeInterval(2, 2), 1, 0, true);
    const TransitionId t_h = net.add_transition("H", petri::TimeInterval(2, 2), 10, 0, true);
    net.set_pre_arc(p_l, t_l);
    net.set_pre_arc(p_h, t_h);
    net.set_core_parallelism(0, 1);

    engine::StateClass state;
    state.marking = {1, 1};
    const engine::TransitionSet running = {t_l.index()};
    const NonPreemptiveTestRule rule;
    const engine::PolicyContext ctx{net, &state, &running};

    const auto branches = engine::priority_branches({t_l.index(), t_h.index()}, net, rule, ctx);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches[0], (engine::TransitionSet{t_l.index()}));
}

TEST(AuditRegressions, MultiCoreFifoTiePreferencePreservesRunningSlots)
{
    petri::Net net;
    const PlaceId p0 = net.add_place("p0", 1);
    const PlaceId p1 = net.add_place("p1", 1);
    const PlaceId p2 = net.add_place("p2", 1);
    const TransitionId t0 = net.add_transition("T0", petri::TimeInterval(2, 2), 5, 0, true);
    const TransitionId t1 = net.add_transition("T1", petri::TimeInterval(2, 2), 5, 0, true);
    const TransitionId t2 = net.add_transition("T2", petri::TimeInterval(2, 2), 5, 0, true);
    net.set_pre_arc(p0, t0);
    net.set_pre_arc(p1, t1);
    net.set_pre_arc(p2, t2);
    net.set_core_parallelism(0, 2);

    engine::StateClass state;
    state.marking = {1, 1, 1};
    const engine::TransitionSet running = {t0.index(), t1.index()};
    engine::DefaultPtpnRule rule;
    rule.set_tie_mode(petri::TieMode::Fifo);
    const engine::PolicyContext ctx{net, &state, &running};

    const auto branches = engine::priority_branches({t0.index(), t1.index(), t2.index()}, net, rule, ctx);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches[0], (engine::TransitionSet{t0.index(), t1.index()}));
}

TEST(AuditRegressions, StopOnMissDoesNotFalseTriggerOnPeriodicSecondJob)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": ["T1", "T2"],
      "periodic": [{"task": "T1", "period": 3}, {"task": "T2", "period": 4}]
    },
    "nodes": [
      {"id": "T1", "type": "task", "core": 0, "priority": 10, "deadline": 3, "time": [[1, 1]]},
      {"id": "T2", "type": "task", "core": 0, "priority": 5, "deadline": 4, "time": [[1, 1]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions opts;
    opts.stop_on_miss = true;
    const auto wf = run_json_workflow(json, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_FALSE(wf.report->truncated);
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(find_task(*wf.report, "T1")->wcrt.value, 1);
    EXPECT_EQ(find_task(*wf.report, "T2")->wcrt.value, 2);
}

TEST(AuditRegressions, StopOnMissWithResponseDominanceNoFalseDeadlock)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 3, "cores_per_cpu": 1, "policy": "fixed",
      "start": ["H", "B", "C", "D", "A"]
    },
    "nodes": [
      {"id": "H", "type": "task", "core": 2, "priority": 1, "time": [[1, 7]]},
      {"id": "B", "type": "task", "core": 0, "priority": 3, "time": [[4, 9]]},
      {"id": "C", "type": "task", "core": 0, "priority": 2, "time": [[1, 7]]},
      {"id": "D", "type": "task", "core": 2, "priority": 1, "time": [[5, 10]]},
      {"id": "A", "type": "task", "core": 1, "priority": 2, "deadline": 20, "time": [[2, 6]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions opts;
    opts.response_dominance_task = "A";
    opts.stop_on_miss = true;
    const auto wf = run_json_workflow(json, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_FALSE(wf.report->truncated);
    EXPECT_TRUE(wf.report->deadlock_states.empty());
    ASSERT_EQ(wf.report->tasks.size(), 1u);
    EXPECT_EQ(wf.report->tasks[0].wcrt.value, 6);
    EXPECT_EQ(wf.report->tasks[0].verdict, verify::DeadlineVerdict::Meets);
}

// ============================================================================
// 3. Lowering, Validation & Schedulers regressions
// ============================================================================

TEST(AuditRegressions, PeriodicOffsetAndJitterExactNoDoubleJitter)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "periodic": [{"task": "T1", "period": 20, "offset": 5, "jitter": 2}]
    },
    "nodes": [
      {"id": "T1", "type": "task", "core": 0, "priority": 5, "deadline": 15, "time": [[1, 1]]}
    ],
    "edges": []
  })";
    const auto sys = ptpn_test::lower_tdg_json(json);
    bool checked_offset = false;
    bool checked_jitter = false;
    for (const auto &tr : sys.net.transitions())
    {
        if (tr.name == "T1_offset_fire")
        {
            checked_offset = true;
            EXPECT_EQ(tr.time_interval.earliest, 5);
            EXPECT_EQ(tr.time_interval.latest, 5);
        }
        else if (tr.name == "T1_jitter")
        {
            checked_jitter = true;
            EXPECT_EQ(tr.time_interval.earliest, 0);
            EXPECT_EQ(tr.time_interval.latest, 2);
        }
    }
    EXPECT_TRUE(checked_offset);
    EXPECT_TRUE(checked_jitter);
}

TEST(AuditRegressions, DuplicatePeriodicBindingRejected)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "periodic": [{"task": "A", "period": 10}, {"task": "A", "period": 20}]
    },
    "nodes": [{"id": "A", "type": "task", "core": 0, "priority": 1, "time": [[1, 1]]}],
    "edges": []
  })";
    const std::string path = ptpn_test::write_temp_file("dup_periodic_", ".json", json);
    auto g = io::read_tdg_json_file(path);
    std::filesystem::remove(path);
    EXPECT_FALSE(g.ok());
}

TEST(AuditRegressions, DelayedEmptyToForkAndBranchToForkLowerCleanly)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
      "start": ["S0"]
    },
    "nodes": [
      {"id": "S0", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "E0", "type": "empty"},
      {"id": "F1", "type": "fork", "core": -1, "time": [[1, 1]]},
      {"id": "A", "type": "task", "core": 0, "priority": 5, "time": [[2, 2]]},
      {"id": "F2", "type": "fork", "core": -1, "time": [[1, 1]]},
      {"id": "B", "type": "task", "core": 1, "priority": 4, "time": [[2, 2]]}
    ],
    "edges": [
      {"source": "S0", "target": "E0", "kind": "branch"},
      {"source": "E0", "target": "F1", "label": "2"},
      {"source": "F1", "target": "A"},
      {"source": "S0", "target": "F2", "kind": "branch"},
      {"source": "F2", "target": "B"}
    ]
  })";
    const auto wf = run_json_workflow(json);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_TRUE(find_task(*wf.report, "A")->observed);
    EXPECT_TRUE(find_task(*wf.report, "B")->observed);
}

TEST(AuditRegressions, HeterogeneousCorePoliciesIsolateSchedulersAndPreemption)
{
    const std::string edf_fixed = R"({
    "configuration": {
      "policy": "edf", "num_cpus": 2, "cores_per_cpu": 1,
      "core_policies": {"1": "fixed"},
      "start": ["T0", "T1"],
      "periodic": [{"task": "T0", "period": 10}]
    },
    "nodes": [
      {"id": "T0", "type": "task", "core": 0, "priority": 1, "deadline": 5, "time": [[2, 2]]},
      {"id": "T1", "type": "task", "core": 1, "priority": 1, "deadline": 5, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto wf1 = run_json_workflow(edf_fixed);
    ASSERT_TRUE(wf1.report.has_value());
    EXPECT_TRUE(wf1.report->schedulable);
    EXPECT_EQ(find_task(*wf1.report, "T0")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf1.report, "T1")->wcrt.value, 2);

    const std::string resume_restart = R"({
    "configuration": {
      "policy": "fixed_prior_with_resume", "num_cpus": 2, "cores_per_cpu": 1,
      "core_policies": {"0": "fixed_prior_with_resume", "1": "fixed_prior_with_restart"},
      "start": ["L0", "L1"],
      "periodic": [
        {"task": "H0", "period": 50, "offset": 2},
        {"task": "H1", "period": 50, "offset": 2}
      ]
    },
    "nodes": [
      {"id": "L0", "type": "task", "core": 0, "priority": 1, "deadline": 20, "time": [[5, 5]]},
      {"id": "H0", "type": "task", "core": 0, "priority": 10, "deadline": 20, "time": [[2, 2]]},
      {"id": "L1", "type": "task", "core": 1, "priority": 1, "deadline": 20, "time": [[5, 5]]},
      {"id": "H1", "type": "task", "core": 1, "priority": 10, "deadline": 20, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto wf2 = run_json_workflow(resume_restart);
    ASSERT_TRUE(wf2.report.has_value());
    // Core 0 resumes (5 + 2 = 7); Core 1 restarts after 2 ticks of work (2 + 2 + 5 = 9).
    EXPECT_EQ(find_task(*wf2.report, "L0")->wcrt.value, 7);
    EXPECT_EQ(find_task(*wf2.report, "L1")->wcrt.value, 9);
}

TEST(AuditRegressions, MulticoreSrpIsolatesUnrelatedCoresAndPcpAllowsSpinlock)
{
    const std::string srp_mc = R"({
    "configuration": {
      "policy": "srp", "num_cpus": 2, "cores_per_cpu": 1,
      "shared_locks": ["mutex_L"],
      "start": ["Holder0"],
      "periodic": [
        {"task": "High0", "period": 30, "offset": 10},
        {"task": "Unrelated1", "period": 30, "offset": 1}
      ]
    },
    "nodes": [
      {"id": "Holder0", "type": "task", "core": 0, "priority": 1, "deadline": 20, "locks": ["mutex_L"],
       "time": [[0, 0], [5, 5], [0, 0]]},
      {"id": "High0", "type": "task", "core": 0, "priority": 10, "deadline": 20, "locks": ["mutex_L"],
       "time": [[0, 0], [1, 1], [0, 0]]},
      {"id": "Unrelated1", "type": "task", "core": 1, "priority": 5, "deadline": 3, "locks": [], "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto srp_wf = run_json_workflow(srp_mc);
    ASSERT_TRUE(srp_wf.report.has_value());
    EXPECT_EQ(find_task(*srp_wf.report, "Unrelated1")->wcrt.value, 2);
    EXPECT_EQ(find_task(*srp_wf.report, "Unrelated1")->verdict, verify::DeadlineVerdict::Meets);

    const std::string pcp_spin = R"({
    "configuration": {
      "policy": "pcp", "num_cpus": 2, "cores_per_cpu": 1,
      "resources": [{"id": "m0", "kind": "mutex"}, {"id": "s1", "kind": "spin"}],
      "start": ["Holder", "Spinner"]
    },
    "nodes": [
      {"id": "Holder", "type": "task", "core": 0, "priority": 1, "locks": ["m0"], "time": [[0, 0], [4, 4], [0, 0]]},
      {"id": "HighM", "type": "task", "core": 0, "priority": 10, "locks": ["m0"], "time": [[0, 0], [1, 1], [0, 0]]},
      {"id": "Spinner", "type": "task", "core": 1, "priority": 5, "locks": ["s1"], "time": [[1, 1], [2, 2], [1, 1]]}
    ],
    "edges": []
  })";
    const auto pcp_wf = run_json_workflow(pcp_spin);
    ASSERT_TRUE(pcp_wf.report.has_value());
    EXPECT_TRUE(pcp_wf.report->deadlock_states.empty());
    EXPECT_EQ(find_task(*pcp_wf.report, "Spinner")->wcrt.value, 4);
}

TEST(AuditRegressions, LlfSupportsDependencyEdges)
{
    const std::string llf_dep = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "llf", "start": ["A"]},
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 5, "time": [[2, 2]]},
      {"id": "B", "type": "task", "core": 0, "deadline": 5, "time": [[3, 3]]}
    ],
    "edges": [{"source": "A", "target": "B"}]
  })";
    const auto wf = run_json_workflow(llf_dep);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(find_task(*wf.report, "A")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf.report, "B")->wcrt.value, 3);
}

// ============================================================================
// 4. Reduction Passes regressions
// ============================================================================

TEST(AuditRegressions, PriorityWcrtRespectsCorePoliciesAndSegmentPriority)
{
    const std::string seg_override = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed", "start": ["Focus", "Boosted"]},
    "nodes": [
      {"id": "Focus", "type": "task", "core": 0, "priority": 5, "deadline": 6, "time": [[3, 3]]},
      {"id": "Boosted", "type": "task", "core": 0, "priority": 1, "deadline": 10,
       "time": [{"min": 4, "max": 4, "priority": 10}]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions opts;
    opts.priority_wcrt_task = "Focus";
    const auto wf = run_json_workflow(seg_override, opts);
    ASSERT_TRUE(wf.report.has_value());
    ASSERT_EQ(wf.report->tasks.size(), 1u);
    EXPECT_EQ(wf.report->tasks[0].wcrt.value, 7);
    EXPECT_EQ(wf.report->tasks[0].verdict, verify::DeadlineVerdict::Misses);

    const std::string edf_core = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "core_policies": {"0": "edf"}, "start": ["A"]
    },
    "nodes": [{"id": "A", "type": "task", "core": 0, "priority": 5, "deadline": 5, "time": [[2, 2]]}],
    "edges": []
  })";
    const auto g = ptpn_test::parse_tdg(edf_core);
    EXPECT_THROW(static_cast<void>(passes::project_priority_wcrt(g, "A")), UnsupportedClassError);
}

TEST(AuditRegressions, ConeProjectionPreservesRecoveryCostAndDeadlocks)
{
    const std::string rec_json = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": ["L"],
      "periodic": [{"task": "H", "period": 50, "offset": 2}]
    },
    "nodes": [
      {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 20, "time": [[5, 5]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 20, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions opts;
    opts.reduction = verify::WorkflowReduction::Cone;
    opts.recovery_cost = 3;
    const auto wf = run_json_workflow(rec_json, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_EQ(find_task(*wf.report, "L")->wcrt.value, 10);

    const std::string abba = R"({
    "configuration": {
      "num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
      "shared_locks": ["mutex1", "mutex2"], "start": ["A", "B"]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 5, "locks": ["mutex1", "mutex2"],
       "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]]},
      {"id": "B", "type": "task", "core": 1, "priority": 5, "locks": ["mutex2", "mutex1"],
       "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions cone_opts;
    cone_opts.reduction = verify::WorkflowReduction::Cone;
    const auto abba_wf = run_json_workflow(abba, cone_opts);
    ASSERT_TRUE(abba_wf.report.has_value());
    EXPECT_FALSE(abba_wf.report->deadlock_states.empty());
    EXPECT_EQ(abba_wf.report->schedulability, verify::Schedulability::Unschedulable);
}

TEST(AuditRegressions, SymmetryRespectsCorePoliciesExcludesChainsAndPoolsMinBcrt)
{
    const std::string diff_pol = R"({
    "configuration": {
      "num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
      "core_policies": {"0": "fixed_prior_with_resume", "1": "fixed_prior_with_restart"},
      "start": ["T0", "T1"]
    },
    "nodes": [
      {"id": "T0", "type": "task", "core": 0, "priority": 1, "time": [[3, 5]]},
      {"id": "T1", "type": "task", "core": 1, "priority": 1, "time": [[3, 5]]}
    ],
    "edges": []
  })";
    const auto sys_diff = ptpn_test::lower_tdg_json(diff_pol);
    const passes::TaskSymmetry sym_diff(sys_diff.net, sys_diff.trace);
    EXPECT_FALSE(sym_diff.has_nontrivial_group());

    const std::string bcrt_sym = R"({
    "configuration": {
      "num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
      "shared_locks": ["mutex0"], "start": ["T0", "T1"]
    },
    "nodes": [
      {"id": "T0", "type": "task", "core": 0, "priority": 1, "locks": ["mutex0"], "time": [[1, 1], [3, 3], [1, 1]]},
      {"id": "T1", "type": "task", "core": 1, "priority": 1, "locks": ["mutex0"], "time": [[1, 1], [3, 3], [1, 1]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions sym_opts;
    sym_opts.reduction = verify::WorkflowReduction::Symmetry;
    const auto wf = run_json_workflow(bcrt_sym, sym_opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.symmetry_applied);
    // T0 and T1 contend on m0: winner finishes in 5 (BCRT=5), loser waits 3 -> finishes in 8 (WCRT=8).
    EXPECT_EQ(find_task(*wf.report, "T0")->bcrt.value, 5);
    EXPECT_EQ(find_task(*wf.report, "T0")->wcrt.value, 8);
    EXPECT_EQ(find_task(*wf.report, "T1")->bcrt.value, 5);
    EXPECT_EQ(find_task(*wf.report, "T1")->wcrt.value, 8);
}

// ============================================================================
// 5. Verification, Path-LP, Metrics & Allocation regressions
// ============================================================================

TEST(AuditRegressions, WindowLpDoesNotPruneStarvationBehindShorterSibling)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
      "start": ["Root", "Target"]
    },
    "nodes": [
      {"id": "Root", "type": "task", "core": 0, "priority": 10, "time": [[0, 0]]},
      {"id": "DoneBranch", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "StarveA", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "StarveB", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
      {"id": "Target", "type": "task", "core": 0, "priority": 1, "deadline": 10, "time": [[1, 1]]}
    ],
    "edges": [
      {"source": "Root", "target": "DoneBranch", "kind": "branch"},
      {"source": "Root", "target": "StarveA", "kind": "branch"},
      {"source": "StarveA", "target": "StarveB"},
      {"source": "StarveB", "target": "StarveA"}
    ]
  })";
    const auto wf = run_json_workflow(json);
    ASSERT_TRUE(wf.report.has_value());
    const auto *t = find_task(*wf.report, "Target");
    ASSERT_NE(t, nullptr);
    EXPECT_TRUE(t->non_completion_certified);
    EXPECT_TRUE(t->wcrt.infinite);
    EXPECT_EQ(t->verdict, verify::DeadlineVerdict::Misses);
    EXPECT_EQ(wf.report->schedulability, verify::Schedulability::Unschedulable);
}

TEST(AuditRegressions, FifoPathLpEnforcesArrivalOrderConstraints)
{
    const std::string json = R"({
    "configuration": {
      "policy": "fifo", "num_cpus": 1, "cores_per_cpu": 1,
      "start": ["Busy"],
      "periodic": [
        {"task": "A", "period": 50, "offset": 1, "jitter": 4},
        {"task": "B", "period": 50, "offset": 4, "jitter": 0}
      ]
    },
    "nodes": [
      {"id": "Busy", "type": "task", "core": 0, "priority": 1, "deadline": 50, "time": [[10, 10]]},
      {"id": "A", "type": "task", "core": 0, "priority": 1, "deadline": 50, "time": [[1, 1]]},
      {"id": "B", "type": "task", "core": 0, "priority": 1, "deadline": 50, "time": [[5, 5]]}
    ],
    "edges": []
  })";
    const auto wf = run_json_workflow(json);
    ASSERT_TRUE(wf.report.has_value());
    const auto *a = find_task(*wf.report, "A");
    ASSERT_NE(a, nullptr);
    // Exact FIFO WCRT(A) = 12 (when B arrives at t=4 <= t_A, A finishes at t=16, 16-4=12).
    EXPECT_EQ(a->wcrt.value, 12);
    EXPECT_EQ(a->wcrt_lb.value, 12);
    EXPECT_TRUE(a->wcrt_exact);
}

TEST(AuditRegressions, MultiJobOverlapGuardsExactnessAndLocalDeadlock)
{
    const std::string json = R"({
    "configuration": {
      "policy": "fixed", "num_cpus": 1, "cores_per_cpu": 1,
      "task_place_capacity": 2,
      "start": ["T_fast", "T_other"],
      "periodic": [
        {"task": "T_fast", "period": 1},
        {"task": "T_other", "period": 5}
      ]
    },
    "nodes": [
      {"id": "T_fast", "type": "task", "core": 0, "priority": 10, "deadline": 5, "time": [[2, 2]]},
      {"id": "T_other", "type": "task", "core": 0, "priority": 1, "deadline": 10, "time": [[1, 1]]}
    ],
    "edges": []
  })";
    const auto wf = run_json_workflow(json);
    ASSERT_TRUE(wf.report.has_value());
    const auto *fast = find_task(*wf.report, "T_fast");
    ASSERT_NE(fast, nullptr);
    EXPECT_FALSE(fast->local_deadlock);
    EXPECT_FALSE(fast->wcrt_exact);
    EXPECT_EQ(fast->verdict, verify::DeadlineVerdict::Unknown);
}

TEST(AuditRegressions, TruncatedGraphWithoutDeadlinesReportsUnknown)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed", "start": ["A", "B"]},
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "priority": 1, "time": [[1, 3]]},
      {"id": "B", "type": "task", "core": 1, "priority": 1, "time": [[1, 3]]}
    ],
    "edges": []
  })";
    verify::AnalysisOptions opts;
    opts.max_states = 2;
    const auto wf = run_json_workflow(json, opts);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->truncated);
    EXPECT_FALSE(wf.report->deadlock_analysis_certified);
    EXPECT_EQ(wf.report->schedulability, verify::Schedulability::Unknown);
    EXPECT_FALSE(wf.report->schedulable);
}

TEST(AuditRegressions, SuspensionPermanentCycleRejectsZeroPriorService)
{
    // Gate fires at [0, 0] before Low gets any positive execution time, entering LoopA <-> LoopB.
    // Because prior_service == 0 along this path, it must NOT certify permanent_suspension.
    const std::string json = R"({
    "configuration": {
      "policy": "fixed", "num_cpus": 1, "cores_per_cpu": 1,
      "start": ["Gate", "Low"]
    },
    "nodes": [
      {"id": "Gate", "type": "task", "core": 0, "priority": 10, "time": [[0, 0]]},
      {"id": "Low", "type": "task", "core": 0, "priority": 1, "deadline": 20, "time": [[5, 5]]},
      {"id": "LoopA", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]]},
      {"id": "LoopB", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]]}
    ],
    "edges": [
      {"source": "Gate", "target": "LoopA"},
      {"source": "LoopA", "target": "LoopB"},
      {"source": "LoopB", "target": "LoopA"}
    ]
  })";
    verify::AnalysisOptions opts;
    opts.check_max_suspension = true;
    opts.max_suspension_threshold = 3.0;
    const auto wf = run_json_workflow(json, opts);
    ASSERT_TRUE(wf.report.has_value());
    const auto *low = find_task(*wf.report, "Low");
    ASSERT_NE(low, nullptr);
    EXPECT_FALSE(low->suspension.permanent_suspension_certified);
    EXPECT_EQ(low->suspension.verdict, verify::SuspensionVerdict::Safe);
}

TEST(AuditRegressions, AllocationSupportsMultiSlotCoresPerCpuAndDeduplicatesHeuristic)
{
    const std::string two_slot = R"({
    "configuration": {
      "policy": "fixed", "num_cpus": 1, "cores_per_cpu": 2,
      "start": ["T1", "T2"],
      "periodic": [{"task": "T1", "period": 10}, {"task": "T2", "period": 10}]
    },
    "nodes": [
      {"id": "T1", "type": "task", "core": 0, "priority": 2, "deadline": 10, "time": [[6, 6]]},
      {"id": "T2", "type": "task", "core": 0, "priority": 1, "deadline": 10, "time": [[6, 6]]}
    ],
    "edges": []
  })";
    const auto g1 = ptpn_test::parse_tdg(two_slot);
    const auto r1 = verify::search_allocations(g1);
    EXPECT_EQ(r1.feasible_count, 1u);
    ASSERT_TRUE(r1.best.has_value());
    EXPECT_TRUE(r1.best->feasible);
    EXPECT_EQ(r1.best->max_wcrt, 6);

    // Heuristic search must never re-evaluate or duplicate the same assignment in pareto/feasible_count.
    const std::string heur = R"({
    "configuration": {
      "policy": "fixed", "num_cpus": 3, "cores_per_cpu": 1,
      "start": ["T0", "T1", "T2"]
    },
    "nodes": [
      {"id": "T0", "type": "task", "core": 0, "allowed_cores": [0, 1, 2], "priority": 3, "time": [[2, 2]]},
      {"id": "T1", "type": "task", "core": 1, "allowed_cores": [0, 1, 2], "priority": 2, "time": [[2, 2]]},
      {"id": "T2", "type": "task", "core": 2, "allowed_cores": [0, 1, 2], "priority": 1, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto g2 = ptpn_test::parse_tdg(heur);
    verify::AllocationOptions aopts;
    aopts.max_candidates = 10; // < 27 => Heuristic strategy
    const auto r2 = verify::search_allocations(g2, aopts);
    EXPECT_EQ(r2.strategy, verify::AllocationStrategy::Heuristic);
    std::set<std::vector<std::pair<std::string, int>>> unique_pareto;
    for (const auto &c : r2.pareto)
    {
        EXPECT_TRUE(unique_pareto.insert(c.assignment).second);
    }
}

TEST(AuditRegressions, LpSolverDistinguishesInfeasibleFromUnbounded)
{
    verify::LinearProgram prog;
    prog.num_vars = 2;
    prog.maximize = true;
    prog.obj = {1.0, 1.0};
    prog.col_lower = {0.0, 0.0};
    prog.col_upper = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};

    // x0 - x1 <= -1 and x0 - x1 >= 1 -> infeasible while objective is unbounded in recession direction!
    verify::SparseRow r1;
    r1.cols = {0, 1};
    r1.coeffs = {1.0, -1.0};
    r1.upper = -1.0;
    prog.rows.push_back(std::move(r1));

    verify::SparseRow r2;
    r2.cols = {0, 1};
    r2.coeffs = {1.0, -1.0};
    r2.lower = 1.0;
    prog.rows.push_back(std::move(r2));

    const verify::SolveResult res = verify::solve_linear_program(prog);
    EXPECT_FALSE(res.optimal);
    EXPECT_FALSE(res.unbounded);
    EXPECT_TRUE(res.infeasible);
}

} // namespace
