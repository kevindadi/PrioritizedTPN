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
#include "verify/lp_solver.h"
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

TEST(TdgExtensions, ExplicitSegmentsSequentialAndRepeatedLocks)
{
    const std::string json_text = R"({
      "graph": { "name": "SeqLocks" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "resources": [
          { "id": "mutex_a", "kind": "mutex" },
          { "id": "mutex_b", "kind": "mutex" }
        ],
        "start": ["T1", "T2"]
      },
      "nodes": [
        {
          "id": "T1",
          "type": "task",
          "core": 0,
          "priority": 10,
          "segments": [
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "acquire", "lock": "mutex_a" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "mutex_a" },
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "acquire", "lock": "mutex_b" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "mutex_b" },
            { "kind": "acquire", "lock": "mutex_a" },
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "release", "lock": "mutex_a" }
          ]
        },
        {
          "id": "T2",
          "type": "task",
          "core": 1,
          "priority": 10,
          "segments": [
            { "kind": "acquire", "lock": "mutex_b" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "mutex_b" }
          ]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_TRUE(res.report->schedulable);
    EXPECT_TRUE(res.report->deadlock_states.empty());

    const auto *t1 = find_task(*res.report, "T1");
    const auto *t2 = find_task(*res.report, "T2");
    ASSERT_NE(t1, nullptr);
    ASSERT_NE(t2, nullptr);
    // T1 compute = 1+2+1+2+1 = 7; T2 holds mutex_b for [0,2], T1 requests mutex_b at t=4 (free!).
    EXPECT_EQ(t1->wcet, 7);
    EXPECT_EQ(t1->bcet, 7);
    EXPECT_EQ(t1->wcrt.value, 7);
    EXPECT_EQ(t1->bcrt.value, 7);
    EXPECT_EQ(t2->wcrt.value, 2);
}

TEST(TdgExtensions, HandOverHandNonLifoLockingReleasesFirstLockEarly)
{
    // T1: acq L1 -> compute(2) -> acq L2 -> compute(2) -> rel L1 -> compute(3) -> rel L2.
    // T2 on core 1: acq L1 -> compute(2) -> rel L1.
    // If L1 is truly released at t=4 (non-LIFO, before L2 at t=7), T2 finishes at t=6 (or t=2 if T2 wins L1 first).
    const std::string json_text = R"({
      "graph": { "name": "HandOverHand" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "resources": [
          { "id": "mutex_1", "kind": "mutex" },
          { "id": "mutex_2", "kind": "mutex" }
        ],
        "start": ["T1", "T2"]
      },
      "nodes": [
        {
          "id": "T1",
          "type": "task",
          "core": 0,
          "priority": 10,
          "segments": [
            { "kind": "acquire", "lock": "mutex_1" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "acquire", "lock": "mutex_2" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "mutex_1" },
            { "kind": "compute", "min": 3, "max": 3 },
            { "kind": "release", "lock": "mutex_2" }
          ]
        },
        {
          "id": "T2",
          "type": "task",
          "core": 1,
          "priority": 10,
          "segments": [
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "acquire", "lock": "mutex_1" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "mutex_1" }
          ]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_TRUE(res.report->schedulable);

    const auto *t1 = find_task(*res.report, "T1");
    const auto *t2 = find_task(*res.report, "T2");
    ASSERT_NE(t1, nullptr);
    ASSERT_NE(t2, nullptr);
    EXPECT_EQ(t1->wcrt.value, 7);
    // T2 requests mutex_1 at t=1, acquires when T1 releases mutex_1 at t=4 (not t=7!), finishes at t=6.
    EXPECT_EQ(t2->wcrt.value, 6);
    EXPECT_EQ(t2->bcrt.value, 6);
}

TEST(TdgExtensions, AcquireFirstTaskWorksUnderPip)
{
    // Core 0 under PIP:
    // L (prio 1) starts at t=0, immediately acquires mutex_m, runs 4, releases mutex_m.
    // H (prio 10) released at t=1, immediately acquires mutex_m, runs 1, releases mutex_m.
    // M (prio 5) released at t=1, runs 5 (no lock).
    // With PIP, H boosts L above M so L finishes at t=4, H finishes at t=5 (WCRT=4), M runs 5..10.
    // Without PIP, M would preempt L and push H's WCRT to 9!
    const std::string json_text = R"({
      "graph": { "name": "AcquireFirstPip" },
      "configuration": {
        "num_cpus": 1,
        "cores_per_cpu": 1,
        "policy": "pip",
        "resources": [{ "id": "mutex_m", "kind": "mutex" }],
        "start": ["L"],
        "periodic": [
          { "task": "H", "period": 30, "offset": 1 },
          { "task": "M", "period": 30, "offset": 1 }
        ]
      },
      "nodes": [
        {
          "id": "L",
          "type": "task",
          "core": 0,
          "priority": 1,
          "segments": [
            { "kind": "acquire", "lock": "mutex_m" },
            { "kind": "compute", "min": 4, "max": 4 },
            { "kind": "release", "lock": "mutex_m" }
          ]
        },
        {
          "id": "M",
          "type": "task",
          "core": 0,
          "priority": 5,
          "segments": [{ "kind": "compute", "min": 5, "max": 5 }]
        },
        {
          "id": "H",
          "type": "task",
          "core": 0,
          "priority": 10,
          "segments": [
            { "kind": "acquire", "lock": "mutex_m" },
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "release", "lock": "mutex_m" }
          ]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto *h = find_task(*res.report, "H");
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(h->wcrt.value, 4);
}

TEST(TdgExtensions, SelfSuspensionFreesCoreForLowerPriorityAndExcludesCpuUtilization)
{
    // Core 0: H (prio 10) compute[2,2] -> suspend[5,5] -> compute[2,2] (period 20).
    //         L (prio 1)  compute[4,4] (start at t=0).
    // H executes 0..2, self-suspends 2..7 (core 0 is FREE!), L runs 2..6 (finishes at t=6!), H resumes 7..9.
    const std::string json_text = R"({
      "graph": { "name": "SelfSuspend" },
      "configuration": {
        "num_cpus": 1,
        "cores_per_cpu": 1,
        "policy": "fixed_prior_with_resume",
        "start": ["H", "L"],
        "periodic": [{ "task": "H", "period": 20 }]
      },
      "nodes": [
        {
          "id": "H",
          "type": "task",
          "core": 0,
          "priority": 10,
          "relative_deadline": 12,
          "segments": [
            { "kind": "compute", "time": [2, 2] },
            { "kind": "suspend", "time": [5, 5] },
            { "kind": "compute", "time": [2, 2] }
          ]
        },
        {
          "id": "L",
          "type": "task",
          "core": 0,
          "priority": 1,
          "relative_deadline": 8,
          "segments": [{ "kind": "compute", "min": 4, "max": 4 }]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_TRUE(res.report->schedulable);

    const auto *h = find_task(*res.report, "H");
    const auto *l = find_task(*res.report, "L");
    ASSERT_NE(h, nullptr);
    ASSERT_NE(l, nullptr);
    EXPECT_EQ(h->wcet, 4); // Only CPU compute segments count toward WCET / utilization!
    EXPECT_EQ(h->bcet, 4);
    EXPECT_EQ(h->wcrt.value, 9);
    EXPECT_EQ(h->bcrt.value, 9);
    EXPECT_EQ(l->wcrt.value, 6);
    EXPECT_EQ(l->bcrt.value, 6);
    ASSERT_TRUE(h->wcrt_decomposition.available);
    EXPECT_LT(h->wcrt_decomposition.identity_residual, 1e-6);
    EXPECT_NEAR(h->wcrt_decomposition.service_time, 4.0, 1e-6);
    EXPECT_NEAR(h->wcrt_decomposition.inter_segment_wait, 5.0, 1e-6);

    ASSERT_EQ(res.report->cores.size(), 1u);
    EXPECT_NEAR(res.report->cores[0].util_max, 4.0 / 20.0, 1e-9);
}

TEST(TdgExtensions, SelfSuspensionWorksUnderEdfAndLlf)
{
    for (const std::string &policy : {std::string("edf"), std::string("llf")})
    {
        const std::string json_text = R"({
          "graph": { "name": "SuspDyn" },
          "configuration": {
            "num_cpus": 1,
            "cores_per_cpu": 1,
            "policy": ")" + policy + R"(",
            "start": ["A", "B"]
          },
          "nodes": [
            {
              "id": "A",
              "type": "task",
              "core": 0,
              "relative_deadline": 10,
              "segments": [
                { "kind": "compute", "min": 2, "max": 2 },
                { "kind": "suspend", "min": 4, "max": 4 },
                { "kind": "compute", "min": 2, "max": 2 }
              ]
            },
            {
              "id": "B",
              "type": "task",
              "core": 0,
              "relative_deadline": 12,
              "segments": [{ "kind": "compute", "min": 3, "max": 3 }]
            }
          ],
          "edges": []
        })";

        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        const auto res = run_json(json_text, opts);
        ASSERT_TRUE(res.report.has_value()) << "policy=" << policy;
        EXPECT_TRUE(res.report->schedulable) << "policy=" << policy;
        const auto *a = find_task(*res.report, "A");
        const auto *b = find_task(*res.report, "B");
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        // Under both EDF (D_A=10 < D_B=12) and LLF (L_A=10-4=6 < L_B=12-3=9):
        // A runs 0..2, suspends 2..6 (B runs 2..5 and finishes at 5!), A resumes 6..8.
        EXPECT_EQ(a->wcrt.value, 8) << "policy=" << policy;
        EXPECT_EQ(b->wcrt.value, 5) << "policy=" << policy;
    }
}

TEST(TdgExtensions, ExplicitSegmentsValidationRejectsMalformed)
{
    const auto expect_invalid = [](const std::string &json_text, std::string_view expected_code) {
        Diagnostics diag;
        auto loaded = io::read_tdg_json_string(json_text, "bad.json", {}, &diag);
        EXPECT_FALSE(loaded.ok()) << json_text;
        EXPECT_TRUE(has_diag_code(diag, expected_code)) << "Expected " << expected_code;
    };

    // 1. Mixing segments with legacy time.
    expect_invalid(R"({
      "configuration": { "num_cpus": 1, "start": ["T"] },
      "nodes": [{
        "id": "T", "type": "task", "core": 0,
        "time": [[1, 1]],
        "segments": [{ "kind": "compute", "min": 1, "max": 1 }]
      }],
      "edges": []
    })",
                   "E-VAL-015");

    // 2. Unclosed held lock.
    expect_invalid(R"({
      "configuration": { "num_cpus": 1, "shared_locks": ["mutex_a"], "start": ["T"] },
      "nodes": [{
        "id": "T", "type": "task", "core": 0,
        "segments": [
          { "kind": "acquire", "lock": "mutex_a" },
          { "kind": "compute", "min": 1, "max": 1 }
        ]
      }],
      "edges": []
    })",
                   "E-VAL-015");

    // 3. Releasing unheld lock.
    expect_invalid(R"({
      "configuration": { "num_cpus": 1, "shared_locks": ["mutex_a"], "start": ["T"] },
      "nodes": [{
        "id": "T", "type": "task", "core": 0,
        "segments": [{ "kind": "release", "lock": "mutex_a" }]
      }],
      "edges": []
    })",
                   "E-VAL-015");

    // 4. Double-acquiring already held lock.
    expect_invalid(R"({
      "configuration": { "num_cpus": 1, "shared_locks": ["mutex_a"], "start": ["T"] },
      "nodes": [{
        "id": "T", "type": "task", "core": 0,
        "segments": [
          { "kind": "acquire", "lock": "mutex_a" },
          { "kind": "acquire", "lock": "mutex_a" },
          { "kind": "release", "lock": "mutex_a" }
        ]
      }],
      "edges": []
    })",
                   "E-VAL-015");

    // 5. Suspending while holding a spinlock.
    expect_invalid(R"({
      "configuration": { "num_cpus": 1, "resources": [{ "id": "spin_s", "kind": "spin" }], "start": ["T"] },
      "nodes": [{
        "id": "T", "type": "task", "core": 0,
        "segments": [
          { "kind": "acquire", "lock": "spin_s" },
          { "kind": "suspend", "min": 1, "max": 1 },
          { "kind": "release", "lock": "spin_s" }
        ]
      }],
      "edges": []
    })",
                   "E-VAL-015");

    // 6. Suspend under FIFO rejected cleanly as UnsupportedClassError (E-UNS-001).
    {
        const std::string fifo_susp = R"({
          "configuration": { "num_cpus": 1, "policy": "fifo", "start": ["T"] },
          "nodes": [{
            "id": "T", "type": "task", "core": 0,
            "segments": [
              { "kind": "compute", "min": 1, "max": 1 },
              { "kind": "suspend", "min": 2, "max": 2 },
              { "kind": "compute", "min": 1, "max": 1 }
            ]
          }],
          "edges": []
        })";
        auto loaded = io::read_tdg_json_string(fifo_susp, "fifo_susp.json");
        ASSERT_TRUE(loaded.ok()) << loaded.error();
        Diagnostics diag;
        auto wf = verify::run_analysis_workflow(loaded.value(), {}, &diag);
        EXPECT_FALSE(wf.ok());
        EXPECT_TRUE(has_diag_code(diag, "E-UNS-001"));
    }
}

TEST(TdgExtensions, CountingSemaphorePoolAllowsParallelAccessAndBlocksOverflow)
{
    // 3 cores, 3 tasks all need 1 permit from sem_dma (capacity=2) for 4 ticks.
    // 2 tasks run immediately (BCRT=4), 3rd waits for 1 permit to free (WCRT=8).
    const std::string json_text = R"({
      "graph": { "name": "SemPool" },
      "configuration": {
        "num_cpus": 3,
        "cores_per_cpu": 1,
        "policy": "pcp",
        "resources": [
          { "id": "sem_dma", "kind": "semaphore", "capacity": 2 }
        ],
        "start": ["T1", "T2", "T3"]
      },
      "nodes": [
        {
          "id": "T1", "type": "task", "core": 0, "priority": 10,
          "segments": [
            { "kind": "acquire", "lock": "sem_dma" },
            { "kind": "compute", "min": 4, "max": 4 },
            { "kind": "release", "lock": "sem_dma" }
          ]
        },
        {
          "id": "T2", "type": "task", "core": 1, "priority": 5,
          "segments": [
            { "kind": "acquire", "lock": "sem_dma" },
            { "kind": "compute", "min": 4, "max": 4 },
            { "kind": "release", "lock": "sem_dma" }
          ]
        },
        {
          "id": "T3", "type": "task", "core": 2, "priority": 1,
          "segments": [
            { "kind": "acquire", "lock": "sem_dma" },
            { "kind": "compute", "min": 4, "max": 4 },
            { "kind": "release", "lock": "sem_dma" }
          ]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_TRUE(res.report->schedulable);
    EXPECT_TRUE(res.report->deadlock_states.empty());

    for (const std::string &name : {std::string("T1"), std::string("T2"), std::string("T3")})
    {
        const auto *tm = find_task(*res.report, name);
        ASSERT_NE(tm, nullptr);
        EXPECT_EQ(tm->bcrt.value, 4) << name;
        EXPECT_EQ(tm->wcrt.value, 8) << name;
    }

    // Invalid mutex capacity > 1 or initial_tokens > capacity must fail validation.
    Diagnostics bad_diag;
    const auto bad_cap = io::read_tdg_json_string(R"({
      "configuration": {
        "num_cpus": 1,
        "resources": [{ "id": "mutex_bad", "kind": "mutex", "capacity": 2 }]
      },
      "nodes": [{ "id": "T", "type": "task", "core": 0, "time": [[1, 1]] }],
      "edges": []
    })",
                                                  "bad_cap.json", {}, &bad_diag);
    EXPECT_FALSE(bad_cap.ok());
    EXPECT_TRUE(has_diag_code(bad_diag, "E-VAL-014"));
}

TEST(TdgExtensions, PreemptionCostGlobalAndPerTaskOverride)
{
    // Core 0: global preemption_cost=2.
    // H (prio 10, offset 1, period 20, exec [2,2]) preempts L1 (prio 2, inherits global cost 2)
    // and L2 on Core 1? Put L2 on Core 1 with H2 (same offset=1) and task preemption_cost=0 to isolate both!
    const std::string json_text = R"({
      "graph": { "name": "CrpdModel" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed_prior_with_resume",
        "preemption_cost": 2,
        "start": ["L1", "L2"],
        "periodic": [
          { "task": "H1", "period": 20, "offset": 1 },
          { "task": "H2", "period": 20, "offset": 1 }
        ]
      },
      "nodes": [
        { "id": "H1", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
        { "id": "L1", "type": "task", "core": 0, "priority": 1,  "time": [[4, 4]] },
        { "id": "H2", "type": "task", "core": 1, "priority": 10, "time": [[2, 2]] },
        { "id": "L2", "type": "task", "core": 1, "priority": 1,  "time": [[4, 4]], "preemption_cost": 0 }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_EQ(res.report->recovery_cost, 2);

    const auto *l1 = find_task(*res.report, "L1");
    const auto *l2 = find_task(*res.report, "L2");
    ASSERT_NE(l1, nullptr);
    ASSERT_NE(l2, nullptr);
    // L1: 1 (pre) + 2 (H1) + 2 (CRPD) + 3 (post) = 8.
    EXPECT_EQ(l1->wcrt.value, 8);
    EXPECT_EQ(l1->wcrt_decomposition.recovery_cost_param, 2);
    // L2 overrides preemption_cost=0: 1 (pre) + 2 (H2) + 3 (post) = 6.
    EXPECT_EQ(l2->wcrt.value, 6);
    EXPECT_EQ(l2->wcrt_decomposition.recovery_cost_param, 0);
}

TEST(TdgExtensions, MaxResponseJitterConstraintAndDiagnostics)
{
    auto make_model = [](int max_jitter) {
        return std::string(R"({
          "graph": { "name": "JitterBound" },
          "configuration": {
            "num_cpus": 1,
            "cores_per_cpu": 1,
            "policy": "fixed_prior_with_resume",
            "start": ["L"],
            "periodic": [{ "task": "H", "period": 10, "offset": 1 }]
          },
          "nodes": [
            { "id": "H", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
            {
              "id": "L",
              "type": "task",
              "core": 0,
              "priority": 1,
              "relative_deadline": 10,
              "max_response_jitter": )") +
               std::to_string(max_jitter) + R"(,
              "time": [[1, 4]]
            }
          ],
          "edges": []
        })";
    };

    // BCRT(L)=1 (finishes at t=1 before or at H release), WCRT(L)=6 (exec 4 + preempted by H for 2). Jitter = 5.
    {
        Diagnostics diag;
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        const auto res = run_json(make_model(5), opts, &diag);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->bcrt.value, 1);
        EXPECT_EQ(l->wcrt.value, 6);
        EXPECT_EQ(l->jitter.value, 5);
        EXPECT_TRUE(l->has_max_response_jitter);
        EXPECT_EQ(l->jitter_verdict, verify::DeadlineVerdict::Meets);
        EXPECT_FALSE(l->jitter_violated);
        EXPECT_TRUE(res.report->schedulable);
        EXPECT_FALSE(has_diag_code(diag, "R-ANA-005"));
    }

    {
        Diagnostics diag;
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        const auto res = run_json(make_model(4), opts, &diag);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->jitter_verdict, verify::DeadlineVerdict::Misses);
        EXPECT_TRUE(l->jitter_violated);
        EXPECT_FALSE(res.report->schedulable);
        EXPECT_EQ(res.report->schedulability, verify::Schedulability::Unschedulable);
        EXPECT_TRUE(has_diag_code(diag, "R-ANA-005"));

        const auto metrics_json = nlohmann::json::parse(io::format_metrics_json(*res.report));
        bool found_l = false;
        for (const auto &tj : metrics_json["tasks"])
        {
            if (tj["name"] == "L")
            {
                found_l = true;
                EXPECT_EQ(tj["max_response_jitter"], 4);
                EXPECT_EQ(tj["jitter_verdict"], "misses");
                EXPECT_EQ(tj["jitter_violated"], true);
            }
        }
        EXPECT_TRUE(found_l);
    }
}

TEST(TdgExtensions, MaxSuspensionDeclaredInModelTriggersCheckAndDiagnostics)
{
    auto make_model = [](double max_susp) {
        return std::string(R"({
          "graph": { "name": "ModelMaxSusp" },
          "configuration": {
            "num_cpus": 1,
            "cores_per_cpu": 1,
            "policy": "fixed_prior_with_resume",
            "start": ["L"],
            "periodic": [
              { "task": "L", "period": 12, "offset": 0 },
              { "task": "H", "period": 12, "offset": 1 }
            ]
          },
          "nodes": [
            { "id": "H", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
            {
              "id": "L",
              "type": "task",
              "core": 0,
              "priority": 1,
              "deadline": 10,
              "max_suspension": )") +
               std::to_string(max_susp) + R"(,
              "time": [[4, 4]]
            }
          ],
          "edges": []
        })";
    };

    // Note: opts.check_max_suspension is left FALSE — the TDG task's max_suspension triggers it automatically!
    {
        Diagnostics diag;
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        const auto res = run_json(make_model(1.0), opts, &diag);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->suspension.evaluated);
        EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Violated);
        EXPECT_FALSE(res.report->schedulable);
        EXPECT_TRUE(has_diag_code(diag, "R-ANA-006"));
    }

    {
        Diagnostics diag;
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        const auto res = run_json(make_model(2.0), opts, &diag);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        ASSERT_TRUE(l->suspension.evaluated);
        EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Safe);
        EXPECT_TRUE(res.report->schedulable);
        EXPECT_FALSE(has_diag_code(diag, "R-ANA-006"));
    }
}

TEST(TdgExtensions, ConfigTimeUnitTieModeOverrunAndRelativeDeadline)
{
    // Equal-priority tasks A & B on core 0 with configuration.tie_mode="arbitrary":
    // both A and B can run second, so both see WCRT = 6, BCRT = 3 (vs FIFO where tie breaks deterministically).
    const std::string json_text = R"({
      "graph": { "name": "MetaTieOverrun" },
      "configuration": {
        "num_cpus": 1,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "tie_mode": "arbitrary",
        "time_unit": "us",
        "overrun_policy": "drop",
        "start": ["A", "B"]
      },
      "nodes": [
        { "id": "A", "type": "task", "core": 0, "priority": 5, "relative_deadline": 10, "time": [[3, 3]] },
        { "id": "B", "type": "task", "core": 0, "priority": 5, "relative_deadline": 10, "time": [[3, 3]] }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_EQ(res.report->time_unit, "us");
    EXPECT_EQ(res.system.net.tie_mode(), petri::TieMode::Arbitrary);

    const auto *a = find_task(*res.report, "A");
    const auto *b = find_task(*res.report, "B");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->wcrt.value, 6);
    EXPECT_EQ(b->wcrt.value, 6);

    const auto metrics_json = nlohmann::json::parse(io::format_metrics_json(*res.report));
    EXPECT_EQ(metrics_json["time_unit"], "us");

    // overrun_policy="queue" with queue_depth=3 lowers to capacity-3 task places.
    const std::string queue_json = R"({
      "configuration": {
        "num_cpus": 1,
        "overrun_policy": "queue",
        "queue_depth": 3,
        "start": ["T"]
      },
      "nodes": [{ "id": "T", "type": "task", "core": 0, "time": [[2, 2]] }],
      "edges": []
    })";
    auto loaded_q = io::read_tdg_json_string(queue_json, "queue.json");
    ASSERT_TRUE(loaded_q.ok()) << loaded_q.error();
    auto lowered_q = lower::lower_tdg(loaded_q.value());
    ASSERT_EQ(lowered_q.trace.tasks.size(), 1u);
    EXPECT_EQ(lowered_q.net.place(lowered_q.trace.tasks[0].entry_place).capacity, 3);

    // overrun_policy="abort" is rejected cleanly at lowering with E-UNS-001.
    const std::string abort_json = R"({
      "configuration": {
        "num_cpus": 1,
        "overrun_policy": "abort",
        "start": ["T"]
      },
      "nodes": [{ "id": "T", "type": "task", "core": 0, "time": [[2, 2]] }],
      "edges": []
    })";
    auto loaded_a = io::read_tdg_json_string(abort_json, "abort.json");
    ASSERT_TRUE(loaded_a.ok()) << loaded_a.error();
    Diagnostics abort_diag;
    auto wf_a = verify::run_analysis_workflow(loaded_a.value(), {}, &abort_diag);
    EXPECT_FALSE(wf_a.ok());
    EXPECT_TRUE(has_diag_code(abort_diag, "E-UNS-001"));

    // Invalid time_unit fails validation with E-VAL-034.
    Diagnostics unit_diag;
    auto bad_unit = io::read_tdg_json_string(R"({
      "configuration": { "num_cpus": 1, "time_unit": "fortnights" },
      "nodes": [{ "id": "T", "type": "task", "core": 0, "time": [[1, 1]] }],
      "edges": []
    })",
                                             "unit.json", {}, &unit_diag);
    EXPECT_FALSE(bad_unit.ok());
    EXPECT_TRUE(has_diag_code(unit_diag, "E-VAL-034"));
}

TEST(TdgExtensions, WritersAndAllocationHandleNewTdgFeatures)
{
    const std::string json_text = R"({
      "graph": { "name": "WritersAlloc" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "time_unit": "ms",
        "preemption_cost": 1,
        "tie_mode": "fifo",
        "overrun_policy": "drop",
        "resources": [{ "id": "sem_io", "kind": "semaphore", "capacity": 2 }],
        "start": ["T1"]
      },
      "nodes": [
        {
          "id": "T1",
          "type": "task",
          "core": 0,
          "allowed_cores": [0, 1],
          "priority": 5,
          "relative_deadline": 15,
          "max_response_jitter": 3,
          "max_suspension": 4,
          "segments": [
            { "kind": "compute", "min": 2, "max": 3 },
            { "kind": "acquire", "lock": "sem_io" },
            { "kind": "suspend", "min": 2, "max": 2 },
            { "kind": "release", "lock": "sem_io" },
            { "kind": "compute", "min": 1, "max": 2 }
          ]
        }
      ],
      "edges": []
    })";

    Diagnostics val;
    auto loaded = io::read_tdg_json_string(json_text, "writers.json", {}, &val);
    ASSERT_TRUE(loaded.ok()) << loaded.error();
    const tdg::Graph &g = loaded.value();

    const std::string desc = io::format_tdg_description(g, val, "fifo");
    EXPECT_NE(desc.find("time_unit ms"), std::string::npos);
    EXPECT_NE(desc.find("preemption_cost 1"), std::string::npos);
    EXPECT_NE(desc.find("max_response_jitter 3"), std::string::npos);
    EXPECT_NE(desc.find("max_suspension 4"), std::string::npos);
    EXPECT_NE(desc.find("suspend [2, 2]"), std::string::npos);
    EXPECT_NE(desc.find("semaphore, capacity=2"), std::string::npos);

    const std::string mmd = io::format_tdg_mermaid(g);
    EXPECT_NE(mmd.find("susp=[2, 2]"), std::string::npos);
    EXPECT_NE(mmd.find("[Sem]sem_io"), std::string::npos);

    const auto wcet_json = nlohmann::json::parse(io::format_wcet_json(g));
    EXPECT_EQ(wcet_json["time_unit"], "ms");
    ASSERT_EQ(wcet_json["tasks"].size(), 1u);
    EXPECT_EQ(wcet_json["tasks"][0]["wcet"], 5);
    EXPECT_EQ(wcet_json["tasks"][0]["interval"][0], 3);
    EXPECT_EQ(wcet_json["tasks"][0]["interval"][1], 5);

    verify::AllocationOptions aopts;
    aopts.max_candidates = 8;
    const auto alloc = verify::search_allocations(g, aopts);
    EXPECT_GE(alloc.feasible_count, 1u);
}

TEST(TdgExtensions, SelfSuspensionUnderHeterogeneousEdfWhenCompetitorHasTighterDeadline)
{
    // Core 0 (EDF): A has D=20 (compute 2 -> suspend 5 -> compute 2), starts at t=0.
    // B has D=6 (compute 2), periodic with offset=3 (arrives while A is suspended at t=3..7!).
    // Core 1 (fixed): C runs [1,1] so CompositeCoreSchedulerRule is active (core-filtered branches).
    // B has strictly tighter deadline than A while A is self-suspended; Path-LP & Composite rule must succeed!
    const std::string json_text = R"({
      "graph": { "name": "HeteroEdfSusp" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "core_policies": { "0": "edf", "1": "fixed" },
        "start": ["A", "C"],
        "periodic": [{ "task": "B", "period": 20, "offset": 3 }]
      },
      "nodes": [
        {
          "id": "A", "type": "task", "core": 0, "relative_deadline": 20,
          "segments": [
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "suspend", "min": 5, "max": 5 },
            { "kind": "compute", "min": 2, "max": 2 }
          ]
        },
        {
          "id": "B", "type": "task", "core": 0, "relative_deadline": 6,
          "segments": [{ "kind": "compute", "min": 2, "max": 2 }]
        },
        {
          "id": "C", "type": "task", "core": 1, "priority": 5, "time": [[1, 1]]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    EXPECT_TRUE(res.report->schedulable);
    const auto *a = find_task(*res.report, "A");
    const auto *b = find_task(*res.report, "B");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->wcrt.value, 9);
    EXPECT_EQ(b->wcrt.value, 2);
}

TEST(TdgExtensions, PipSelfSuspendingHolderDoesNotFreezeControlCore)
{
    // Core 0 (PIP): L (prio 1) acquires mutex_m, suspends [4,4], computes [1,1], releases mutex_m.
    // H (prio 10) released at t=1 requests mutex_m (boosts L to prio 10 while L is suspended).
    // Core 1: P (prio 5) released periodically at offset=2 (control transition on core -1).
    // Elevating L's priority MUST NOT raise L_susp's priority above P_offset_fire on kControlCore!
    const std::string json_text = R"({
      "graph": { "name": "PipSuspControl" },
      "configuration": {
        "num_cpus": 2,
        "cores_per_cpu": 1,
        "policy": "pip",
        "resources": [{ "id": "mutex_m", "kind": "mutex" }],
        "start": ["L"],
        "periodic": [
          { "task": "H", "period": 30, "offset": 1 },
          { "task": "P", "period": 30, "offset": 2 }
        ]
      },
      "nodes": [
        {
          "id": "L", "type": "task", "core": 0, "priority": 1,
          "segments": [
            { "kind": "acquire", "lock": "mutex_m" },
            { "kind": "suspend", "min": 4, "max": 4 },
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "release", "lock": "mutex_m" }
          ]
        },
        {
          "id": "H", "type": "task", "core": 0, "priority": 10,
          "segments": [
            { "kind": "acquire", "lock": "mutex_m" },
            { "kind": "compute", "min": 1, "max": 1 },
            { "kind": "release", "lock": "mutex_m" }
          ]
        },
        { "id": "P", "type": "task", "core": 1, "priority": 5, "time": [[1, 1]] }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto *p = find_task(*res.report, "P");
    ASSERT_NE(p, nullptr);
    EXPECT_TRUE(p->observed);
    EXPECT_EQ(p->wcrt.value, 1);
}

TEST(TdgExtensions, AcquireFirstSpinlockDoesNotPreemptRunningHigherPriorityTask)
{
    // Core 0: H (prio 10) runs [4,4] from t=0. L (prio 1) arrives at t=0 with acquire-first spin_s.
    // L must wait at entry until H finishes at t=4, so H gets WCRT=4 and L gets WCRT=6.
    const std::string json_text = R"({
      "graph": { "name": "AcqFirstSpin" },
      "configuration": {
        "num_cpus": 1,
        "cores_per_cpu": 1,
        "policy": "fixed",
        "resources": [{ "id": "spin_s", "kind": "spin" }],
        "start": ["H", "L"]
      },
      "nodes": [
        { "id": "H", "type": "task", "core": 0, "priority": 10, "time": [[4, 4]] },
        {
          "id": "L", "type": "task", "core": 0, "priority": 1,
          "segments": [
            { "kind": "acquire", "lock": "spin_s" },
            { "kind": "compute", "min": 2, "max": 2 },
            { "kind": "release", "lock": "spin_s" }
          ]
        }
      ],
      "edges": []
    })";

    verify::AnalysisOptions opts;
    opts.compute_metrics = true;
    const auto res = run_json(json_text, opts);
    ASSERT_TRUE(res.report.has_value());
    const auto *h = find_task(*res.report, "H");
    const auto *l = find_task(*res.report, "L");
    ASSERT_NE(h, nullptr);
    ASSERT_NE(l, nullptr);
    EXPECT_EQ(h->wcrt.value, 4);
    EXPECT_EQ(l->wcrt.value, 6);
}

TEST(TdgExtensions, ReviewRegressionsPolicyOverrideMinMaxAndCliThresholdIsolation)
{
    // 1. Policy override in TdgReadOptions must clear configuration.core_policies.
    {
        io::TdgReadOptions ropts;
        ropts.policy_override = tdg::SchedulePolicy::Fixed;
        auto loaded = io::read_tdg_json_string(R"({
          "configuration": {
            "num_cpus": 2,
            "policy": "edf",
            "core_policies": { "0": "rm", "1": "edf" },
            "start": ["T1"]
          },
          "nodes": [{ "id": "T1", "type": "task", "core": 0, "time": [[1, 1]] }],
          "edges": []
        })",
                                               "ov.json", ropts);
        ASSERT_TRUE(loaded.ok()) << loaded.error();
        EXPECT_TRUE(loaded.value().core_policies.empty());
        EXPECT_EQ(loaded.value().policy_for_core(0), tdg::SchedulePolicy::Fixed);
        EXPECT_EQ(loaded.value().policy_for_core(1), tdg::SchedulePolicy::Fixed);
    }

    // 2. solve_linear_program_min_max must still solve finite max when min is unbounded.
    {
        verify::LinearProgram lp;
        lp.num_vars = 1;
        lp.obj = {1.0};
        lp.col_lower = {-std::numeric_limits<double>::infinity()};
        lp.col_upper = {5.0};
        const auto [min_sol, max_sol] = verify::solve_linear_program_min_max(lp);
        EXPECT_TRUE(min_sol.unbounded);
        EXPECT_TRUE(max_sol.optimal);
        EXPECT_NEAR(max_sol.objective, 5.0, 1e-6);
    }

    // 3. CLI --max-suspension-task / --max-suspension-threshold for another task must not relax
    //    task L's model-declared max_suspension bound.
    {
        const std::string json_text = R"({
          "graph": { "name": "SuspIsolation" },
          "configuration": {
            "num_cpus": 1,
            "cores_per_cpu": 1,
            "policy": "fixed_prior_with_resume",
            "start": ["L"],
            "periodic": [
              { "task": "L", "period": 12, "offset": 0 },
              { "task": "H", "period": 12, "offset": 1 }
            ]
          },
          "nodes": [
            { "id": "H", "type": "task", "core": 0, "priority": 10, "time": [[2, 2]] },
            { "id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 10, "max_suspension": 1.0, "time": [[4, 4]] }
          ],
          "edges": []
        })";
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        opts.check_max_suspension = true;
        opts.max_suspension_task = "H";
        opts.max_suspension_threshold = 100.0;
        const auto res = run_json(json_text, opts);
        ASSERT_TRUE(res.report.has_value());
        const auto *l = find_task(*res.report, "L");
        ASSERT_NE(l, nullptr);
        EXPECT_EQ(l->suspension.verdict, verify::SuspensionVerdict::Violated);
        EXPECT_FALSE(res.report->schedulable);
    }

    // 4. Screen reduction must refine deadline-less starved tasks and report Unschedulable.
    {
        const std::string json_text = R"({
          "graph": { "name": "ScreenStarve" },
          "configuration": {
            "num_cpus": 1,
            "cores_per_cpu": 1,
            "policy": "fixed_prior_with_resume",
            "start": ["H", "L"],
            "periodic": [{ "task": "H", "period": 4 }]
          },
          "nodes": [
            { "id": "H", "type": "task", "core": 0, "priority": 10, "time": [[4, 4]] },
            { "id": "L", "type": "task", "core": 0, "priority": 1,  "time": [[2, 2]] }
          ],
          "edges": []
        })";
        verify::AnalysisOptions opts;
        opts.compute_metrics = true;
        opts.reduction = verify::WorkflowReduction::Screen;
        const auto res = run_json(json_text, opts);
        ASSERT_TRUE(res.report.has_value());
        EXPECT_FALSE(res.report->schedulable);
        EXPECT_EQ(res.report->schedulability, verify::Schedulability::Unschedulable);
    }
}

} // namespace
