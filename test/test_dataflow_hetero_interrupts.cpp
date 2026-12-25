#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <string>

#include "common/diagnostics.h"
#include "io/json_writers.h"
#include "io/mermaid_writer.h"
#include "io/tdg_json_reader.h"
#include "lower/lower.h"
#include "verify/allocation.h"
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

const verify::ChainMetrics *find_chain(const verify::MetricsReport &report, const std::string &id)
{
    for (const auto &c : report.chains)
    {
        if (c.id == id)
        {
            return &c;
        }
    }
    return nullptr;
}

verify::AnalysisWorkflowResult run_json(const std::string &json_text, const verify::AnalysisOptions &opts = {},
                                        Diagnostics *diag = nullptr)
{
    io::TdgReadOptions ropts;
    ropts.allow_pending_time = false;
    auto loaded = io::read_tdg_json_string(json_text, "test.json", ropts, diag);
    EXPECT_TRUE(loaded.ok()) << loaded.error();
    if (!loaded.ok())
    {
        return {};
    }
    auto res = verify::run_analysis_workflow(loaded.value(), opts, diag);
    EXPECT_TRUE(res.ok()) << res.error();
    return res.ok() ? std::move(res).take() : verify::AnalysisWorkflowResult{};
}

bool has_diag_code(const Diagnostics &diag, std::string_view code)
{
    for (const auto &d : diag.entries())
    {
        if (d.code == code)
        {
            return true;
        }
    }
    return false;
}

// ============================================================================
// 1. Dataflow: Register/Blackboard, Data Age & Reaction Time, Bounded Channels
// ============================================================================

TEST(DataflowTest, MultiRateDataAgeAndReactionTimeExact)
{
    // Classic Feiertag/AUTOSAR multi-rate register chain:
    //   T0 (P=10, C=2, core 0) --dataflow--> T1 (P=15, C=3, core 1)
    // Hyperperiod = 30:
    //   T0@0..2   -> overwritten at t=12 before T1@15
    //   T0@10..12 -> read by T1@15..18  (age = 8)
    //   T0@20..22 -> read by T1@30..33  (age = 13)
    //   => Exact Max Data Age = 13, Min Data Age = 8.
    // Reaction time (event arrives just after T0 samples):
    //   t=0+  -> T0@10..12 -> T1@15..18 (18)
    //   t=10+ -> T0@20..22 -> T1@30..33 (23)
    //   t=20+ -> T0@30..32 -> T1@45..48 (28)
    //   => Exact Max Reaction Time = 28, Min Reaction Time = 8.
    const std::string json_text = R"({
      "graph": { "name": "MultiRateCauseEffect" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "start": ["T0", "T1"],
        "periodic": [
          { "task": "T0", "period": 10 },
          { "task": "T1", "period": 15 }
        ]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
        { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[3, 3]] }
      ],
      "edges": [
        { "source": "T0", "target": "T1", "kind": "dataflow", "payload_bytes": 64 }
      ],
      "chains": [
        { "id": "age_c", "semantics": "data_age", "tasks": ["T0", "T1"], "deadline": 15 },
        { "id": "react_c", "semantics": "reaction_time", "tasks": ["T0", "T1"], "deadline": 30 }
      ]
    })";

    Diagnostics diag;
    const auto wf = run_json(json_text, {}, &diag);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_FALSE(has_diag_code(diag, "E-VAL-030")); // dataflow edge is non-blocking; no start-warning

    const auto *age = find_chain(*wf.report, "age_c");
    const auto *react = find_chain(*wf.report, "react_c");
    ASSERT_NE(age, nullptr);
    ASSERT_NE(react, nullptr);

    EXPECT_EQ(age->semantics, tdg::ChainSemantics::DataAge);
    EXPECT_TRUE(age->observed);
    EXPECT_TRUE(age->wcrt_exact);
    EXPECT_FALSE(age->wcrt.infinite);
    EXPECT_EQ(age->wcrt.value, 13);
    EXPECT_EQ(age->bcrt.value, 8);
    EXPECT_EQ(age->verdict, verify::DeadlineVerdict::Meets);

    EXPECT_EQ(react->semantics, tdg::ChainSemantics::ReactionTime);
    EXPECT_TRUE(react->observed);
    EXPECT_TRUE(react->wcrt_exact);
    EXPECT_FALSE(react->wcrt.infinite);
    EXPECT_EQ(react->wcrt.value, 28);
    EXPECT_EQ(react->bcrt.value, 8);
    EXPECT_EQ(react->verdict, verify::DeadlineVerdict::Meets);
    EXPECT_TRUE(wf.report->schedulable);

    const auto parsed_json = nlohmann::json::parse(io::format_metrics_json(*wf.report));
    ASSERT_EQ(parsed_json["chains"].size(), 2u);
    EXPECT_EQ(parsed_json["chains"][0]["semantics"], "data_age");
    EXPECT_EQ(parsed_json["chains"][1]["semantics"], "reaction_time");
}

TEST(DataflowTest, DataAgeFasterConsumerTracksLastReadBeforeOverwrite)
{
    // Slow producer T0 (P=15, C=3) -> fast consumer T1 (P=5, C=2):
    // T0@0 writes at t=3, next overwrite at t=18.
    // T1 jobs reading T0@0 release at t=5 (done 7), t=10 (done 12), t=15 (done 17).
    // => Exact Max Data Age = 17, Min Data Age = 7.
    const std::string json_text = R"({
      "graph": { "name": "FastConsumerAge" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "start": ["T0", "T1"],
        "periodic": [
          { "task": "T0", "period": 15 },
          { "task": "T1", "period": 5 }
        ]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[3, 3]] },
        { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
      ],
      "edges": [
        { "source": "T0", "target": "T1", "kind": "register" }
      ],
      "chains": [
        { "id": "mda", "semantics": "data_age", "tasks": ["T0", "T1"], "deadline": 16 }
      ]
    })";

    const auto wf = run_json(json_text);
    ASSERT_TRUE(wf.report.has_value());
    const auto *mda = find_chain(*wf.report, "mda");
    ASSERT_NE(mda, nullptr);
    EXPECT_TRUE(mda->wcrt_exact);
    EXPECT_EQ(mda->wcrt.value, 17);
    EXPECT_EQ(mda->bcrt.value, 7);
    EXPECT_EQ(mda->verdict, verify::DeadlineVerdict::Misses);
    EXPECT_FALSE(wf.report->schedulable);
}

TEST(DataflowTest, DataflowPropagationDelayShiftsCommitVisibility)
{
    // T0 (P=10, C=2, start at t=0) -> T1 (P=10, C=2, offset=5).
    // With delay=[2, 2]: T0 writes at t=2, visible at t=4 < 5 => T1@5 reads it, finishes t=7 (age=7).
    // With delay=[4, 4]: T0 writes at t=2, visible at t=6 > 5 => T1@5 misses it, T1@15 reads it, finishes t=17 (age=17).
    const auto make_json = [](int delay) {
        return R"({
          "graph": { "name": "DelayedRegister" },
          "configuration": {
            "num_cpus": 2,
            "policy": "fixed",
            "start": ["T0"],
            "periodic": [
              { "task": "T0", "period": 10 },
              { "task": "T1", "period": 10, "offset": 5 }
            ]
          },
          "nodes": [
            { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
            { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
          ],
          "edges": [
            { "source": "T0", "target": "T1", "kind": "dataflow", "delay": [)" +
               std::to_string(delay) + ", " + std::to_string(delay) + R"(] }
          ],
          "chains": [
            { "id": "c", "semantics": "data_age", "tasks": ["T0", "T1"] }
          ]
        })";
    };

    const auto fast = run_json(make_json(2));
    ASSERT_TRUE(fast.report.has_value());
    const auto *c_fast = find_chain(*fast.report, "c");
    ASSERT_NE(c_fast, nullptr);
    EXPECT_EQ(c_fast->wcrt.value, 7);

    const auto slow = run_json(make_json(4));
    ASSERT_TRUE(slow.report.has_value());
    const auto *c_slow = find_chain(*slow.report, "c");
    ASSERT_NE(c_slow, nullptr);
    EXPECT_EQ(c_slow->wcrt.value, 17);
}

TEST(DataflowTest, BoundedFifoChannelOverflowDropAndCyclicFeedback)
{
    // A) Fast producer P (P=4, C=1) -> slow periodic consumer C (P=12, C=2) through channel(buffer_size=2):
    //    must detect overflow and emit R-ANA-007.
    const std::string overflow_json = R"({
      "graph": { "name": "ChannelOverflow" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["P", "C"],
        "periodic": [
          { "task": "P", "period": 4 },
          { "task": "C", "period": 12 }
        ]
      },
      "nodes": [
        { "id": "P", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]] },
        { "id": "C", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
      ],
      "edges": [
        { "source": "P", "target": "C", "kind": "channel", "buffer_size": 2, "payload_bytes": 128 }
      ]
    })";
    Diagnostics diag_ov;
    const auto wf_ov = run_json(overflow_json, {}, &diag_ov);
    ASSERT_TRUE(wf_ov.report.has_value());
    ASSERT_EQ(wf_ov.report->channels.size(), 1u);
    EXPECT_EQ(wf_ov.report->channels[0].buffer_size, 2);
    EXPECT_EQ(wf_ov.report->channels[0].max_occupancy, 2);
    EXPECT_TRUE(wf_ov.report->channels[0].overflow);
    EXPECT_FALSE(wf_ov.report->bounded);
    EXPECT_FALSE(wf_ov.report->schedulable);
    EXPECT_TRUE(has_diag_code(diag_ov, "R-ANA-007"));

    // B) Same channel with overrun_policy="drop" saturates without overflow.
    const std::string drop_json = R"({
      "graph": { "name": "ChannelDrop" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["P", "C"],
        "periodic": [
          { "task": "P", "period": 4 },
          { "task": "C", "period": 12 }
        ]
      },
      "nodes": [
        { "id": "P", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]] },
        { "id": "C", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
      ],
      "edges": [
        { "source": "P", "target": "C", "kind": "channel", "buffer_size": 2, "overrun_policy": "drop" }
      ]
    })";
    Diagnostics diag_drop;
    const auto wf_drop = run_json(drop_json, {}, &diag_drop);
    ASSERT_TRUE(wf_drop.report.has_value());
    ASSERT_EQ(wf_drop.report->channels.size(), 1u);
    EXPECT_FALSE(wf_drop.report->channels[0].overflow);
    EXPECT_TRUE(wf_drop.report->channels[0].drop_on_full);
    EXPECT_TRUE(wf_drop.report->bounded);
    EXPECT_FALSE(has_diag_code(diag_drop, "R-ANA-007"));

    // C) Cyclic feedback SDF loop with initial_tokens=1 on feedback channel B -> A: deadlock-free!
    const std::string feedback_json = R"({
      "graph": { "name": "SdfFeedback" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["A"],
        "periodic": [ { "task": "A", "period": 10 } ]
      },
      "nodes": [
        { "id": "A", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]], "deadline": 10 },
        { "id": "B", "type": "task", "core": 1, "priority": 10, "time": [[3, 3]], "deadline": 10 }
      ],
      "edges": [
        { "source": "A", "target": "B", "kind": "channel", "buffer_size": 2 },
        { "source": "B", "target": "A", "kind": "channel", "buffer_size": 2, "initial_tokens": 1 }
      ]
    })";
    const auto wf_fb = run_json(feedback_json);
    ASSERT_TRUE(wf_fb.report.has_value());
    EXPECT_TRUE(wf_fb.report->deadlock_states.empty());
    EXPECT_TRUE(wf_fb.report->schedulable);
    ASSERT_EQ(wf_fb.report->channels.size(), 2u);
    EXPECT_FALSE(wf_fb.report->channels[0].overflow);
    EXPECT_FALSE(wf_fb.report->channels[1].overflow);
    const auto *ta = find_task(*wf_fb.report, "A");
    const auto *tb = find_task(*wf_fb.report, "B");
    ASSERT_NE(ta, nullptr);
    ASSERT_NE(tb, nullptr);
    EXPECT_EQ(ta->wcrt.value, 2);
    EXPECT_EQ(tb->wcrt.value, 3);
}

TEST(DataflowTest, ValidationRejectsInvalidDataflowAndChannelFields)
{
    const std::string bad_reg = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [
        { "id": "A", "type": "task", "core": 0, "time": [[1, 1]] },
        { "id": "B", "type": "task", "core": 0, "time": [[1, 1]] }
      ],
      "edges": [
        { "source": "A", "target": "B", "kind": "dataflow", "buffer_size": 2 }
      ]
    })";
    Diagnostics d1;
    EXPECT_FALSE(io::read_tdg_json_string(bad_reg, "bad_reg.json", {}, &d1).ok());
    EXPECT_TRUE(has_diag_code(d1, "E-VAL-033"));

    const std::string bad_init = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [
        { "id": "A", "type": "task", "core": 0, "time": [[1, 1]] },
        { "id": "B", "type": "task", "core": 0, "time": [[1, 1]] }
      ],
      "edges": [
        { "source": "A", "target": "B", "kind": "channel", "buffer_size": 2, "initial_tokens": 3 }
      ]
    })";
    Diagnostics d2;
    EXPECT_FALSE(io::read_tdg_json_string(bad_init, "bad_init.json", {}, &d2).ok());
    EXPECT_TRUE(has_diag_code(d2, "E-VAL-001"));

    const std::string bad_chain = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [ { "id": "A", "type": "task", "core": 0, "time": [[1, 1]] } ],
      "chains": [ { "id": "c1", "semantics": "bogus", "tasks": ["A"] } ]
    })";
    Diagnostics d3;
    EXPECT_FALSE(io::read_tdg_json_string(bad_chain, "bad_chain.json", {}, &d3).ok());
    EXPECT_TRUE(has_diag_code(d3, "E-VAL-034"));
}

// ============================================================================
// 2. Heterogeneous Multicore: Core Types, Speed Scaling, Profiles & Allocation
// ============================================================================

TEST(HeterogeneousTest, SpeedScalingScalesComputeOnlyNotSuspendAndExportsCoreMeta)
{
    const std::string json_text = R"({
      "graph": { "name": "BigLittleSpeed" },
      "configuration": {
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "big", "speed": 2.0 },
          { "id": 1, "type": "little", "speed": 1.0 }
        ],
        "start": ["T_io"]
      },
      "nodes": [
        {
          "id": "T_io",
          "type": "task",
          "core": 0,
          "priority": 10,
          "segments": [
            { "kind": "compute", "time": [4, 6] },
            { "kind": "suspend", "time": [5, 5] },
            { "kind": "compute", "time": [2, 4] }
          ]
        }
      ]
    })";

    const auto wf = run_json(json_text);
    ASSERT_TRUE(wf.report.has_value());
    const auto *t = find_task(*wf.report, "T_io");
    ASSERT_NE(t, nullptr);
    // Compute scaled by 2.0: [2,3] + [1,2] => bcet=3, wcet=5; suspend stays [5,5] => BCRT=8, WCRT=10.
    EXPECT_EQ(t->bcet, 3);
    EXPECT_EQ(t->wcet, 5);
    EXPECT_EQ(t->bcrt.value, 8);
    EXPECT_EQ(t->wcrt.value, 10);

    ASSERT_EQ(wf.report->cores.size(), 1u);
    EXPECT_EQ(wf.report->cores[0].core_type, "big");
    EXPECT_DOUBLE_EQ(wf.report->cores[0].speed, 2.0);

    const auto metrics_json = nlohmann::json::parse(io::format_metrics_json(*wf.report));
    EXPECT_EQ(metrics_json["cores"][0]["core_type"], "big");
    EXPECT_DOUBLE_EQ(metrics_json["cores"][0]["speed"].get<double>(), 2.0);
}

TEST(HeterogeneousTest, PerCoreTypeAndPerCoreOverridesAndPerCorePreemptionCost)
{
    const std::string json_text = R"({
      "graph": { "name": "HeteroOverrides" },
      "configuration": {
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "big", "speed": 2.0, "preemption_cost": 1 },
          { "id": 1, "type": "dsp", "speed": 1.0, "preemption_cost": 0 }
        ],
        "start": ["Low", "DspTask"],
        "periodic": [
          { "task": "High", "period": 10, "offset": 2 }
        ]
      },
      "nodes": [
        {
          "id": "Low",
          "type": "task",
          "core": 0,
          "priority": 5,
          "time_by_core_type": { "big": [[4, 4]], "dsp": [[10, 10]] }
        },
        {
          "id": "High",
          "type": "task",
          "core": 0,
          "priority": 20,
          "time_by_core": { "0": [[2, 2]] },
          "time_by_core_type": { "big": [[9, 9]] }
        },
        {
          "id": "DspTask",
          "type": "task",
          "allowed_core_types": ["dsp"],
          "priority": 10,
          "time_by_core_type": { "big": [[6, 6]], "dsp": [[1, 1]] }
        }
      ]
    })";

    const auto wf = run_json(json_text);
    ASSERT_TRUE(wf.report.has_value());
    const auto *low = find_task(*wf.report, "Low");
    const auto *high = find_task(*wf.report, "High");
    const auto *dsp = find_task(*wf.report, "DspTask");
    ASSERT_NE(low, nullptr);
    ASSERT_NE(high, nullptr);
    ASSERT_NE(dsp, nullptr);

    // High uses time_by_core[0] = [2,2] (wins over time_by_core_type["big"]=[9,9]).
    EXPECT_EQ(high->wcet, 2);
    EXPECT_EQ(high->wcrt.value, 2);
    // Low runs 2 ticks, preempted by High (2 ticks), incurs core 0 preemption_cost=1 recovery, finishes 2 more => 7!
    EXPECT_EQ(low->wcet, 4);
    EXPECT_EQ(low->wcrt.value, 7);
    // DspTask auto-assigned core 1 via allowed_core_types=["dsp"], uses dsp profile [1,1].
    EXPECT_EQ(dsp->core, 1);
    EXPECT_EQ(dsp->wcet, 1);
    EXPECT_EQ(dsp->wcrt.value, 1);
}

TEST(HeterogeneousTest, AllocationUsesHeterogeneousCoreProfilesAndAllowedCoreTypes)
{
    // Unrelated-machine heterogeneous allocation:
    //   Task A: fast on big (2), slow on little (8), P=10, D=5
    //   Task B: slow on big (8), fast on little (2), P=10, D=5
    // Only (A -> 0 [big], B -> 1 [little]) is feasible (WCRT = 2)!
    const std::string json_text = R"({
      "graph": { "name": "HeteroAlloc" },
      "configuration": {
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "big", "speed": 1.0 },
          { "id": 1, "type": "little", "speed": 1.0 }
        ],
        "start": ["A", "B"],
        "periodic": [
          { "task": "A", "period": 10 },
          { "task": "B", "period": 10 }
        ]
      },
      "nodes": [
        {
          "id": "A",
          "type": "task",
          "allowed_core_types": ["big", "little"],
          "priority": 10,
          "deadline": 5,
          "time_by_core_type": { "big": [[2, 2]], "little": [[8, 8]] }
        },
        {
          "id": "B",
          "type": "task",
          "allowed_core_types": ["big", "little"],
          "priority": 10,
          "deadline": 5,
          "time_by_core_type": { "big": [[8, 8]], "little": [[2, 2]] }
        }
      ]
    })";

    auto loaded = io::read_tdg_json_string(json_text, "hetero_alloc.json");
    ASSERT_TRUE(loaded.ok()) << loaded.error();

    verify::AllocationOptions aopts;
    aopts.objective = verify::AllocationObjective::MaxWcrt;
    const verify::AllocationReport rep = verify::search_allocations(loaded.value(), aopts);
    ASSERT_TRUE(rep.best.has_value());
    EXPECT_EQ(rep.feasible_count, 1u);
    EXPECT_EQ(rep.best->max_wcrt, 2);

    std::unordered_map<std::string, int> assigned;
    for (const auto &[name, core] : rep.best->assignment)
    {
        assigned[name] = core;
    }
    EXPECT_EQ(assigned["A"], 0);
    EXPECT_EQ(assigned["B"], 1);
}

TEST(HeterogeneousTest, PerCoreCapacityAllowsClusterParallelismAlongsideUnitEdfCore)
{
    // Core 0: cluster capacity=2, policy="fixed" -> T0 & T1 execute simultaneously (both WCRT=3).
    // Core 1: capacity=1, policy="edf" -> E0 & E1 scheduled by EDF cleanly.
    const std::string json_text = R"({
      "graph": { "name": "PerCoreCap" },
      "configuration": {
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "cluster", "capacity": 2, "policy": "fixed" },
          { "id": 1, "type": "rt", "capacity": 1, "policy": "edf" }
        ],
        "start": ["T0", "T1", "E0", "E1"]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[3, 3]] },
        { "id": "T1", "type": "task", "core": 0, "priority": 5, "time": [[3, 3]] },
        { "id": "E0", "type": "task", "core": 1, "deadline": 4, "time": [[2, 2]] },
        { "id": "E1", "type": "task", "core": 1, "deadline": 10, "time": [[3, 3]] }
      ]
    })";

    const auto wf = run_json(json_text);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    EXPECT_EQ(find_task(*wf.report, "T0")->wcrt.value, 3);
    EXPECT_EQ(find_task(*wf.report, "T1")->wcrt.value, 3);
    EXPECT_EQ(find_task(*wf.report, "E0")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf.report, "E1")->wcrt.value, 5);
}

// ============================================================================
// 3. Interrupts (ISRs): Preemption, EDF/FIFO Integration, Masking, Nesting
// ============================================================================

TEST(InterruptsTest, IsrStrictlyPreemptsFixedEdfAndNonPreemptiveFifoTasks)
{
    // A) Fixed core: Task has priority 100, ISR has irq_priority 1 (numerically smaller!),
    //    yet ISR MUST preempt Task at offset=2 and Task resumes to finish at 5 + 2 = 7.
    const std::string fixed_json = R"({
      "graph": { "name": "FixedWithIsr" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fixed",
        "start": ["TaskA"]
      },
      "nodes": [
        { "id": "TaskA", "type": "task", "core": 0, "priority": 100, "time": [[5, 5]], "deadline": 8 }
      ],
      "interrupts": [
        { "id": "IRQ_Timer", "core": 0, "irq_priority": 1, "period": 20, "offset": 2, "time": [[2, 2]], "deadline": 3 }
      ]
    })";
    const auto wf_fix = run_json(fixed_json);
    ASSERT_TRUE(wf_fix.report.has_value());
    EXPECT_TRUE(wf_fix.report->schedulable);
    const auto *ta = find_task(*wf_fix.report, "TaskA");
    const auto *irq = find_task(*wf_fix.report, "IRQ_Timer");
    ASSERT_NE(ta, nullptr);
    ASSERT_NE(irq, nullptr);
    EXPECT_TRUE(irq->is_isr);
    EXPECT_EQ(irq->wcrt.value, 2);
    EXPECT_EQ(ta->wcrt.value, 7);

    // B) EDF core + ISR: ISR preempts EDF tasks without breaking EDF release clocks or Path-LP!
    const std::string edf_json = R"({
      "graph": { "name": "EdfWithIsr" },
      "configuration": {
        "num_cpus": 1,
        "policy": "edf",
        "start": ["E_short", "E_long"]
      },
      "nodes": [
        { "id": "E_short", "type": "task", "core": 0, "deadline": 6, "time": [[2, 2]] },
        { "id": "E_long", "type": "task", "core": 0, "deadline": 12, "time": [[3, 3]] }
      ],
      "interrupts": [
        { "id": "IRQ_Edf", "core": 0, "irq_priority": 5, "period": 20, "offset": 1, "time": [[2, 2]], "deadline": 3 }
      ]
    })";
    const auto wf_edf = run_json(edf_json);
    ASSERT_TRUE(wf_edf.report.has_value());
    EXPECT_TRUE(wf_edf.report->schedulable);
    EXPECT_EQ(find_task(*wf_edf.report, "IRQ_Edf")->wcrt.value, 2);
    // E_short runs [0,1], interrupted by IRQ_Edf [1,3], resumes [3,4] => WCRT=4.
    // E_long runs [4,7] => WCRT=7.
    EXPECT_EQ(find_task(*wf_edf.report, "E_short")->wcrt.value, 4);
    EXPECT_EQ(find_task(*wf_edf.report, "E_long")->wcrt.value, 7);

    // C) Non-preemptive FIFO task interrupted by ISR MUST freeze clock at 3 and resume (WCRT=7, NOT 10)!
    const std::string fifo_json = R"({
      "graph": { "name": "FifoWithIsr" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fifo",
        "start": ["FifoTask"]
      },
      "nodes": [
        { "id": "FifoTask", "type": "task", "core": 0, "time": [[5, 5]], "deadline": 8 }
      ],
      "interrupts": [
        { "id": "IRQ_Fifo", "core": 0, "irq_priority": 10, "period": 20, "offset": 3, "time": [[2, 2]], "deadline": 3 }
      ]
    })";
    const auto wf_fifo = run_json(fifo_json);
    ASSERT_TRUE(wf_fifo.report.has_value());
    EXPECT_TRUE(wf_fifo.report->schedulable);
    EXPECT_EQ(find_task(*wf_fifo.report, "IRQ_Fifo")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_fifo.report, "FifoTask")->wcrt.value, 7);
}

TEST(InterruptsTest, DisableIrqSegmentAndSpinlockMaskMaskableIsrButNotNmi)
{
    const auto make_json = [](bool maskable) {
        return std::string(R"({
          "graph": { "name": "IrqMasking" },
          "configuration": {
            "num_cpus": 1,
            "policy": "fixed",
            "start": ["CritTask"]
          },
          "nodes": [
            {
              "id": "CritTask",
              "type": "task",
              "core": 0,
              "priority": 10,
              "time": [ { "min": 4, "max": 4, "disable_irq": true } ]
            }
          ],
          "interrupts": [
            {
              "id": "IRQ_Ext",
              "core": 0,
              "irq_priority": 5,
              "maskable": )") +
               (maskable ? "true" : "false") + R"(,
              "period": 20,
              "offset": 1,
              "time": [[2, 2]]
            }
          ]
        })";
    };

    // Maskable ISR arrives at t=1 while CritTask is in disable_irq [0,4]:
    // ISR is deferred until t=4, runs [4,6] => ISR WCRT = 6 - 1 = 5, CritTask WCRT = 4.
    const auto wf_mask = run_json(make_json(true));
    ASSERT_TRUE(wf_mask.report.has_value());
    EXPECT_EQ(find_task(*wf_mask.report, "CritTask")->wcrt.value, 4);
    EXPECT_EQ(find_task(*wf_mask.report, "IRQ_Ext")->wcrt.value, 5);

    // Non-maskable NMI arrives at t=1: preempts CritTask immediately!
    // NMI runs [1,3] => WCRT = 2; CritTask resumes [3,6] => WCRT = 6.
    const auto wf_nmi = run_json(make_json(false));
    ASSERT_TRUE(wf_nmi.report.has_value());
    EXPECT_EQ(find_task(*wf_nmi.report, "IRQ_Ext")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_nmi.report, "CritTask")->wcrt.value, 6);

    // spin_lock_irqsave (ResourceSpec disable_irq=true): masks maskable ISR during CS!
    const std::string spin_irq_json = R"({
      "graph": { "name": "SpinIrqSave" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fixed",
        "resources": [ { "id": "spin_hw", "kind": "spin", "disable_irq": true } ],
        "start": ["Holder"]
      },
      "nodes": [
        {
          "id": "Holder",
          "type": "task",
          "core": 0,
          "priority": 10,
          "locks": ["spin_hw"],
          "time": [[1, 1], [4, 4], [1, 1]]
        }
      ],
      "interrupts": [
        { "id": "IRQ_Masked", "core": 0, "irq_priority": 10, "maskable": true, "period": 30, "offset": 2, "time": [[2, 2]] }
      ]
    })";
    // Holder runs pre [0,1], acquires spin_hw at t=1, holds CS [1,5] with IRQ disabled.
    // IRQ_Masked arrives at t=2, masked until t=5, runs [5,7] (WCRT=5), then Holder post [7,8] (WCRT=8).
    const auto wf_spin = run_json(spin_irq_json);
    ASSERT_TRUE(wf_spin.report.has_value());
    EXPECT_EQ(find_task(*wf_spin.report, "IRQ_Masked")->wcrt.value, 5);
    EXPECT_EQ(find_task(*wf_spin.report, "Holder")->wcrt.value, 8);
}

TEST(InterruptsTest, NestedVsNonNestedIsrPreemption)
{
    const auto make_json = [](bool nested) {
        return std::string(R"({
          "graph": { "name": "IsrNesting" },
          "configuration": {
            "num_cpus": 1,
            "policy": "fixed"
          },
          "nodes": [],
          "interrupts": [
            {
              "id": "IRQ_Low",
              "core": 0,
              "irq_priority": 5,
              "maskable": true,
              "nested": )") +
               (nested ? "true" : "false") + R"(,
              "start": true,
              "time": [[4, 4]]
            },
            {
              "id": "IRQ_High",
              "core": 0,
              "irq_priority": 20,
              "maskable": true,
              "nested": false,
              "period": 20,
              "offset": 1,
              "time": [[2, 2]]
            }
          ]
        })";
    };

    // Non-nested: IRQ_Low runs [0,4], IRQ_High waits [1,4] then runs [4,6] => High WCRT = 5, Low WCRT = 4.
    const auto wf_non = run_json(make_json(false));
    ASSERT_TRUE(wf_non.report.has_value());
    EXPECT_EQ(find_task(*wf_non.report, "IRQ_Low")->wcrt.value, 4);
    EXPECT_EQ(find_task(*wf_non.report, "IRQ_High")->wcrt.value, 5);

    // Nested: IRQ_High preempts IRQ_Low at t=1, runs [1,3] => High WCRT = 2; IRQ_Low resumes [3,6] => Low WCRT = 6.
    const auto wf_nest = run_json(make_json(true));
    ASSERT_TRUE(wf_nest.report.has_value());
    EXPECT_EQ(find_task(*wf_nest.report, "IRQ_High")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_nest.report, "IRQ_Low")->wcrt.value, 6);
}

TEST(InterruptsTest, IsrTriggersBottomHalfTaskAndDescribeMermaidAndValidation)
{
    const std::string json_text = R"({
      "graph": { "name": "TopBottomHalf" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "rt", "speed": 1.0 },
          { "id": 1, "type": "app", "speed": 2.0 }
        ],
        "start": ["BgTask"]
      },
      "nodes": [
        { "id": "BgTask", "type": "task", "core": 0, "priority": 5, "time": [[4, 4]] },
        { "id": "BottomHalf", "type": "task", "core": 1, "priority": 20, "time": [[6, 6]], "deadline": 10 }
      ],
      "interrupts": [
        {
          "id": "IRQ_Rx",
          "core": 0,
          "irq_priority": 10,
          "period": 20,
          "offset": 1,
          "time": [[2, 2]],
          "deadline": 4,
          "triggers": ["BottomHalf"]
        }
      ],
      "chains": [
        { "id": "irq_to_bh", "semantics": "precedence", "tasks": ["IRQ_Rx", "BottomHalf"], "deadline": 6 }
      ]
    })";

    auto loaded = io::read_tdg_json_string(json_text, "top_bottom.json");
    ASSERT_TRUE(loaded.ok()) << loaded.error();

    const std::string mmd = io::format_tdg_mermaid(loaded.value());
    EXPECT_NE(mmd.find("IRQ_Rx [ISR]"), std::string::npos);
    EXPECT_NE(mmd.find("Core 1 (app, 2x)"), std::string::npos);

    Diagnostics val_diag;
    const std::string desc = io::format_tdg_description(loaded.value(), val_diag, "fifo");
    EXPECT_NE(desc.find("isr (maskable, non-nested)"), std::string::npos);
    EXPECT_NE(desc.find("core 1(app, speed=2)"), std::string::npos);

    const auto wf = verify::run_analysis_workflow(loaded.value());
    ASSERT_TRUE(wf.ok()) << wf.error();
    ASSERT_TRUE(wf.value().report.has_value());
    const auto &rep = *wf.value().report;
    EXPECT_TRUE(rep.schedulable);
    // IRQ_Rx runs [1,3] (WCRT=2), triggers BottomHalf on core 1 (speed 2.0 => [6,6] scales to [3,3]),
    // BottomHalf runs [3,6] (WCRT=3), chain irq_to_bh = 2 + 3 = 5 <= deadline 6!
    EXPECT_EQ(find_task(rep, "IRQ_Rx")->wcrt.value, 2);
    EXPECT_EQ(find_task(rep, "BottomHalf")->wcrt.value, 3);
    EXPECT_EQ(find_task(rep, "BgTask")->wcrt.value, 6);
    const auto *ch = find_chain(rep, "irq_to_bh");
    ASSERT_NE(ch, nullptr);
    EXPECT_EQ(ch->wcrt.value, 5);
    EXPECT_EQ(ch->verdict, verify::DeadlineVerdict::Meets);

    // Validation must reject ISR acquiring blocking mutex and ISR with suspend segment.
    const std::string bad_isr_mutex = R"({
      "configuration": { "num_cpus": 1, "resources": [{ "id": "mutex_x", "kind": "mutex" }] },
      "nodes": [],
      "interrupts": [
        { "id": "IRQ_Bad", "core": 0, "irq_priority": 5, "locks": ["mutex_x"], "time": [[1,1],[1,1],[1,1]] }
      ]
    })";
    Diagnostics d_bad1;
    EXPECT_FALSE(io::read_tdg_json_string(bad_isr_mutex, "bad_isr.json", {}, &d_bad1).ok());
    EXPECT_TRUE(has_diag_code(d_bad1, "E-VAL-015"));

    const std::string bad_isr_susp = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [],
      "interrupts": [
        {
          "id": "IRQ_Susp",
          "core": 0,
          "irq_priority": 5,
          "segments": [
            { "kind": "compute", "time": [1, 1] },
            { "kind": "suspend", "time": [2, 2] }
          ]
        }
      ]
    })";
    Diagnostics d_bad2;
    EXPECT_FALSE(io::read_tdg_json_string(bad_isr_susp, "bad_isr_susp.json", {}, &d_bad2).ok());
    EXPECT_TRUE(has_diag_code(d_bad2, "E-VAL-015"));
}

// ============================================================================
// 4. Regression Tests from Full Adversarial Audit
// ============================================================================

TEST(DataflowTest, DataAgeOneShotChainWithPeriodicBackgroundIsFinite)
{
    // One-shot T0@0..2 writes register, one-shot T1@3..5 reads it, while unrelated periodic Bg loops forever.
    // The non-completing kPhaseWait branch after T1 finishes must NOT trigger a false infinite DataAge.
    const std::string json_text = R"({
      "graph": { "name": "OneShotDataAgeWithBg" },
      "configuration": {
        "num_cpus": 3,
        "policy": "fixed",
        "start": ["T0", "Bg"],
        "periodic": [
          { "task": "Bg", "period": 5 }
        ]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
        { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] },
        { "id": "Bg", "type": "task", "core": 2, "priority": 5, "time": [[1, 1]] }
      ],
      "edges": [
        { "source": "T0", "target": "T1", "kind": "precedence", "delay": [1, 1] },
        { "source": "T0", "target": "T1", "kind": "dataflow" }
      ],
      "chains": [
        { "id": "oneshot_age", "semantics": "data_age", "tasks": ["T0", "T1"], "deadline": 6 }
      ]
    })";

    const auto wf = run_json(json_text);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->schedulable);
    const auto *ch = find_chain(*wf.report, "oneshot_age");
    ASSERT_NE(ch, nullptr);
    EXPECT_TRUE(ch->observed);
    EXPECT_FALSE(ch->wcrt.infinite);
    EXPECT_FALSE(ch->non_completion_certified);
    EXPECT_EQ(ch->wcrt.value, 5);
    EXPECT_EQ(ch->verdict, verify::DeadlineVerdict::Meets);
}

TEST(DataflowTest, ReactionTimeSporadicFirstStageAndStartupOffsetGreaterThanPeriod)
{
    // A) Sporadic T0 (min_inter_arrival=10) -> periodic T1 (P=5): ReactionTime must be finite (starts in-flight).
    const std::string sporadic_json = R"({
      "graph": { "name": "SporadicReaction" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["T1"],
        "periodic": [ { "task": "T1", "period": 5 } ],
        "sporadic": [ { "task": "T0", "min_inter_arrival": 10 } ]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
        { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[1, 1]] }
      ],
      "edges": [
        { "source": "T0", "target": "T1", "kind": "dataflow" }
      ],
      "chains": [
        { "id": "sp_react", "semantics": "reaction_time", "tasks": ["T0", "T1"], "deadline": 12 }
      ]
    })";
    verify::AnalysisOptions sp_opts;
    sp_opts.extrapolation = true;
    const auto wf_sp = run_json(sporadic_json, sp_opts);
    ASSERT_TRUE(wf_sp.report.has_value());
    const auto *sp = find_chain(*wf_sp.report, "sp_react");
    ASSERT_NE(sp, nullptr);
    EXPECT_TRUE(sp->observed);
    EXPECT_FALSE(sp->wcrt.infinite);
    EXPECT_LE(sp->wcrt.value, 12);
    EXPECT_EQ(sp->verdict, verify::DeadlineVerdict::Meets);

    // B) Periodic T0 with offset=25 > period=10: startup reaction time must reflect the 25-tick initial wait!
    const std::string offset_json = R"({
      "graph": { "name": "LargeOffsetReaction" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["T1"],
        "periodic": [
          { "task": "T0", "period": 10, "offset": 25 },
          { "task": "T1", "period": 10 }
        ]
      },
      "nodes": [
        { "id": "T0", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
        { "id": "T1", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] }
      ],
      "edges": [
        { "source": "T0", "target": "T1", "kind": "dataflow" }
      ],
      "chains": [
        { "id": "off_react", "semantics": "reaction_time", "tasks": ["T0", "T1"] }
      ]
    })";
    const auto wf_off = run_json(offset_json);
    ASSERT_TRUE(wf_off.report.has_value());
    const auto *off = find_chain(*wf_off.report, "off_react");
    ASSERT_NE(off, nullptr);
    EXPECT_TRUE(off->observed);
    EXPECT_FALSE(off->wcrt.infinite);
    // Event at t=0 waits until T0@25..27 -> T1@30..32 => startup reaction time = 32!
    EXPECT_EQ(off->wcrt.value, 32);
}

TEST(DataflowTest, DelayedChannelInFlightTxOverflowAndConeScreenModes)
{
    // Channel buffer_size=1 with delay=[2,2]: P produces at t=1 (in _tx, commits at t=3 -> _buf),
    // then P produces again at t=4 (enters _tx while _buf still holds msg 1 because C waits until t=10).
    // Combined occupancy m[buf] + m[tx] = 2 > buffer_size = 1 => overflow!
    const std::string json_text = R"({
      "graph": { "name": "DelayedChannelTxOverflow" },
      "configuration": {
        "num_cpus": 2,
        "policy": "fixed",
        "start": ["P"],
        "periodic": [
          { "task": "P", "period": 3 },
          { "task": "C", "period": 12, "offset": 10 }
        ]
      },
      "nodes": [
        { "id": "P", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]] },
        { "id": "C", "type": "task", "core": 1, "priority": 10, "time": [[1, 1]] }
      ],
      "edges": [
        { "source": "P", "target": "C", "kind": "channel", "buffer_size": 1, "delay": [2, 2] }
      ]
    })";

    // Full mode
    Diagnostics d_full;
    const auto wf_full = run_json(json_text, {}, &d_full);
    ASSERT_TRUE(wf_full.report.has_value());
    ASSERT_EQ(wf_full.report->channels.size(), 1u);
    EXPECT_GE(wf_full.report->channels[0].max_occupancy, 2);
    EXPECT_TRUE(wf_full.report->channels[0].overflow);
    EXPECT_FALSE(wf_full.report->schedulable);
    EXPECT_TRUE(has_diag_code(d_full, "R-ANA-007"));

    // Cone mode
    verify::AnalysisOptions cone_opts;
    cone_opts.reduction = verify::WorkflowReduction::Cone;
    Diagnostics d_cone;
    const auto wf_cone = run_json(json_text, cone_opts, &d_cone);
    ASSERT_TRUE(wf_cone.report.has_value());
    ASSERT_EQ(wf_cone.report->channels.size(), 1u);
    EXPECT_TRUE(wf_cone.report->channels[0].overflow);
    EXPECT_FALSE(wf_cone.report->schedulable);
    EXPECT_TRUE(has_diag_code(d_cone, "R-ANA-007"));

    // Screen mode
    verify::AnalysisOptions screen_opts;
    screen_opts.reduction = verify::WorkflowReduction::Screen;
    Diagnostics d_screen;
    const auto wf_screen = run_json(json_text, screen_opts, &d_screen);
    ASSERT_TRUE(wf_screen.report.has_value());
    ASSERT_EQ(wf_screen.report->channels.size(), 1u);
    EXPECT_TRUE(wf_screen.report->channels[0].overflow);
    EXPECT_FALSE(wf_screen.report->schedulable);
    EXPECT_TRUE(has_diag_code(d_screen, "R-ANA-007"));
}

TEST(HeterogeneousTest, SegmentsByCoreTypeWcetExportAllowedIntersectionAndAliasConflicts)
{
    const std::string json_text = R"({
      "graph": { "name": "HeteroSegsAndIntersection" },
      "configuration": {
        "policy": "fixed",
        "cores": [
          { "id": 0, "type": "little", "speed": 1.0 },
          { "id": 1, "type": "big", "speed": 1.0 }
        ],
        "start": ["T_prof"]
      },
      "nodes": [
        {
          "id": "T_prof",
          "type": "task",
          "allowed_cores": [0, 1],
          "allowed_core_types": ["big"],
          "priority": 10,
          "segments_by_core_type": {
            "little": [ { "kind": "compute", "time": [6, 6] } ],
            "big": [
              { "kind": "compute", "time": [2, 2] },
              { "kind": "compute", "time": [1, 1] }
            ]
          }
        }
      ]
    })";

    auto loaded = io::read_tdg_json_string(json_text, "hetero_segs.json");
    ASSERT_TRUE(loaded.ok()) << loaded.error();
    const auto *task = loaded.value().find_task("T_prof");
    ASSERT_NE(task, nullptr);
    // Intersection of allowed_cores={0,1} and allowed_core_types={"big"}={1} must default core to 1!
    EXPECT_EQ(task->core, 1);

    const auto wcet_json = nlohmann::json::parse(io::format_wcet_json(loaded.value()));
    ASSERT_EQ(wcet_json["tasks"].size(), 1u);
    EXPECT_EQ(wcet_json["tasks"][0]["wcet"], 3);
    EXPECT_EQ(wcet_json["tasks"][0]["segments"], 2);

    // Alias conflicts and malformed keys must be rejected cleanly.
    const std::string bad_speed = R"({
      "configuration": { "cores": [{ "id": 0, "speed": 1.0, "speed_factor": 2.0 }] },
      "nodes": [{ "id": "A", "type": "task", "core": 0, "time": [[1,1]] }]
    })";
    EXPECT_FALSE(io::read_tdg_json_string(bad_speed, "bad_speed.json").ok());

    const std::string bad_irq_alias = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [],
      "interrupts": [{ "id": "I", "core": 0, "irq_priority": 5, "irq_level": 8, "time": [[1,1]] }]
    })";
    EXPECT_FALSE(io::read_tdg_json_string(bad_irq_alias, "bad_irq_alias.json").ok());

    const std::string bad_orphan_offset = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [{ "id": "A", "type": "task", "core": 0, "offset": 3, "time": [[1,1]] }]
    })";
    EXPECT_FALSE(io::read_tdg_json_string(bad_orphan_offset, "bad_orphan_offset.json").ok());

    const std::string bad_empty_kind = R"({
      "configuration": { "num_cpus": 1 },
      "nodes": [
        { "id": "A", "type": "task", "core": 0, "time": [[1,1]] },
        { "id": "B", "type": "task", "core": 0, "time": [[1,1]] }
      ],
      "edges": [{ "source": "A", "target": "B", "kind": "" }]
    })";
    Diagnostics d_empty_kind;
    EXPECT_FALSE(io::read_tdg_json_string(bad_empty_kind, "bad_empty_kind.json", {}, &d_empty_kind).ok());
    EXPECT_TRUE(has_diag_code(d_empty_kind, "E-VAL-034"));

    const std::string bad_core_key = R"({
      "configuration": { "num_cpus": 2, "core_policies": { "01": "rm" } },
      "nodes": [{ "id": "A", "type": "task", "core": 0, "time": [[1,1]] }]
    })";
    EXPECT_FALSE(io::read_tdg_json_string(bad_core_key, "bad_core_key.json").ok());
}

TEST(InterruptsTest, UniformMultiCoreEdfAndMultiTaskFifoWithIsr)
{
    // A) Uniform multi-core EDF (no core_policies override!) + ISR on core 0:
    //    must slice per-core EDF cleanly without crashing on core 1's in-flight task!
    const std::string mc_edf_json = R"({
      "graph": { "name": "UniformMultiCoreEdfIsr" },
      "configuration": {
        "num_cpus": 2,
        "policy": "edf",
        "start": ["E0", "E1"]
      },
      "nodes": [
        { "id": "E0", "type": "task", "core": 0, "deadline": 10, "time": [[4, 4]] },
        { "id": "E1", "type": "task", "core": 1, "deadline": 10, "time": [[5, 5]] }
      ],
      "interrupts": [
        { "id": "IRQ0", "core": 0, "irq_priority": 10, "period": 20, "offset": 2, "time": [[2, 2]], "deadline": 3 }
      ]
    })";
    const auto wf_edf = run_json(mc_edf_json);
    ASSERT_TRUE(wf_edf.report.has_value());
    EXPECT_TRUE(wf_edf.report->schedulable);
    EXPECT_EQ(find_task(*wf_edf.report, "IRQ0")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_edf.report, "E0")->wcrt.value, 6);
    EXPECT_EQ(find_task(*wf_edf.report, "E1")->wcrt.value, 5);

    // B) Multi-task FIFO on core 0 + ISR: F1 starts at t=0, F2 arrives at t=1 while F1 runs,
    //    IRQ preempts F1 at t=2..4; F1 MUST resume at t=4 (interrupted_running) and finish at t=6,
    //    then F2 runs [6,9] (WCRT=8).
    const std::string mt_fifo_json = R"({
      "graph": { "name": "MultiTaskFifoIsr" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fifo",
        "start": ["F1"],
        "periodic": [
          { "task": "F2", "period": 30, "offset": 1 }
        ]
      },
      "nodes": [
        { "id": "F1", "type": "task", "core": 0, "time": [[4, 4]], "deadline": 10 },
        { "id": "F2", "type": "task", "core": 0, "time": [[3, 3]], "deadline": 12 }
      ],
      "interrupts": [
        { "id": "IRQ_F", "core": 0, "irq_priority": 5, "period": 30, "offset": 2, "time": [[2, 2]], "deadline": 3 }
      ]
    })";
    const auto wf_fifo = run_json(mt_fifo_json);
    ASSERT_TRUE(wf_fifo.report.has_value());
    EXPECT_TRUE(wf_fifo.report->schedulable);
    EXPECT_EQ(find_task(*wf_fifo.report, "IRQ_F")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_fifo.report, "F1")->wcrt.value, 6);
    EXPECT_EQ(find_task(*wf_fifo.report, "F2")->wcrt.value, 8);
}

TEST(InterruptsTest, NmiPreemptingDisableIrqAndMultiSegmentNonNestedIsr)
{
    // A) CritTask runs disable_irq [4,4] from t=0; NMI arrives at t=1 ([2,2]); IRQ_Mask arrives at t=2 ([1,1]).
    //    CritTask runs [0,1], NMI preempts [1,3], CritTask resumes [3,6] (still masking IRQ_Mask!),
    //    then IRQ_Mask runs [6,7] (WCRT = 7 - 2 = 5).
    const std::string nmi_mask_json = R"({
      "graph": { "name": "NmiPreemptsDisableIrq" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fixed",
        "start": ["CritTask"]
      },
      "nodes": [
        {
          "id": "CritTask",
          "type": "task",
          "core": 0,
          "priority": 10,
          "time": [{ "min": 4, "max": 4, "disable_irq": true }]
        }
      ],
      "interrupts": [
        { "id": "NMI_Ev", "core": 0, "irq_priority": 1, "maskable": false, "period": 30, "offset": 1, "time": [[2, 2]] },
        { "id": "IRQ_Mask", "core": 0, "irq_priority": 50, "maskable": true, "period": 30, "offset": 2, "time": [[1, 1]] }
      ]
    })";
    const auto wf_nm = run_json(nmi_mask_json);
    ASSERT_TRUE(wf_nm.report.has_value());
    EXPECT_EQ(find_task(*wf_nm.report, "NMI_Ev")->wcrt.value, 2);
    EXPECT_EQ(find_task(*wf_nm.report, "CritTask")->wcrt.value, 6);
    EXPECT_EQ(find_task(*wf_nm.report, "IRQ_Mask")->wcrt.value, 5);

    // B) Multi-segment non-nested ISR_Low must NOT be preempted by higher-priority ISR_High at segment boundary!
    const std::string multi_seg_isr = R"({
      "graph": { "name": "MultiSegNonNestedIsr" },
      "configuration": {
        "num_cpus": 1,
        "policy": "fixed"
      },
      "nodes": [],
      "interrupts": [
        {
          "id": "ISR_Low",
          "core": 0,
          "irq_priority": 5,
          "maskable": true,
          "nested": false,
          "start": true,
          "segments": [
            { "kind": "compute", "time": [2, 2] },
            { "kind": "compute", "time": [2, 2] }
          ]
        },
        {
          "id": "ISR_High",
          "core": 0,
          "irq_priority": 30,
          "maskable": true,
          "nested": false,
          "period": 30,
          "offset": 2,
          "time": [[2, 2]]
        }
      ]
    })";
    const auto wf_ms = run_json(multi_seg_isr);
    ASSERT_TRUE(wf_ms.report.has_value());
    EXPECT_EQ(find_task(*wf_ms.report, "ISR_Low")->wcrt.value, 4);
    EXPECT_EQ(find_task(*wf_ms.report, "ISR_High")->wcrt.value, 4);
}

} // namespace
