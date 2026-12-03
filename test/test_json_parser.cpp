#include <algorithm>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "common/diagnostics.h"
#include "io/tdg_json_reader.h"
#include "model/tdg/graph.h"
#include "model/tdg/validate.h"

namespace
{

using namespace ptpn;

struct ValidationOutcome
{
    bool success = false;
    std::vector<std::string> errors;
    Diagnostics diagnostics;
};

ValidationOutcome validate_single_task(const std::string &task_json)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 2, "cores_per_cpu": 4, "shared_locks": []},
    "nodes": [)" + task_json +
                             R"(],
    "edges": []
  })";

    ValidationOutcome out;
    auto res = io::read_tdg_json_string(json, "<inline>", {}, &out.diagnostics);
    out.success = res.ok();
    for (const auto &entry : out.diagnostics.entries())
    {
        if (entry.severity == "error")
        {
            out.errors.push_back(entry.message);
        }
    }
    return out;
}

bool has_error_containing(const ValidationOutcome &result, const std::string &needle)
{
    return std::any_of(result.errors.begin(), result.errors.end(),
                       [&](const std::string &error) { return error.find(needle) != std::string::npos; });
}

} // namespace

TEST(JsonParserTest, ValidJsonParsing)
{
    const std::string json = R"({
    "graph": {"name": "TestGraph"},
    "configuration": {"num_cpus": 2, "cores_per_cpu": 4, "shared_locks": ["lock1", "lock2"]},
    "nodes": [
      {"id": "TaskA", "type": "task", "priority": 97, "core": 0, "time": [[3, 8]], "locks": ["lock1"]},
      {"id": "TaskB", "type": "task", "priority": 98, "core": 1, "time": [[3, 5]], "locks": []}
    ],
    "edges": [
      {"source": "TaskA", "target": "TaskB"}
    ]
  })";

    auto res = io::read_tdg_json_string(json, "<inline>", {.allow_pending_time = true});
    ASSERT_FALSE(res.ok()); // lock1 / lock2 do not start with mutex/spin -> E-VAL-014
}

TEST(JsonParserTest, ValidGraphAndBindings)
{
    const std::string json = R"({
    "graph": {"name": "ConfigTest"},
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 4,
      "shared_locks": ["mutex1"],
      "start": [{"task": "TaskA", "tokens": 2}, "TaskB"],
      "end": ["TaskC"],
      "periodic": [{"task": "TaskA", "period": 100}]
    },
    "nodes": [
      {"id": "TaskA", "type": "task", "priority": 97, "core": 0, "time": [[3, 8]], "locks": []},
      {"id": "TaskB", "type": "task", "priority": 98, "core": 1, "time": [[1, 2], [2, 3], [1, 1]], "locks": ["mutex1"]},
      {"id": "TaskC", "type": "task", "priority": 99, "core": 1, "time": [[4, 6]], "locks": []}
    ],
    "edges": [
      {"source": "TaskB", "target": "TaskC"}
    ]
  })";

    auto res = io::read_tdg_json_string(json);
    ASSERT_TRUE(res.ok()) << res.error();
    const auto &g = res.value();
    EXPECT_EQ(g.name, "ConfigTest");
    EXPECT_EQ(g.platform.num_cpus, 2);
    EXPECT_EQ(g.platform.cores_per_cpu, 4);
    EXPECT_EQ(g.nodes().size(), 3u);
    EXPECT_EQ(g.edges.size(), 1u);
    ASSERT_EQ(g.start_bindings.size(), 2u);
    EXPECT_EQ(g.start_bindings[0].task, "TaskA");
    EXPECT_EQ(g.start_bindings[0].tokens, 2);
    EXPECT_EQ(g.start_bindings[1].task, "TaskB");
    EXPECT_EQ(g.start_bindings[1].tokens, 1);
    ASSERT_EQ(g.end_tasks.size(), 1u);
    EXPECT_EQ(g.end_tasks[0], "TaskC");
    ASSERT_EQ(g.periodic_bindings.size(), 1u);
    EXPECT_EQ(g.periodic_bindings[0].task, "TaskA");
    EXPECT_EQ(g.periodic_bindings[0].period, 100);
}

TEST(JsonParserTest, InvalidJsonAndMissingFileEmitSyntaxCodes)
{
    Diagnostics diag_broken;
    auto broken = io::read_tdg_json_string("{ invalid json }", "<broken>", {}, &diag_broken);
    EXPECT_FALSE(broken.ok());
    ASSERT_FALSE(diag_broken.entries().empty());
    EXPECT_EQ(diag_broken.entries().front().code, "E-SYN-001");

    Diagnostics diag_missing;
    auto missing = io::read_tdg_json_file("/nonexistent/path/file.json", {}, &diag_missing);
    EXPECT_FALSE(missing.ok());
    ASSERT_FALSE(diag_missing.entries().empty());
    EXPECT_EQ(diag_missing.entries().front().code, "E-SYN-002");
}

TEST(JsonParserTest, AllocationAndProvenanceFieldsDefaultWhenAbsent)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 2, "shared_locks": []},
    "nodes": [
      {"id": "TaskA", "type": "task", "priority": 10, "time": [[3, 8]], "locks": []}
    ],
    "edges": []
  })";

    auto res = io::read_tdg_json_string(json);
    ASSERT_TRUE(res.ok()) << res.error();
    const tdg::TaskSpec *task = res.value().find_task("TaskA");
    ASSERT_NE(task, nullptr);
    EXPECT_EQ(task->core, 0);
    EXPECT_FALSE(task->has_core);
    EXPECT_FALSE(task->has_allowed_cores);
    EXPECT_TRUE(task->allowed_cores.empty());
    EXPECT_EQ(task->wcet.kind, "model");
    EXPECT_TRUE(task->wcet.method.empty());
    EXPECT_TRUE(task->wcet.artifact.empty());
}

TEST(JsonParserTest, AllowedCoresProvideInitialCoreAndProvenance)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 8, "cores_per_cpu": 1, "shared_locks": []},
    "nodes": [
      {"id": "TaskA", "type": "task", "priority": 10, "allowed_cores": [5, 2, 7],
       "time": [[3, 8]], "locks": []},
      {"id": "TaskB", "type": "task", "priority": 11, "core": 3, "allowed_cores": [1, 3],
       "time": [[1, 2]], "locks": [],
       "wcet_kind": "certified", "wcet_method": "OTAWA", "wcet_artifact": "sha256:abc"}
    ],
    "edges": []
  })";

    auto res = io::read_tdg_json_string(json);
    ASSERT_TRUE(res.ok()) << res.error();
    const tdg::TaskSpec *task_a = res.value().find_task("TaskA");
    ASSERT_NE(task_a, nullptr);
    EXPECT_FALSE(task_a->has_core);
    EXPECT_TRUE(task_a->has_allowed_cores);
    EXPECT_EQ(task_a->core, 5);
    EXPECT_EQ(task_a->allowed_cores, (std::vector<int>{5, 2, 7}));
    EXPECT_EQ(res.value().effective_allowed_cores(*task_a), (std::vector<int>{5, 2, 7}));

    const tdg::TaskSpec *task_b = res.value().find_task("TaskB");
    ASSERT_NE(task_b, nullptr);
    EXPECT_TRUE(task_b->has_core);
    EXPECT_EQ(task_b->core, 3);
    EXPECT_EQ(task_b->wcet.kind, "certified");
    EXPECT_EQ(task_b->wcet.method, "OTAWA");
    EXPECT_EQ(task_b->wcet.artifact, "sha256:abc");
}

TEST(JsonParserTest, InvalidAllowedCoresAreRejected)
{
    const auto empty =
        validate_single_task(R"({"id": "T", "type": "task", "allowed_cores": [], "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(empty.success);
    EXPECT_TRUE(has_error_containing(empty, "empty allowed_cores"));

    const auto out_of_range =
        validate_single_task(R"({"id": "T", "type": "task", "allowed_cores": [0, 8], "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(out_of_range.success);
    EXPECT_TRUE(has_error_containing(out_of_range, "Invalid allowed core"));

    const auto negative =
        validate_single_task(R"({"id": "T", "type": "task", "allowed_cores": [-1, 2], "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(negative.success);
    EXPECT_TRUE(has_error_containing(negative, "Invalid allowed core"));

    const auto duplicate =
        validate_single_task(R"({"id": "T", "type": "task", "allowed_cores": [1, 1], "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(duplicate.success);
    EXPECT_TRUE(has_error_containing(duplicate, "Duplicate allowed core"));

    const auto core_outside_domain = validate_single_task(
        R"({"id": "T", "type": "task", "core": 0, "allowed_cores": [1, 2],
          "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(core_outside_domain.success);
    EXPECT_TRUE(has_error_containing(core_outside_domain, "not in its allowed_cores domain"));
}

TEST(JsonParserTest, WcetKindAcceptsKnownValuesAndRejectsUnknown)
{
    for (const char *kind : {"model", "certified", "measured", "estimated", "pending"})
    {
        SCOPED_TRACE(kind);
        const std::string doc = std::string(R"({
      "configuration": {"num_cpus": 2, "cores_per_cpu": 4, "shared_locks": []},
      "nodes": [{"id": "T", "type": "task", "wcet_kind": ")") +
                                kind +
                                R"(", "time": [[1, 2]], "locks": []}],
      "edges": []
    })";
        auto res = io::read_tdg_json_string(doc);
        EXPECT_TRUE(res.ok()) << res.error();
    }

    const auto unknown =
        validate_single_task(R"({"id": "T", "type": "task", "wcet_kind": "guessed", "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(unknown.success);
    EXPECT_TRUE(has_error_containing(unknown, "Invalid wcet_kind"));
}

TEST(JsonParserTest, PendingTimingIsAllowedInCheckAndRejectedInStrictValidation)
{
    const std::string json = R"({
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "shared_locks": ["mutex1"],
      "policy": "fixed"
    },
    "nodes": [
      {
        "id": "sensor",
        "type": "task",
        "core": 0,
        "time": [[2, 3]],
        "wcet_kind": "estimated"
      },
      {
        "id": "fusion",
        "type": "task",
        "core": 1,
        "locks": ["mutex1"],
        "time": [],
        "wcet_kind": "pending",
        "wcet_method": "bench"
      }
    ],
    "edges": [{"source": "sensor", "target": "fusion"}]
  })";

    Diagnostics check_diag;
    auto check_res = io::read_tdg_json_string(json, "<inline>", {.allow_pending_time = true}, &check_diag);
    ASSERT_TRUE(check_res.ok()) << check_res.error();

    const auto pending = tdg::collect_pending_measurements(check_res.value());
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].task, "fusion");
    EXPECT_EQ(pending[0].expected_segments, 3);
    EXPECT_EQ(pending[0].locks, (std::vector<std::string>{"mutex1"}));
    EXPECT_EQ(pending[0].wcet_method, "bench");

    Diagnostics strict_diag;
    auto strict_res = io::read_tdg_json_string(json, "<inline>", {}, &strict_diag);
    EXPECT_FALSE(strict_res.ok());
    ASSERT_FALSE(strict_diag.entries().empty());
    EXPECT_EQ(strict_diag.entries().front().code, "E-VAL-015");
}

TEST(JsonParserTest, NegativeTimeBoundAndUnknownPolicyAreRejected)
{
    const auto negative_time = validate_single_task(R"({"id": "T", "type": "task", "time": [[-1, 2]], "locks": []})");
    EXPECT_FALSE(negative_time.success);
    EXPECT_TRUE(has_error_containing(negative_time, "Invalid time interval"));

    const std::string bad_policy_json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "policy": "bogus"},
    "nodes": [{"id": "A", "type": "task", "time": [[1, 2]]}],
    "edges": []
  })";
    Diagnostics diag;
    auto res = io::read_tdg_json_string(bad_policy_json, "<inline>", {}, &diag);
    EXPECT_FALSE(res.ok());
    ASSERT_FALSE(diag.entries().empty());
    EXPECT_EQ(diag.entries().front().code, "E-VAL-034");
}

TEST(JsonParserTest, DeadlineParsesAndRejectsNegativeValues)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 1, "cores_per_cpu": 1, "shared_locks": []},
    "nodes": [
      {"id": "A", "type": "task", "deadline": 7, "time": [[1, 2]], "locks": []},
      {"id": "B", "type": "task", "time": [[1, 2]], "locks": []}
    ],
    "edges": []
  })";

    auto res = io::read_tdg_json_string(json);
    ASSERT_TRUE(res.ok()) << res.error();
    const tdg::TaskSpec *a = res.value().find_task("A");
    const tdg::TaskSpec *b = res.value().find_task("B");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_TRUE(a->has_deadline);
    EXPECT_EQ(a->deadline, 7);
    EXPECT_FALSE(b->has_deadline);
    EXPECT_EQ(b->deadline, 0);

    const auto negative =
        validate_single_task(R"({"id": "T", "type": "task", "deadline": -1, "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(negative.success);
    EXPECT_TRUE(has_error_containing(negative, "Invalid deadline"));
}

TEST(JsonParserTest, CoreIdsAreBoundedByNumCpusNotCoresPerCpu)
{
    const auto invalid_core =
        validate_single_task(R"({"id": "T", "type": "task", "core": 2, "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(invalid_core.success);
    EXPECT_TRUE(has_error_containing(invalid_core, "Invalid core number"));

    const auto invalid_domain = validate_single_task(
        R"({"id": "T", "type": "task", "allowed_cores": [0, 2],
          "time": [[1, 2]], "locks": []})");
    EXPECT_FALSE(invalid_domain.success);
    EXPECT_TRUE(has_error_containing(invalid_domain, "Invalid allowed core"));
}

TEST(JsonParserTest, TdgPopulatesAllocationDomainsAndProvenance)
{
    const std::string json = R"({
    "configuration": {"num_cpus": 8, "cores_per_cpu": 1, "shared_locks": []},
    "nodes": [
      {"id": "TaskA", "type": "task", "allowed_cores": [2, 4],
       "wcet_kind": "measured", "wcet_method": "MBPTA", "wcet_artifact": "bin/a.elf",
       "time": [[1, 2]], "locks": []},
      {"id": "TaskB", "type": "task", "core": 3, "time": [[1, 2]], "locks": []}
    ],
    "edges": []
  })";

    auto res = io::read_tdg_json_string(json);
    ASSERT_TRUE(res.ok()) << res.error();
    const auto &g = res.value();
    const tdg::TaskSpec *task_a = g.find_task("TaskA");
    const tdg::TaskSpec *task_b = g.find_task("TaskB");
    ASSERT_NE(task_a, nullptr);
    ASSERT_NE(task_b, nullptr);

    EXPECT_EQ(g.effective_allowed_cores(*task_a), (std::vector<int>{2, 4}));
    EXPECT_EQ(g.effective_allowed_cores(*task_b), (std::vector<int>{3}));

    EXPECT_EQ(task_a->wcet.kind, "measured");
    EXPECT_EQ(task_a->wcet.method, "MBPTA");
    EXPECT_EQ(task_a->wcet.artifact, "bin/a.elf");

    EXPECT_EQ(task_b->wcet.kind, "model");
    EXPECT_TRUE(task_b->wcet.method.empty());
    EXPECT_TRUE(task_b->wcet.artifact.empty());
}
