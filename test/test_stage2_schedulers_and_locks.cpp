#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

#include "cli_test_helpers.h"
#include "io/json_writers.h"
#include "io/tdg_json_reader.h"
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

verify::AnalysisWorkflowResult run_json_string(const std::string &json_text, const verify::AnalysisOptions &opts = {})
{
    const std::string path = ptpn_test::write_temp_file("stage2_sched_", ".json", json_text);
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

void expect_cli_unsupported(const std::string &json_text, const std::string &expected_subject)
{
    const std::string path = ptpn_test::write_temp_file("stage2_unsup_", ".json", json_text);
    const ptpn_test::CliResult res = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});
    std::filesystem::remove(path);
    ASSERT_EQ(res.exit_code, 4) << res.stdout_text << res.stderr_text;
    const nlohmann::json env = ptpn_test::parse_envelope(res.stdout_text);
    const nlohmann::json *diag = ptpn_test::find_diagnostic(env, "E-UNS-001");
    ASSERT_NE(diag, nullptr);
    EXPECT_EQ(diag->at("subject"), expected_subject);
}

TEST(Stage2SchedulersAndLocksTest, EdfAndFifoWithOffsetAndJitter)
{
    const std::string edf_json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "edf",
      "periodic": [
        {"task": "A", "period": 10, "offset": 3, "jitter": 1},
        {"task": "B", "period": 10, "offset": 3, "jitter": 0}
      ]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 8, "time": [[2, 2]]},
      {"id": "B", "type": "task", "core": 0, "deadline": 5, "time": [[2, 2]]}
    ],
    "edges": []
  })";
    const auto edf_wf = run_json_string(edf_json);
    ASSERT_TRUE(edf_wf.report.has_value());
    const auto *edf_a = find_task(*edf_wf.report, "A");
    const auto *edf_b = find_task(*edf_wf.report, "B");
    ASSERT_NE(edf_a, nullptr);
    ASSERT_NE(edf_b, nullptr);
    EXPECT_EQ(edf_a->wcrt.value, 4);
    EXPECT_EQ(edf_a->bcrt.value, 2);
    EXPECT_TRUE(edf_a->wcrt_exact);
    EXPECT_EQ(edf_b->wcrt.value, 2);
    EXPECT_EQ(edf_b->bcrt.value, 2);
    EXPECT_TRUE(edf_b->wcrt_exact);

    const std::string fifo_json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "fifo",
      "periodic": [
        {"task": "A", "period": 10, "offset": 1, "jitter": 1},
        {"task": "B", "period": 10, "offset": 2, "jitter": 0}
      ]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 6, "time": [[2, 2]]},
      {"id": "B", "type": "task", "core": 0, "deadline": 6, "time": [[3, 3]]}
    ],
    "edges": []
  })";
    const auto fifo_wf = run_json_string(fifo_json);
    ASSERT_TRUE(fifo_wf.report.has_value());
    const auto *fifo_a = find_task(*fifo_wf.report, "A");
    const auto *fifo_b = find_task(*fifo_wf.report, "B");
    ASSERT_NE(fifo_a, nullptr);
    ASSERT_NE(fifo_b, nullptr);
    EXPECT_EQ(fifo_a->wcrt.value, 5);
    EXPECT_TRUE(fifo_a->wcrt_exact);
    EXPECT_EQ(fifo_b->wcrt.value, 5);
    EXPECT_TRUE(fifo_b->wcrt_exact);

    // Overlapping release under offset + jitter is still rejected with E-UNS-001.
    const std::string overlap_template = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "__POLICY__",
      "periodic": [{"task": "A", "period": 2, "offset": 1, "jitter": 1}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 5, "time": [[3, 3]]}
    ],
    "edges": []
  })";
    for (const std::string pol : {"edf", "fifo"})
    {
        std::string j = overlap_template;
        j.replace(j.find("__POLICY__"), 10, pol);
        expect_cli_unsupported(j, "task:A");
    }
}

TEST(Stage2SchedulersAndLocksTest, EdfFixedCoreChainAndDeadlinePreemption)
{
    // A [2,2] releases B [1,1] (dl=1) across a [2,2] bridge; C [4,4] (dl=5) arrives at t=1.
    // C begins at t=2 while B's bridge is waiting; at t=4 B arrives with tighter abs deadline
    // (4+1=5 < 1+5=6), preempts C mid-execution, completes at t=5, and C resumes 5..7.
    const std::string json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "edf",
      "start": ["A"],
      "periodic": [{"task": "C", "period": 100, "offset": 1, "jitter": 0}],
      "chains": [{"id": "c_ab", "tasks": ["A", "B"], "deadline": 5}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 4, "time": [[2, 2]]},
      {"id": "B", "type": "task", "core": 0, "deadline": 1, "time": [[1, 1]]},
      {"id": "C", "type": "task", "core": 0, "deadline": 5, "time": [[4, 4]]}
    ],
    "edges": [{"source": "A", "target": "B", "label": "2"}]
  })";

    const auto wf = run_json_string(json);
    ASSERT_TRUE(wf.report.has_value());
    const auto *a = find_task(*wf.report, "A");
    const auto *b = find_task(*wf.report, "B");
    const auto *c = find_task(*wf.report, "C");
    const auto *chain = find_chain(*wf.report, "c_ab");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    ASSERT_NE(chain, nullptr);

    EXPECT_EQ(a->wcrt.value, 2);
    EXPECT_EQ(a->bcrt.value, 2);
    EXPECT_TRUE(a->wcrt_exact);

    EXPECT_EQ(b->wcrt.value, 1);
    EXPECT_EQ(b->bcrt.value, 1);
    EXPECT_TRUE(b->wcrt_exact);

    EXPECT_EQ(c->wcrt.value, 6);
    EXPECT_EQ(c->bcrt.value, 4);
    EXPECT_EQ(c->worst_interference.value, 2);
    EXPECT_TRUE(c->wcrt_exact);

    EXPECT_EQ(chain->wcrt.value, 5);
    EXPECT_EQ(chain->bcrt.value, 5);
    EXPECT_TRUE(chain->wcrt_exact);
    EXPECT_EQ(chain->verdict, verify::DeadlineVerdict::Meets);
}

TEST(Stage2SchedulersAndLocksTest, EdfMulticoreForkAndJoinChain)
{
    // 2-core EDF DAG: A (core 0, [1,1]) -> Fork -> (B core 0 [2,2], C core 1 [4,4]) -> Join -> D (core 0, dl=4, [2,2]).
    // Periodic E (core 0, offset=3, dl=20, [4,4]) runs during [3,5] while D waits on C,
    // then D preempts E at t=5 when C completes (abs dl 5+4=9 < 3+20=23).
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "edf",
      "start": ["A"],
      "periodic": [{"task": "E", "period": 100, "offset": 3, "jitter": 0}],
      "chains": [{"id": "e2e", "tasks": ["A", "C", "D"], "deadline": 7}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 5, "time": [[1, 1]]},
      {"id": "F", "type": "fork"},
      {"id": "B", "type": "task", "core": 0, "deadline": 10, "time": [[2, 2]]},
      {"id": "C", "type": "task", "core": 1, "deadline": 10, "time": [[4, 4]]},
      {"id": "J", "type": "join"},
      {"id": "D", "type": "task", "core": 0, "deadline": 4, "time": [[2, 2]]},
      {"id": "E", "type": "task", "core": 0, "deadline": 20, "time": [[4, 4]]}
    ],
    "edges": [
      {"source": "A", "target": "F"},
      {"source": "F", "target": "B"},
      {"source": "F", "target": "C"},
      {"source": "B", "target": "J"},
      {"source": "C", "target": "J"},
      {"source": "J", "target": "D"}
    ]
  })";

    const auto wf = run_json_string(json);
    ASSERT_TRUE(wf.report.has_value());
    EXPECT_TRUE(wf.report->deadlock_states.empty());

    const auto *d = find_task(*wf.report, "D");
    const auto *e = find_task(*wf.report, "E");
    const auto *chain = find_chain(*wf.report, "e2e");
    ASSERT_NE(d, nullptr);
    ASSERT_NE(e, nullptr);
    ASSERT_NE(chain, nullptr);

    EXPECT_EQ(d->wcrt.value, 2);
    EXPECT_EQ(d->bcrt.value, 2);
    EXPECT_TRUE(d->wcrt_exact);

    EXPECT_EQ(e->wcrt.value, 6);
    EXPECT_EQ(e->worst_interference.value, 2);
    EXPECT_TRUE(e->wcrt_exact);

    EXPECT_EQ(chain->wcrt.value, 7);
    EXPECT_EQ(chain->bcrt.value, 7);
    EXPECT_TRUE(chain->wcrt_exact);
    EXPECT_EQ(chain->verdict, verify::DeadlineVerdict::Meets);
}

TEST(Stage2SchedulersAndLocksTest, EdfDependencyAndJoinOverlapRejected)
{
    const std::string dep_overlap_json = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "edf",
      "periodic": [{"task": "A", "period": 2}]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 2, "time": [[1, 1]]},
      {"id": "B", "type": "task", "core": 0, "deadline": 10, "time": [[4, 4]]}
    ],
    "edges": [{"source": "A", "target": "B"}]
  })";
    expect_cli_unsupported(dep_overlap_json, "task:B");

    const std::string join_overlap_json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "edf",
      "periodic": [
        {"task": "A", "period": 2},
        {"task": "C", "period": 100, "offset": 5}
      ]
    },
    "nodes": [
      {"id": "A", "type": "task", "core": 0, "deadline": 2, "time": [[1, 1]]},
      {"id": "C", "type": "task", "core": 1, "deadline": 2, "time": [[1, 1]]},
      {"id": "J", "type": "join"},
      {"id": "D", "type": "task", "core": 0, "deadline": 10, "time": [[2, 2]]}
    ],
    "edges": [
      {"source": "A", "target": "J"},
      {"source": "C", "target": "J"},
      {"source": "J", "target": "D"}
    ]
  })";
    expect_cli_unsupported(join_overlap_json, "task:D");
}

TEST(Stage2SchedulersAndLocksTest, SpinVsMutexWorstSpinWaitAndLocalInterference)
{
    const std::string json_template = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": "fixed",
      "resources": [{"id": "s1", "kind": "__KIND__"}],
      "start": ["SpinH", "LocalL", "OtherH"]
    },
    "nodes": [
      {"id": "SpinH", "type": "task", "core": 0, "priority": 10, "locks": ["s1"], "time": [[1, 1], [3, 3], [1, 1]]},
      {"id": "LocalL", "type": "task", "core": 0, "priority": 1, "time": [[2, 2]]},
      {"id": "OtherH", "type": "task", "core": 1, "priority": 10, "locks": ["s1"], "time": [[0, 0], [5, 5], [1, 1]]}
    ],
    "edges": []
  })";

    auto run_kind = [&](const std::string &kind) {
        std::string json = json_template;
        json.replace(json.find("__KIND__"), 8, kind);
        return run_json_string(json);
    };

    const auto spin_wf = run_kind("spin");
    ASSERT_TRUE(spin_wf.report.has_value());
    const auto *spin_h = find_task(*spin_wf.report, "SpinH");
    const auto *local_l_spin = find_task(*spin_wf.report, "LocalL");
    ASSERT_NE(spin_h, nullptr);
    ASSERT_NE(local_l_spin, nullptr);
    EXPECT_EQ(spin_h->worst_spin_wait.value, 4);
    EXPECT_EQ(local_l_spin->wcrt.value, 11);
    EXPECT_EQ(local_l_spin->worst_interference.value, 9);

    // Verify JSON metrics and CLI diagnostics JSON expose worst_spin_wait.
    const nlohmann::json metrics_json = nlohmann::json::parse(io::format_metrics_json(*spin_wf.report));
    bool checked_spin_json = false;
    for (const auto &t : metrics_json.at("tasks"))
    {
        if (t.at("name") == "SpinH")
        {
            checked_spin_json = true;
            EXPECT_EQ(t.at("worst_spin_wait"), 4);
        }
    }
    EXPECT_TRUE(checked_spin_json);

    std::string spin_json = json_template;
    spin_json.replace(spin_json.find("__KIND__"), 8, "spin");
    const std::string path = ptpn_test::write_temp_file("stage2_spin_", ".json", spin_json);
    const ptpn_test::CliResult cli = ptpn_test::run_cli({"tdg", "-f", path, "--diagnostics", "json"});
    std::filesystem::remove(path);
    ASSERT_EQ(cli.exit_code, 0) << cli.stdout_text << cli.stderr_text;
    const nlohmann::json diag_env = nlohmann::json::parse(cli.stdout_text);
    bool checked_diag = false;
    for (const auto &t : diag_env.at("result").at("analysis").at("tasks"))
    {
        if (t.at("task") == "SpinH")
        {
            checked_diag = true;
            EXPECT_EQ(t.at("worst_spin_wait"), 4);
        }
    }
    EXPECT_TRUE(checked_diag);

    const auto mutex_wf = run_kind("mutex");
    ASSERT_TRUE(mutex_wf.report.has_value());
    const auto *mutex_h = find_task(*mutex_wf.report, "SpinH");
    const auto *local_l_mutex = find_task(*mutex_wf.report, "LocalL");
    ASSERT_NE(mutex_h, nullptr);
    ASSERT_NE(local_l_mutex, nullptr);
    EXPECT_EQ(mutex_h->worst_spin_wait.value, 0);
    EXPECT_EQ(local_l_mutex->wcrt.value, 3);
    EXPECT_EQ(local_l_mutex->worst_interference.value, 1);
}

TEST(Stage2SchedulersAndLocksTest, PcpBoundsPriorityInversionAndAvoidsCrossedLockDeadlock)
{
    const std::string prio_inv_template = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "__POLICY__",
      "shared_locks": ["mutex0"],
      "start": ["L"],
      "periodic": [
        {"task": "H", "period": 100, "offset": 1, "jitter": 0},
        {"task": "M", "period": 100, "offset": 2, "jitter": 0}
      ]
    },
    "nodes": [
      {"id": "L", "type": "task", "core": 0, "priority": 1, "locks": ["mutex0"], "time": [[0, 0], [3, 3], [0, 0]]},
      {"id": "M", "type": "task", "core": 0, "priority": 5, "locks": [], "time": [[4, 4]]},
      {"id": "H", "type": "task", "core": 0, "priority": 10, "locks": ["mutex0"], "time": [[0, 0], [1, 1], [0, 0]]}
    ],
    "edges": []
  })";

    auto run_policy = [&](std::string tmpl, const std::string &pol) {
        tmpl.replace(tmpl.find("__POLICY__"), 10, pol);
        return run_json_string(tmpl);
    };

    const auto fixed_inv = run_policy(prio_inv_template, "fixed");
    const auto pip_inv = run_policy(prio_inv_template, "pip");
    const auto pcp_inv = run_policy(prio_inv_template, "pcp");
    ASSERT_TRUE(fixed_inv.report.has_value());
    ASSERT_TRUE(pip_inv.report.has_value());
    ASSERT_TRUE(pcp_inv.report.has_value());
    EXPECT_EQ(find_task(*fixed_inv.report, "H")->wcrt.value, 7);
    EXPECT_EQ(find_task(*pip_inv.report, "H")->wcrt.value, 3);
    EXPECT_EQ(find_task(*pcp_inv.report, "H")->wcrt.value, 3);

    const std::string crossed_template = R"({
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "__POLICY__",
      "shared_locks": ["mutex1", "mutex2"],
      "start": ["Start0", "T1"]
    },
    "nodes": [
      {"id": "Start0", "type": "task", "core": 0, "priority": 20, "locks": [], "time": [[0, 0]]},
      {"id": "T1", "type": "task", "core": 0, "priority": 5, "locks": ["mutex1", "mutex2"],
       "time": [[0, 0], [2, 2], [0, 0], [1, 1], [0, 0]]},
      {"id": "T2", "type": "task", "core": 0, "priority": 10, "locks": ["mutex2", "mutex1"],
       "time": [[0, 0], [1, 1], [0, 0], [1, 1], [0, 0]]}
    ],
    "edges": [{"source": "Start0", "target": "T2", "label": "1"}]
  })";

    const auto fixed_cross = run_policy(crossed_template, "fixed");
    const auto pip_cross = run_policy(crossed_template, "pip");
    const auto pcp_cross = run_policy(crossed_template, "pcp");
    ASSERT_TRUE(fixed_cross.report.has_value());
    ASSERT_TRUE(pip_cross.report.has_value());
    ASSERT_TRUE(pcp_cross.report.has_value());
    EXPECT_FALSE(fixed_cross.report->deadlock_states.empty());
    EXPECT_FALSE(pip_cross.report->deadlock_states.empty());
    EXPECT_TRUE(pcp_cross.report->deadlock_states.empty());

    const auto *pcp_t1 = find_task(*pcp_cross.report, "T1");
    const auto *pcp_t2 = find_task(*pcp_cross.report, "T2");
    ASSERT_NE(pcp_t1, nullptr);
    ASSERT_NE(pcp_t2, nullptr);
    EXPECT_TRUE(pcp_t1->wcrt_exact);
    EXPECT_TRUE(pcp_t2->wcrt_exact);
    EXPECT_EQ(pcp_t1->wcrt.value, 3);
    EXPECT_EQ(pcp_t2->wcrt.value, 4);
}

} // namespace
