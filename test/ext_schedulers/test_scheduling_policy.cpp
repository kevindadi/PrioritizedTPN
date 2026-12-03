#include <algorithm>
#include <cstddef>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/ids.h"
#include "engine/explorer.h"
#include "engine/semantics.h"
#include "engine/state_class.h"
#include "lower/lower.h"
#include "lower/policy_priorities.h"
#include "lower/trace.h"
#include "model/ptpn/interval.h"
#include "model/ptpn/net.h"
#include "model/tdg/graph.h"
#include "model/tdg/policy.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/ext_schedulers/pip_pcp_srp.h"
#include "tdg_test_helpers.h"
#include "verify/metrics.h"

namespace
{

using ptpn::engine::DefaultPtpnRule;
using ptpn::engine::ExplorationConfig;
using ptpn::engine::ISchedulerRule;
using ptpn::engine::PolicyContext;
using ptpn::engine::PreemptionMode;
using ptpn::engine::StateClass;
using ptpn::engine::TransitionSet;
using ptpn::lower::LoweredSystem;
using ptpn::lower::LoweringTrace;
using ptpn::lower::TaskTrace;
using ptpn::passes::ext::EdfRule;
using ptpn::passes::ext::FifoRule;
using ptpn::passes::ext::LlfRule;
using ptpn::passes::ext::make_scheduler_rule;
using ptpn::passes::ext::PcpRule;
using ptpn::passes::ext::PipRule;
using ptpn::passes::ext::SrpRule;
using ptpn::petri::Net;
using ptpn::petri::NetBuilder;
using ptpn::petri::PlaceId;
using ptpn::petri::TieMode;
using ptpn::petri::TimeInterval;
using ptpn::petri::TransitionId;
using ptpn::tdg::SchedulePolicy;
using ptpn::verify::MetricsReport;
using ptpn::verify::TaskMetrics;

namespace tdg = ptpn::tdg;
namespace petri = ptpn::petri;
namespace state_class = ptpn::engine;

constexpr std::size_t kLockAcquireBase = 5;
constexpr std::size_t kLockStride = 4;
constexpr std::size_t kLockReleaseSuffix = 4;

tdg::Graph parse_tdg(const std::string &json)
{
    return ptpn_test::parse_tdg(json);
}

LoweredSystem lower(const tdg::Graph &graph, TieMode tie_mode = TieMode::Fifo)
{
    ptpn::lower::LowerOptions opts;
    opts.tie_mode = tie_mode;
    return ptpn::lower::lower_tdg(graph, opts);
}

std::size_t find_place(const petri::Net &net, const std::string &name)
{
    for (std::size_t p = 0; p < net.num_places(); ++p)
    {
        if (net.place(PlaceId{p}).name == name)
        {
            return p;
        }
    }
    return SIZE_MAX;
}

std::size_t find_transition(const petri::Net &net, const std::string &name)
{
    for (std::size_t t = 0; t < net.num_transitions(); ++t)
    {
        if (net.transition(TransitionId{t}).name == name)
        {
            return t;
        }
    }
    return SIZE_MAX;
}

std::size_t chain_size(const LoweredSystem &sys, const std::string &task)
{
    const TaskTrace *trace = sys.trace.find_task(task);
    if (trace == nullptr)
    {
        return 0;
    }
    return trace->all_places.size() + trace->all_transitions.size();
}

// Position in the task's alternating chain (0 = entry place, odd = transition, even = place).
std::size_t chain_place(const LoweredSystem &sys, const std::string &task, std::size_t position)
{
    const TaskTrace *trace = sys.trace.find_task(task);
    EXPECT_NE(trace, nullptr) << task;
    if (trace == nullptr || (position % 2) != 0 || (position / 2) >= trace->all_places.size())
    {
        return SIZE_MAX;
    }
    return trace->all_places[position / 2].index();
}

std::size_t chain_transition(const LoweredSystem &sys, const std::string &task, std::size_t position)
{
    const TaskTrace *trace = sys.trace.find_task(task);
    EXPECT_NE(trace, nullptr) << task;
    if (trace == nullptr || (position % 2) == 0 || ((position - 1) / 2) >= trace->all_transitions.size())
    {
        return SIZE_MAX;
    }
    return trace->all_transitions[(position - 1) / 2].index();
}

MetricsReport analyze(const LoweredSystem &sys)
{
    ExplorationConfig config;
    config.max_states = 5000;
    auto explorer = ptpn_test::make_explorer(sys, config);
    explorer.build();
    EXPECT_FALSE(explorer.statistics().truncated);
    auto analyzer = ptpn_test::make_metrics_analyzer(explorer, sys, /*exact=*/true);
    return analyzer.analyze();
}

const TaskMetrics &task_metrics(const MetricsReport &report, const std::string &name)
{
    const auto it = std::find_if(report.tasks.begin(), report.tasks.end(),
                                 [&](const TaskMetrics &task) { return task.name == name; });
    EXPECT_NE(it, report.tasks.end()) << "missing task metrics for " << name;
    static const TaskMetrics kEmpty;
    return it == report.tasks.end() ? kEmpty : *it;
}

// Three periodic tasks, all on core 0. RM ranks (shortest period first):
// H=3, M=2, L=1.
const char *kRmEquivalenceJson = R"({
  "graph": {"name": "RmEquivalence"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "rm",
    "periodic": [
      {"task": "H", "period": 5},
      {"task": "M", "period": 10},
      {"task": "L", "period": 20}
    ]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 0, "core": 0, "time": [[1, 1]], "locks": []},
    {"id": "M", "type": "task", "priority": 0, "core": 0, "time": [[1, 2]], "locks": []},
    {"id": "L", "type": "task", "priority": 0, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

const char *kRmEquivalentFixedJson = R"({
  "graph": {"name": "RmEquivalence"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "fixed",
    "periodic": [
      {"task": "H", "period": 5},
      {"task": "M", "period": 10},
      {"task": "L", "period": 20}
    ]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0, "time": [[1, 1]], "locks": []},
    {"id": "M", "type": "task", "priority": 2, "core": 0, "time": [[1, 2]], "locks": []},
    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

// DM ranks: explicit deadlines 2 < 4, then L's implicit deadline (= period 5).
// H=3, M=2, L=1 -- note this is the opposite of RM for H and L, because DM
// uses deadlines rather than release rates.
const char *kDmEquivalenceJson = R"({
  "graph": {"name": "DmEquivalence"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "dm",
    "periodic": [
      {"task": "H", "period": 20},
      {"task": "M", "period": 10},
      {"task": "L", "period": 5}
    ]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 0, "core": 0, "deadline": 2,
     "time": [[1, 1]], "locks": []},
    {"id": "M", "type": "task", "priority": 0, "core": 0, "deadline": 4,
     "time": [[1, 2]], "locks": []},
    {"id": "L", "type": "task", "priority": 0, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

const char *kDmEquivalentFixedJson = R"({
  "graph": {"name": "DmEquivalence"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "fixed",
    "periodic": [
      {"task": "H", "period": 20},
      {"task": "M", "period": 10},
      {"task": "L", "period": 5}
    ]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0, "deadline": 2,
     "time": [[1, 1]], "locks": []},
    {"id": "M", "type": "task", "priority": 2, "core": 0, "deadline": 4,
     "time": [[1, 2]], "locks": []},
    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[2, 2]], "locks": []}
  ],
  "edges": []
})";

// Priority-inversion scenario. L starts at t=0 and acquires mutex1 during its
// long critical section; H and M are released every 15 time units. H (highest
// base priority) needs the same mutex; M is ready on the same core.
//
//   fixed: M preempts L's critical section -> H's response time is inflated.
//   pip:   L inherits H's priority while H waits -> M cannot preempt, and the
//          lock is released earlier.
std::string pip_inversion_json(const std::string &policy)
{
    return R"({
    "graph": {"name": "PipInversion"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": ")" +
           policy + R"(",
      "shared_locks": ["mutex1"],
      "start": [{"task": "L", "tokens": 1}],
      "periodic": [
        {"task": "H", "period": 15},
        {"task": "M", "period": 15}
      ]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
      {"id": "M", "type": "task", "priority": 2, "core": 0,
       "time": [[2, 2]], "locks": []},
      {"id": "L", "type": "task", "priority": 1, "core": 0,
       "time": [[10, 10], [10, 10], [10, 10]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
}

// H (priority 3) and L (priority 1) share mutex1.
const char *kPipDirectJson = R"({
  "graph": {"name": "PipDirect"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pip",
    "shared_locks": ["mutex1"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
  ],
  "edges": []
})";

// Nested locks: L holds lock1, M holds lock2 and waits for lock1, H waits for
// lock2. M's locks list is the acquisition order (lock2 first).
const char *kPipNestedJson = R"({
  "graph": {"name": "PipNested"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pip",
    "shared_locks": ["lock1", "lock2"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["lock2"]},
    {"id": "M", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
     "locks": ["lock2", "lock1"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["lock1"]}
  ],
  "edges": []
})";

// Two independent locks, each held by a low-priority task while an equal-
// priority (5) high-priority task waits.
const char *kPipTieJson = R"({
  "graph": {"name": "PipTie"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pip",
    "shared_locks": ["m1", "m2"]
  },
  "nodes": [
    {"id": "B1", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m1"]},
    {"id": "B2", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m2"]},
    {"id": "A1", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m1"]},
    {"id": "A2", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m2"]}
  ],
  "edges": []
})";

// Two tasks hold the same lock in the same marking (impossible for a real
// capacity-1 lock place, exercised to verify the conservative fallback).
const char *kPipTwoHoldersJson = R"({
  "graph": {"name": "PipTwoHolders"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pip",
    "shared_locks": ["mutex1"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "A", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "B", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
  ],
  "edges": []
})";

// PIP requires task_place_capacity == 1; queued job tokens would make the
// chain-position ownership inference ambiguous.
const char *kPipCapacityTwoJson = R"({
  "graph": {"name": "PipCapacityTwo"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pip",
    "task_place_capacity": 2,
    "shared_locks": ["mutex1"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
  ],
  "edges": []
})";

// ---------------------------------------------------------------------------
// PCP fixtures
// ---------------------------------------------------------------------------

// H and L share mutex1 (direct blocking); used by the direct rule tests.
const char *kPcpDirectJson = R"({
  "graph": {"name": "PcpDirect"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["mutex1"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
  ],
  "edges": []
})";

// Ceiling blocking of a medium task that wants a *different* free lock.
//
//   L (priority 1) starts at t=0 and holds mutexA from t=4 to t=26; its long
//   critical section spans H's first release at t=15.
//   D2 (priority 99, zero-time) releases H (priority 3) once at t=15.
//   D (priority 99, zero-time) completes immediately and its edge releases M
//   (priority 2) at t=5, before H.
//   M wants mutexB, which is free. ceiling(mutexA)=3 (H and L use it), so under
//   PCP M's acquire is inadmissible while L holds mutexA. Under fixed/PIP M
//   acquires mutexB and preempts L, delaying H.
//   H waits for mutexA held by L.
std::string pcp_ceiling_json(const std::string &policy)
{
    return R"({
    "graph": {"name": "PcpCeilingBlock"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": ")" +
           policy + R"(",
      "shared_locks": ["mutexA", "mutexB"],
      "start": [{"task": "L", "tokens": 1}, {"task": "D", "tokens": 1},
                {"task": "D2", "tokens": 1}]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
      {"id": "M", "type": "task", "priority": 2, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexB"]},
      {"id": "L", "type": "task", "priority": 1, "core": 0,
       "time": [[4, 4], [20, 20], [1, 1]], "locks": ["mutexA"]},
      {"id": "D", "type": "task", "priority": 99, "core": 0,
       "time": [[0, 0]], "locks": []},
      {"id": "D2", "type": "task", "priority": 99, "core": 0,
       "time": [[0, 0]], "locks": []}
    ],
    "edges": [
      {"source": "D", "target": "M", "label": "5"},
      {"source": "D2", "target": "H", "label": "15"}
    ]
  })";
}

// Nested-lock fixture:
//   J (priority 2) uses [mutexR1, mutexR2] and can hold R1 while requesting R2.
//   K (priority 1) uses mutexR3; H (priority 5) also uses mutexR3, so
//   ceiling(mutexR3)=5.
//   K2 (priority 1) uses mutexR4, so ceiling(mutexR4)=1.
const char *kPcpNestedJson = R"({
  "graph": {"name": "PcpNested"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["mutexR1", "mutexR2", "mutexR3", "mutexR4"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR3"]},
    {"id": "J", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
     "locks": ["mutexR1", "mutexR2"]},
    {"id": "K", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR3"]},
    {"id": "K2", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR4"]}
  ],
  "edges": []
})";

// Ceiling tie-break fixture:
//   mutexA is held by A1 (priority 1), mutexB by A2 (priority 3). H (priority
//   5) uses both locks, so ceiling(mutexA) = ceiling(mutexB) = 5.
//   J (priority 4) requests free mutexJ. Its system ceiling is 5, so it is
//   ceiling-blocked; the deterministic instance selects the lexicographically
//   smallest lock name ("mutexA") and its holder A1 for inheritance.
const char *kPcpCeilingTieJson = R"({
  "graph": {"name": "PcpCeilingTie"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["mutexA", "mutexB", "mutexJ"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
     "locks": ["mutexA", "mutexB"]},
    {"id": "A1", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "A2", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexB"]},
    {"id": "J", "type": "task", "priority": 4, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexJ"]}
  ],
  "edges": []
})";

// Ceiling computation fixture: mutexA has three users (1, 2, 4); H (priority
// 5) is a higher-priority non-user; mutexH has one user (5); mutexUnused has
// none.
const char *kPcpCeilingsJson = R"({
  "graph": {"name": "PcpCeilings"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["mutexA", "mutexH", "mutexUnused"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexH"]},
    {"id": "A", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "B", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "D", "type": "task", "priority": 4, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]}
  ],
  "edges": []
})";

// Admission-threshold fixture: H (priority 3) and L (priority 1) use mutexA;
// M (2), E (3), K (4) and Z (0) each request an independent free lock.
const char *kPcpAdmissionJson = R"({
  "graph": {"name": "PcpAdmission"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["mutexA", "mutexB", "mutexC", "mutexD", "mutexE"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "M", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexB"]},
    {"id": "E", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexC"]},
    {"id": "K", "type": "task", "priority": 4, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexD"]},
    {"id": "Z", "type": "task", "priority": 0, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexE"]}
  ],
  "edges": []
})";

// Equal-priority branch enumeration under PCP: B1/B2 (priority 5) wait on
// locks held by A1/A2 (priority 1), so both holders inherit 5.
const char *kPcpTieJson = R"({
  "graph": {"name": "PcpTie"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "pcp",
    "shared_locks": ["m1", "m2"]
  },
  "nodes": [
    {"id": "B1", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m1"]},
    {"id": "B2", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m2"]},
    {"id": "A1", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m1"]},
    {"id": "A2", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["m2"]}
  ],
  "edges": []
})";

// Two tasks acquire two locks in opposite orders on separate cores. Both have
// priority 1 and both locks have ceiling 1.
//
//   fixed: a reachable interleaving lets A hold mutex1 and B hold mutex2 at
//          the same time; each then requests the other's lock -> deadlock.
//   pcp:   whichever task first acquires a lock raises the system ceiling to
//          1, so the other task's *first* acquire (base 1 <= 1) is
//          inadmissible. Hold-and-wait cannot form, so the cycle is
//          unreachable.
std::string pcp_deadlock_json(const std::string &policy)
{
    return R"({
    "graph": {"name": "PcpDeadlock"},
    "configuration": {
      "num_cpus": 2,
      "cores_per_cpu": 1,
      "policy": ")" +
           policy + R"(",
      "shared_locks": ["mutex1", "mutex2"],
      "start": [{"task": "A", "tokens": 1}, {"task": "B", "tokens": 1}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
       "locks": ["mutex1", "mutex2"]},
      {"id": "B", "type": "task", "priority": 1, "core": 1,
       "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
       "locks": ["mutex2", "mutex1"]}
    ],
    "edges": []
  })";
}

// ---------------------------------------------------------------------------
// SRP fixtures
// ---------------------------------------------------------------------------

// H (priority 3) and L (priority 1) share mutex1: ceiling(mutex1) = 3.
// Used by the no-inheritance and resume/factory tests.
const char *kSrpDirectJson = R"({
  "graph": {"name": "SrpDirect"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "srp",
    "shared_locks": ["mutex1"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
  ],
  "edges": []
})";

// Start-gate fixture. H(3) and L(1) use mutexA, so ceiling(mutexA) = 3.
// M(2), K(4) and Z(0) have no locks. One token per chain is placed explicitly
// by the tests, so the fixture only fixes priorities and lock usage.
const char *kSrpStartGateJson = R"({
  "graph": {"name": "SrpStartGate"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "srp",
    "shared_locks": ["mutexA"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 3, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "L", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "M", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1]], "locks": []},
    {"id": "K", "type": "task", "priority": 4, "core": 0,
     "time": [[1, 1]], "locks": []},
    {"id": "Z", "type": "task", "priority": 0, "core": 0,
     "time": [[1, 1]], "locks": []}
  ],
  "edges": []
})";

// Ceiling computation fixture (mirrors the PCP one): mutexA has three users
// (1, 2, 4); H (priority 5) is a higher-priority non-user; mutexH has one user
// (5); mutexUnused has none.
const char *kSrpCeilingsJson = R"({
  "graph": {"name": "SrpCeilings"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "srp",
    "shared_locks": ["mutexA", "mutexH", "mutexUnused"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexH"]},
    {"id": "A", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "B", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]},
    {"id": "D", "type": "task", "priority": 4, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexA"]}
  ],
  "edges": []
})";

// Nested-lock fixture (mirrors the PCP one): J(2) uses [mutexR1, mutexR2] and
// can hold R1 while requesting R2; K(1) and H(5) use mutexR3, so
// ceiling(mutexR3) = 5; K2(1) uses mutexR4, so ceiling(mutexR4) = 1.
const char *kSrpNestedJson = R"({
  "graph": {"name": "SrpNested"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "srp",
    "shared_locks": ["mutexR1", "mutexR2", "mutexR3", "mutexR4"]
  },
  "nodes": [
    {"id": "H", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR3"]},
    {"id": "J", "type": "task", "priority": 2, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
     "locks": ["mutexR1", "mutexR2"]},
    {"id": "K", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR3"]},
    {"id": "K2", "type": "task", "priority": 1, "core": 0,
     "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutexR4"]}
  ],
  "edges": []
})";

// Two equal-priority tasks (5) with no locks, both released at t=0.
const char *kSrpTieJson = R"({
  "graph": {"name": "SrpTie"},
  "configuration": {
    "num_cpus": 1,
    "cores_per_cpu": 1,
    "policy": "srp",
    "start": [{"task": "A", "tokens": 1}, {"task": "B", "tokens": 1}]
  },
  "nodes": [
    {"id": "A", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1]], "locks": []},
    {"id": "B", "type": "task", "priority": 5, "core": 0,
     "time": [[1, 1], [1, 1]], "locks": []}
  ],
  "edges": []
})";

// Opposite-order two-lock acquisition on ONE core.
//
//   A starts at t=0, acquires mutex1 at t=1 and holds it while executing a
//   long second segment.
//   B is one-shot released at t=2 by a zero-time high-priority trigger D, so
//   the reachable state space stays finite (a periodic B would grow without
//   bound and truncate the SCG). B would acquire mutex2 at t=3, then request
//   mutex1 at t=4. A requests mutex2 at t=11 while still holding mutex1.
//
//   fixed: B may start at t=2 (it ties A's segment on the single core),
//          producing hold-and-wait and a reachable deadlock.
//   srp:   A already holds mutex1 (ceiling 1) when B is released, so B's
//          get_core is inadmissible (priority 1 <= system ceiling 1) until A
//          finishes; B starts only after every lock is released. A acquires
//          the still-free mutex2 and completes, so no deadlock state exists.
std::string srp_deadlock_json(const std::string &policy)
{
    return R"({
    "graph": {"name": "SrpDeadlock"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": ")" +
           policy + R"(",
      "shared_locks": ["mutex1", "mutex2"],
      "start": [{"task": "A", "tokens": 1}, {"task": "D", "tokens": 1}]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [10, 10], [1, 1], [1, 1], [1, 1]],
       "locks": ["mutex1", "mutex2"]},
      {"id": "B", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1], [1, 1], [1, 1]],
       "locks": ["mutex2", "mutex1"]},
      {"id": "D", "type": "task", "priority": 5, "core": 0,
       "time": [[0, 0]]}
    ],
    "edges": [{"source": "D", "target": "B", "label": "2"}]
  })";
}

// Test double: drops one transition and overrides one transition's priority.
class TestFiringRule : public ISchedulerRule
{
  public:
    TestFiringRule(std::size_t filtered, std::size_t boosted, int boosted_priority)
        : filtered_(filtered), boosted_(boosted), boosted_priority_(boosted_priority)
    {
    }

    bool admissible(const PolicyContext & /*context*/, std::size_t transition) const override
    {
        return transition != filtered_;
    }

    int effective_priority(const PolicyContext &context, std::size_t transition) const override
    {
        if (transition == boosted_)
        {
            return boosted_priority_;
        }
        return context.net.transition(TransitionId{transition}).priority;
    }

    PreemptionMode preemption_mode() const override
    {
        return PreemptionMode::Resume;
    }

  private:
    std::size_t filtered_;
    std::size_t boosted_;
    int boosted_priority_;
};

} // namespace

// ---------------------------------------------------------------------------
// 1. RM priority groups
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, RmPrioritiesFollowPeriods)
{
    const tdg::Graph tdg = parse_tdg(R"({
    "graph": {"name": "RmGroups"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "rm",
      "periodic": [
        {"task": "A", "period": 20},
        {"task": "B", "period": 10},
        {"task": "C", "period": 5},
        {"task": "D", "period": 10}
      ]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 900, "core": 0, "time": [[1, 1]], "locks": []},
      {"id": "B", "type": "task", "priority": 0, "core": 0, "time": [[1, 1]], "locks": []},
      {"id": "C", "type": "task", "priority": 0, "core": 0, "time": [[1, 1]], "locks": []},
      {"id": "D", "type": "task", "priority": 0, "core": 0, "time": [[1, 1]], "locks": []},
      {"id": "E", "type": "task", "priority": 42, "core": 0, "time": [[1, 1]], "locks": []}
    ],
    "edges": []
  })");

    const auto priorities = ptpn::lower::compute_effective_priorities(tdg);
    ASSERT_EQ(priorities.size(), 5u);

    // Shorter period -> strictly higher priority; equal periods tie.
    EXPECT_GT(priorities.at("C"), priorities.at("B"));
    EXPECT_GT(priorities.at("B"), priorities.at("A"));
    EXPECT_EQ(priorities.at("B"), priorities.at("D"));

    // Aperiodic tasks get the lowest priority; explicit input priorities are
    // ignored.
    EXPECT_EQ(priorities.at("E"), 0);
    EXPECT_NE(priorities.at("A"), 900);

    // resolve_policy_priorities updates every task in the returned copy.
    const tdg::Graph applied = ptpn::lower::resolve_policy_priorities(tdg);
    for (const auto &task : applied.tasks)
    {
        EXPECT_EQ(task.priority, priorities.at(task.name)) << task.name;
    }
}

// ---------------------------------------------------------------------------
// 2. DM priority groups
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, DmPrioritiesFollowDeadlinesThenPeriods)
{
    const tdg::Graph tdg = parse_tdg(R"({
    "graph": {"name": "DmGroups"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "dm",
      "periodic": [
        {"task": "A", "period": 100},
        {"task": "B", "period": 90},
        {"task": "C", "period": 80},
        {"task": "D", "period": 5},
        {"task": "F", "period": 2}
      ]
    },
    "nodes": [
      {"id": "A", "type": "task", "priority": 0, "core": 0, "deadline": 8,
       "time": [[1, 1]], "locks": []},
      {"id": "B", "type": "task", "priority": 0, "core": 0, "deadline": 4,
       "time": [[1, 1]], "locks": []},
      {"id": "C", "type": "task", "priority": 0, "core": 0, "deadline": 2,
       "time": [[1, 1]], "locks": []},
      {"id": "D", "type": "task", "priority": 0, "core": 0, "time": [[1, 1]], "locks": []},
      {"id": "F", "type": "task", "priority": 0, "core": 0, "deadline": 50,
       "time": [[1, 1]], "locks": []},
      {"id": "E", "type": "task", "priority": 7, "core": 0, "time": [[1, 1]], "locks": []}
    ],
    "edges": []
  })");

    const auto priorities = ptpn::lower::compute_effective_priorities(tdg);
    ASSERT_EQ(priorities.size(), 6u);

    // Explicit deadlines (2 < 4 < 8) outrank periods.
    EXPECT_GT(priorities.at("C"), priorities.at("B"));
    EXPECT_GT(priorities.at("B"), priorities.at("A"));

    // D has no deadline and falls back to its period (5).
    EXPECT_GT(priorities.at("D"), priorities.at("A"));

    // F has a very short period but a long deadline (50): DM uses the deadline,
    // so F ranks below every task with a shorter key.
    EXPECT_LT(priorities.at("F"), priorities.at("A"));
    EXPECT_LT(priorities.at("F"), priorities.at("D"));

    // Neither period nor deadline -> lowest priority; explicit priority ignored.
    EXPECT_EQ(priorities.at("E"), 0);
    EXPECT_NE(priorities.at("A"), 0);
}

// ---------------------------------------------------------------------------
// 3. Equivalence with explicit fixed priorities
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, RmMatchesFixedWithEquivalentPriorities)
{
    const tdg::Graph rm_tdg = parse_tdg(kRmEquivalenceJson);
    const tdg::Graph fixed_tdg = parse_tdg(kRmEquivalentFixedJson);
    const LoweredSystem rm_sys = lower(rm_tdg);
    const LoweredSystem fixed_sys = lower(fixed_tdg);

    ASSERT_EQ(rm_sys.net.num_places(), fixed_sys.net.num_places());
    ASSERT_EQ(rm_sys.net.num_transitions(), fixed_sys.net.num_transitions());
    for (std::size_t t = 0; t < rm_sys.net.num_transitions(); ++t)
    {
        const auto &rm_t = rm_sys.net.transition(TransitionId{t});
        const auto &fixed_t = fixed_sys.net.transition(TransitionId{t});
        ASSERT_EQ(rm_t.name, fixed_t.name);
        EXPECT_EQ(rm_t.priority, fixed_t.priority) << rm_t.name;
    }

    const auto rm_report = analyze(rm_sys);
    const auto fixed_report = analyze(fixed_sys);
    EXPECT_EQ(rm_report.states, fixed_report.states);
    EXPECT_EQ(rm_report.transitions, fixed_report.transitions);
    EXPECT_GT(rm_report.states, 1u);

    for (const std::string name : {"H", "M", "L"})
    {
        const auto &rm_task = task_metrics(rm_report, name);
        const auto &fixed_task = task_metrics(fixed_report, name);
        EXPECT_TRUE(rm_task.observed) << name;
        EXPECT_TRUE(fixed_task.observed) << name;
        EXPECT_EQ(rm_task.priority, fixed_task.priority) << name;
        EXPECT_EQ(rm_task.wcrt.infinite, fixed_task.wcrt.infinite) << name;
        EXPECT_EQ(rm_task.wcrt.value, fixed_task.wcrt.value) << name;
    }
}

TEST(SchedulingPolicyTest, DmMatchesFixedWithEquivalentPriorities)
{
    const tdg::Graph dm_tdg = parse_tdg(kDmEquivalenceJson);
    const tdg::Graph fixed_tdg = parse_tdg(kDmEquivalentFixedJson);
    const LoweredSystem dm_sys = lower(dm_tdg);
    const LoweredSystem fixed_sys = lower(fixed_tdg);

    ASSERT_EQ(dm_sys.net.num_places(), fixed_sys.net.num_places());
    ASSERT_EQ(dm_sys.net.num_transitions(), fixed_sys.net.num_transitions());
    for (std::size_t t = 0; t < dm_sys.net.num_transitions(); ++t)
    {
        const auto &dm_t = dm_sys.net.transition(TransitionId{t});
        const auto &fixed_t = fixed_sys.net.transition(TransitionId{t});
        ASSERT_EQ(dm_t.name, fixed_t.name);
        EXPECT_EQ(dm_t.priority, fixed_t.priority) << dm_t.name;
    }

    const auto dm_report = analyze(dm_sys);
    const auto fixed_report = analyze(fixed_sys);
    EXPECT_EQ(dm_report.states, fixed_report.states);
    EXPECT_EQ(dm_report.transitions, fixed_report.transitions);
    EXPECT_GT(dm_report.states, 1u);

    for (const std::string name : {"H", "M", "L"})
    {
        const auto &dm_task = task_metrics(dm_report, name);
        const auto &fixed_task = task_metrics(fixed_report, name);
        EXPECT_TRUE(dm_task.observed) << name;
        EXPECT_TRUE(fixed_task.observed) << name;
        EXPECT_EQ(dm_task.priority, fixed_task.priority) << name;
        EXPECT_EQ(dm_task.wcrt.infinite, fixed_task.wcrt.infinite) << name;
        EXPECT_EQ(dm_task.wcrt.value, fixed_task.wcrt.value) << name;
    }
}

// ---------------------------------------------------------------------------
// 4. Default fixed rule
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, FixedRuleIsStaticAndResumes)
{
    NetBuilder builder;
    builder.add_transition("low", TimeInterval(0, 1), 1, 0, false);
    builder.add_transition("high", TimeInterval(0, 1), 9, 0, false);
    const Net net = builder.build();

    auto rule = make_scheduler_rule(SchedulePolicy::Fixed, net);
    ASSERT_NE(rule, nullptr);
    const PolicyContext context{net, nullptr};
    EXPECT_EQ(rule->effective_priority(context, 0), 1);
    EXPECT_EQ(rule->effective_priority(context, 1), 9);
    EXPECT_TRUE(rule->admissible(context, 0));
    EXPECT_EQ(rule->preemption_mode(), PreemptionMode::Resume);
}

TEST(SchedulingPolicyTest, PolicyPreemptionModesMatchCurrentCoverage)
{
    NetBuilder builder;
    const Net net = builder.build();
    const LoweringTrace empty_trace;
    const PolicyContext context{net, nullptr};
    EXPECT_EQ(make_scheduler_rule(SchedulePolicy::FixedResume, net)->preemption_mode(), PreemptionMode::Resume);
    EXPECT_EQ(make_scheduler_rule(SchedulePolicy::Rm, net)->preemption_mode(), PreemptionMode::Resume);
    EXPECT_EQ(make_scheduler_rule(SchedulePolicy::Dm, net)->preemption_mode(), PreemptionMode::Resume);
    EXPECT_EQ(make_scheduler_rule(SchedulePolicy::FixedRestart, net)->preemption_mode(), PreemptionMode::Restart);

    // PIP is analyzed dynamically and uses resume-style preemption.
    auto pip_rule = make_scheduler_rule(SchedulePolicy::Pip, net, &empty_trace);
    ASSERT_NE(pip_rule, nullptr);
    EXPECT_NE(dynamic_cast<PipRule *>(pip_rule.get()), nullptr);
    EXPECT_EQ(pip_rule->preemption_mode(), PreemptionMode::Resume);
    EXPECT_TRUE(pip_rule->admissible(context, 0));
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Pip));

    // PCP is analyzed dynamically (static lock ceilings + marking-based
    // inheritance) and also uses resume-style preemption.
    auto pcp_rule = make_scheduler_rule(SchedulePolicy::Pcp, net, &empty_trace);
    ASSERT_NE(pcp_rule, nullptr);
    EXPECT_NE(dynamic_cast<PcpRule *>(pcp_rule.get()), nullptr);
    EXPECT_EQ(pcp_rule->preemption_mode(), PreemptionMode::Resume);
    EXPECT_TRUE(pcp_rule->admissible(context, 0));
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Pcp));

    // SRP is analyzed dynamically (ceiling-gated start) and also uses
    // resume-style preemption.
    auto srp_rule = make_scheduler_rule(SchedulePolicy::Srp, net, &empty_trace);
    ASSERT_NE(srp_rule, nullptr);
    EXPECT_NE(dynamic_cast<SrpRule *>(srp_rule.get()), nullptr);
    EXPECT_EQ(srp_rule->preemption_mode(), PreemptionMode::Resume);
    EXPECT_TRUE(srp_rule->admissible(context, 0));
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Srp));

    // EDF is analyzed dynamically through explicit release clocks and
    // deadline-order branches; it uses resume-style preemption but no scalar
    // static priority.
    auto edf_rule = make_scheduler_rule(SchedulePolicy::Edf, net, &empty_trace);
    ASSERT_NE(edf_rule, nullptr);
    EXPECT_NE(dynamic_cast<EdfRule *>(edf_rule.get()), nullptr);
    EXPECT_EQ(edf_rule->preemption_mode(), PreemptionMode::Resume);
    EXPECT_TRUE(edf_rule->admissible(context, 0));
    EXPECT_TRUE(edf_rule->uses_release_clocks());
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Edf));

    // FIFO is analyzed dynamically through explicit release clocks and
    // arrival-order branches. It is strictly non-preemptive, so it is not a
    // resume policy and has no scalar static priority.
    auto fifo_rule = make_scheduler_rule(SchedulePolicy::Fifo, net, &empty_trace);
    ASSERT_NE(fifo_rule, nullptr);
    EXPECT_NE(dynamic_cast<FifoRule *>(fifo_rule.get()), nullptr);
    EXPECT_EQ(fifo_rule->preemption_mode(), PreemptionMode::NonPreemptive);
    EXPECT_TRUE(fifo_rule->admissible(context, 0));
    EXPECT_TRUE(fifo_rule->uses_release_clocks());
    EXPECT_THROW(fifo_rule->effective_priority(context, 0), std::logic_error);
    EXPECT_FALSE(tdg::is_resume_policy(SchedulePolicy::Fifo));

    // LLF is implemented as Event-driven LLF: explicit laxity clocks and
    // maximum-chi branches, with resume preemption. It has no scalar priority.
    auto llf_rule = make_scheduler_rule(SchedulePolicy::Llf, net, &empty_trace);
    ASSERT_NE(llf_rule, nullptr);
    EXPECT_NE(dynamic_cast<LlfRule *>(llf_rule.get()), nullptr);
    EXPECT_EQ(llf_rule->preemption_mode(), PreemptionMode::Resume);
    EXPECT_TRUE(llf_rule->admissible(context, 0));
    EXPECT_TRUE(llf_rule->uses_laxity_clocks());
    EXPECT_FALSE(llf_rule->uses_release_clocks());
    EXPECT_TRUE(llf_rule->uses_job_clocks());
    EXPECT_THROW(llf_rule->effective_priority(context, 0), std::logic_error);
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Llf));
}

// ---------------------------------------------------------------------------
// 5. Generic branch enumeration honors the rule
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, PriorityBranchesUseRuleAdmissibilityAndPriorities)
{
    NetBuilder builder;
    // t0=5, t1=7, t2=7, t3=1 on one real core (capacity defaults to 1).
    builder.add_transition("t0", TimeInterval(0, 1), 5, 0, false);
    builder.add_transition("t1", TimeInterval(0, 1), 7, 0, false);
    builder.add_transition("t2", TimeInterval(0, 1), 7, 0, false);
    builder.add_transition("t3", TimeInterval(0, 1), 1, 0, false);
    const Net net = builder.build();

    const PolicyContext context{net, nullptr};
    const TransitionSet enabled = {0, 1, 2, 3};

    // Static rule: t1 and t2 tie at the top -> both tie resolutions enumerated.
    auto static_rule = make_scheduler_rule(SchedulePolicy::Fixed, net);
    const auto static_branches = ptpn::engine::priority_branches(enabled, net, *static_rule, context);
    ASSERT_EQ(static_branches.size(), 2u);
    EXPECT_EQ(static_branches[0], (TransitionSet{1}));
    EXPECT_EQ(static_branches[1], (TransitionSet{2}));

    // Custom rule: filter t1 out and boost t0 from 5 to 7. t0 and t2 now tie;
    // t1 must not appear even though its static priority was maximal.
    const TestFiringRule custom_rule(/*filtered=*/1, /*boosted=*/0, /*boosted_priority=*/7);
    const auto custom_branches = ptpn::engine::priority_branches(enabled, net, custom_rule, context);
    ASSERT_EQ(custom_branches.size(), 2u);
    EXPECT_EQ(custom_branches[0], (TransitionSet{0}));
    EXPECT_EQ(custom_branches[1], (TransitionSet{2}));

    for (const auto &branch : custom_branches)
    {
        EXPECT_EQ(std::find(branch.begin(), branch.end(), 1u), branch.end());
    }
}

TEST(SchedulingPolicyTest, PriorityBranchesEnumerateControlCoreMaximalSet)
{
    NetBuilder builder;
    builder.add_transition("c0", TimeInterval(0, 1), 5, -1, false);
    builder.add_transition("c1", TimeInterval(0, 1), 5, -1, false);
    builder.add_transition("c2", TimeInterval(0, 1), 1, -1, false);
    const Net net = builder.build();

    auto rule = make_scheduler_rule(SchedulePolicy::Fixed, net);
    const PolicyContext context{net, nullptr};
    const auto branches = ptpn::engine::priority_branches({0, 1, 2}, net, *rule, context);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches.front(), (TransitionSet{0, 1}));
}

// ---------------------------------------------------------------------------
// 6. RM/DM lowering: resume resources and computed TaskTrace priorities
// ---------------------------------------------------------------------------

TEST(SchedulingPolicyTest, RmLoweringUsesResumeResourcesAndComputedPriorities)
{
    tdg::Graph tdg = parse_tdg(kRmEquivalenceJson);
    const LoweredSystem sys = lower(tdg);

    EXPECT_EQ(sys.trace.policy, SchedulePolicy::Rm);

    // Resume-style lowering: no structural core resource places, and execution
    // segments are suspendable.
    EXPECT_EQ(find_place(sys.net, "core0"), SIZE_MAX);
    const std::size_t h_exec = find_transition(sys.net, "Hexec");
    ASSERT_NE(h_exec, SIZE_MAX);
    EXPECT_TRUE(sys.net.transition(TransitionId{h_exec}).suspendable);

    ASSERT_NE(sys.trace.find_task("H"), nullptr);
    ASSERT_NE(sys.trace.find_task("M"), nullptr);
    ASSERT_NE(sys.trace.find_task("L"), nullptr);
    EXPECT_EQ(sys.trace.find_task("H")->priority, 3);
    EXPECT_EQ(sys.trace.find_task("M")->priority, 2);
    EXPECT_EQ(sys.trace.find_task("L")->priority, 1);

    // Lowering must not mutate the caller's TDG (priorities stay as supplied).
    const auto *h_task = tdg.find_task("H");
    ASSERT_NE(h_task, nullptr);
    EXPECT_EQ(h_task->priority, 0);
}

TEST(SchedulingPolicyTest, DmLoweringUsesResumeResourcesAndComputedPriorities)
{
    const std::string dm_json = R"({
    "graph": {"name": "DmLowering"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "dm",
      "periodic": [
        {"task": "H", "period": 20},
        {"task": "M", "period": 10},
        {"task": "L", "period": 5}
      ]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 99, "core": 0, "deadline": 2,
       "time": [[1, 1]], "locks": []},
      {"id": "M", "type": "task", "priority": 99, "core": 0, "deadline": 4,
       "time": [[1, 1]], "locks": []},
      {"id": "L", "type": "task", "priority": 99, "core": 0,
       "time": [[1, 1]], "locks": []}
    ],
    "edges": []
  })";

    const tdg::Graph tdg = parse_tdg(dm_json);
    const LoweredSystem sys = lower(tdg);

    EXPECT_EQ(sys.trace.policy, SchedulePolicy::Dm);
    EXPECT_EQ(find_place(sys.net, "core0"), SIZE_MAX);
    const std::size_t l_exec = find_transition(sys.net, "Lexec");
    ASSERT_NE(l_exec, SIZE_MAX);
    EXPECT_TRUE(sys.net.transition(TransitionId{l_exec}).suspendable);

    ASSERT_NE(sys.trace.find_task("H"), nullptr);
    ASSERT_NE(sys.trace.find_task("M"), nullptr);
    ASSERT_NE(sys.trace.find_task("L"), nullptr);
    EXPECT_EQ(sys.trace.find_task("H")->priority, 3);
    EXPECT_EQ(sys.trace.find_task("M")->priority, 2);
    EXPECT_EQ(sys.trace.find_task("L")->priority, 1);
}

// ---------------------------------------------------------------------------
// 7. PIP: dynamic priority inheritance
// ---------------------------------------------------------------------------

TEST(PipPolicyTest, PriorityInheritanceReducesHighPriorityWcrt)
{
    const tdg::Graph fixed_tdg = parse_tdg(pip_inversion_json("fixed"));
    const tdg::Graph pip_tdg = parse_tdg(pip_inversion_json("pip"));
    const LoweredSystem fixed_sys = lower(fixed_tdg);
    const LoweredSystem pip_sys = lower(pip_tdg);

    ASSERT_EQ(fixed_sys.trace.policy, SchedulePolicy::Fixed);
    ASSERT_EQ(pip_sys.trace.policy, SchedulePolicy::Pip);

    const auto fixed_report = analyze(fixed_sys);
    const auto pip_report = analyze(pip_sys);

    const auto &fixed_h = task_metrics(fixed_report, "H");
    const auto &pip_h = task_metrics(pip_report, "H");
    EXPECT_TRUE(fixed_h.observed);
    EXPECT_TRUE(pip_h.observed);
    ASSERT_FALSE(fixed_h.wcrt.infinite);
    ASSERT_FALSE(pip_h.wcrt.infinite);

    // L inherits H's priority while H waits on the mutex, so M cannot preempt
    // L's critical section and H finishes earlier.
    EXPECT_GT(fixed_h.wcrt.value, pip_h.wcrt.value);
    EXPECT_EQ(fixed_h.wcrt.value, 10);
    EXPECT_EQ(pip_h.wcrt.value, 8);

    // Both policies keep the medium-priority task schedulable and observed.
    EXPECT_TRUE(task_metrics(fixed_report, "M").observed);
    EXPECT_TRUE(task_metrics(pip_report, "M").observed);
}

TEST(PipPolicyTest, EffectivePriorityFollowsMarkingAndReverts)
{
    const LoweredSystem sys = lower(parse_tdg(kPipDirectJson));
    const PipRule rule(sys.net, sys.trace);

    const std::size_t acquire = kLockAcquireBase;
    const std::size_t l_hold = chain_place(sys, "L", acquire + 1);
    const std::size_t h_pre = chain_place(sys, "H", acquire - 1);
    const std::size_t l_crit = chain_transition(sys, "L", acquire + 2);
    const std::size_t h_acquire = chain_transition(sys, "H", acquire);
    const std::size_t l_consume = find_transition(sys.net, "L_consume");
    const std::size_t lock = sys.trace.lock_places.at("mutex1").index();
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(h_pre, SIZE_MAX);
    ASSERT_NE(l_crit, SIZE_MAX);
    ASSERT_NE(h_acquire, SIZE_MAX);
    ASSERT_NE(l_consume, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1; // L holds mutex1
    state.marking[h_pre] = 1;  // H waits on the (empty) lock place
    const PolicyContext context{sys.net, &state};

    // H (base 3) waits for L's lock: L's inherited effective priority is 3.
    EXPECT_EQ(rule.effective_priority(context, l_crit), 3);
    EXPECT_EQ(rule.effective_priority(context, h_acquire), 3);

    // Reversion: once the lock is free again, H is no longer blocked and L
    // returns to its base priority.
    state.marking[lock] = 1;
    EXPECT_EQ(rule.effective_priority(context, l_crit), 1);

    // No waiter at all: still the base priority.
    state.marking[lock] = 0;
    state.marking[h_pre] = 0;
    EXPECT_EQ(rule.effective_priority(context, l_crit), 1);
    EXPECT_EQ(rule.effective_priority(context, h_acquire), 3);

    // Control transitions keep their static priority (0 for consume).
    EXPECT_EQ(rule.effective_priority(context, l_consume), 0);
}

TEST(PipPolicyTest, TransitiveInheritancePropagatesThroughHolderChain)
{
    const LoweredSystem sys = lower(parse_tdg(kPipNestedJson));
    const PipRule rule(sys.net, sys.trace);

    const std::size_t acquire = kLockAcquireBase;
    const std::size_t stride = kLockStride;
    const std::size_t l_hold1 = chain_place(sys, "L", acquire + 1);
    const std::size_t h_pre2 = chain_place(sys, "H", acquire - 1);
    const std::size_t m_hold2 = chain_place(sys, "M", acquire + 1);
    const std::size_t m_pre1 = chain_place(sys, "M", acquire + stride - 1);
    const std::size_t m_acquire1 = chain_transition(sys, "M", acquire + stride);
    const std::size_t l_crit = chain_transition(sys, "L", acquire + 2);

    ASSERT_NE(l_hold1, SIZE_MAX);
    ASSERT_NE(h_pre2, SIZE_MAX);
    ASSERT_NE(m_hold2, SIZE_MAX);
    ASSERT_NE(m_pre1, SIZE_MAX);
    ASSERT_NE(m_acquire1, SIZE_MAX);
    ASSERT_NE(l_crit, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold1] = 1;
    state.marking[m_pre1] = 1;
    state.marking[h_pre2] = 1;
    const PolicyContext context{sys.net, &state};

    // M's first hold place is empty; ownership comes from the token range.
    EXPECT_EQ(state.marking[m_hold2], 0);

    // H (3) waits for lock2 held by M -> M inherits 3; M waits for lock1
    // held by L -> L inherits M's effective priority 3.
    EXPECT_EQ(rule.effective_priority(context, m_acquire1), 3);
    EXPECT_EQ(rule.effective_priority(context, l_crit), 3);

    // With H no longer waiting, inheritance still propagates one hop:
    // M waits for L, so L inherits M's base priority 2 (not H's 3).
    state.marking[h_pre2] = 0;
    EXPECT_EQ(rule.effective_priority(context, m_acquire1), 2);
    EXPECT_EQ(rule.effective_priority(context, l_crit), 2);

    // Move M's token back to its first hold place: M still owns lock2 but no
    // longer waits, so L returns to its base priority.
    state.marking[m_pre1] = 0;
    state.marking[m_hold2] = 1;
    EXPECT_EQ(rule.effective_priority(context, m_acquire1), 2);
    EXPECT_EQ(rule.effective_priority(context, l_crit), 1);
}

TEST(PipPolicyTest, MultiLockRangeOwnershipCoversWholeCriticalSection)
{
    const LoweredSystem sys = lower(parse_tdg(kPipNestedJson));
    const PipRule rule(sys.net, sys.trace);

    const std::size_t acquire = kLockAcquireBase;
    const std::size_t stride = kLockStride;
    const std::size_t m_chain_length = chain_size(sys, "M");
    const std::size_t release0 = m_chain_length - kLockReleaseSuffix;

    const std::size_t h_pre2 = chain_place(sys, "H", acquire - 1);
    const std::size_t l_hold1 = chain_place(sys, "L", acquire + 1);
    const std::size_t m_hold2 = chain_place(sys, "M", acquire + 1);
    const std::size_t m_waiting1 = chain_place(sys, "M", acquire + stride - 1);
    const std::size_t m_before_release = chain_place(sys, "M", release0 - 1);
    const std::size_t m_after_release = chain_place(sys, "M", release0 + 1);
    const std::size_t m_probe = chain_transition(sys, "M", acquire + 2);
    const std::size_t l_probe = chain_transition(sys, "L", acquire + 2);

    ASSERT_NE(h_pre2, SIZE_MAX);
    ASSERT_NE(l_hold1, SIZE_MAX);
    ASSERT_NE(m_hold2, SIZE_MAX);
    ASSERT_NE(m_waiting1, SIZE_MAX);
    ASSERT_NE(m_before_release, SIZE_MAX);
    ASSERT_NE(m_after_release, SIZE_MAX);
    ASSERT_NE(m_probe, SIZE_MAX);
    ASSERT_NE(l_probe, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[h_pre2] = 1;  // H waits for lock2
    state.marking[l_hold1] = 1; // L holds lock1

    state.marking[m_waiting1] = 1;
    EXPECT_EQ(state.marking[m_hold2], 0);
    const PolicyContext context{sys.net, &state};
    EXPECT_EQ(rule.effective_priority(context, m_probe), 3);
    EXPECT_EQ(rule.effective_priority(context, l_probe), 3);

    state.marking[m_waiting1] = 0;
    state.marking[m_before_release] = 1;
    EXPECT_EQ(rule.effective_priority(context, m_probe), 3);
    EXPECT_EQ(rule.effective_priority(context, l_probe), 1);

    state.marking[m_before_release] = 0;
    state.marking[m_after_release] = 1;
    EXPECT_EQ(rule.effective_priority(context, m_probe), 2);
    EXPECT_EQ(rule.effective_priority(context, l_probe), 1);
}

TEST(PipPolicyTest, LoweringRejectsPipWithTaskPlaceCapacityAboveOne)
{
    const tdg::Graph tdg = parse_tdg(kPipCapacityTwoJson);
    try
    {
        lower(tdg);
        FAIL() << "expected lowering to reject task_place_capacity > 1 for pip";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("task_place_capacity"), std::string::npos);
    }

    // The default capacity of 1 remains accepted.
    EXPECT_NO_THROW(lower(parse_tdg(kPipDirectJson)));
}

TEST(PipPolicyTest, LoweringRejectsMultipleInitialJobs)
{
    const std::string json = R"({
    "graph": {"name": "PipStartTokens"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "pip",
      "start": [{"task": "H", "tokens": 2}],
      "shared_locks": ["mutex1"]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
    try
    {
        lower(parse_tdg(json));
        FAIL() << "expected lowering to reject multiple initial PIP jobs";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("one initial job"), std::string::npos);
    }
}

TEST(PipPolicyTest, EqualInheritedPrioritiesEnumerateBothBranches)
{
    const LoweredSystem sys = lower(parse_tdg(kPipTieJson));
    const PipRule rule(sys.net, sys.trace);

    const std::size_t acquire = kLockAcquireBase;
    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    // A1/A2 each hold one lock; B1/B2 wait for the respective lock.
    state.marking[chain_place(sys, "A1", acquire + 1)] = 1;
    state.marking[chain_place(sys, "A2", acquire + 1)] = 1;
    state.marking[chain_place(sys, "B1", acquire - 1)] = 1;
    state.marking[chain_place(sys, "B2", acquire - 1)] = 1;
    const PolicyContext context{sys.net, &state};

    const std::size_t a1_crit = chain_transition(sys, "A1", acquire + 2);
    const std::size_t a2_crit = chain_transition(sys, "A2", acquire + 2);
    ASSERT_NE(a1_crit, SIZE_MAX);
    ASSERT_NE(a2_crit, SIZE_MAX);
    EXPECT_EQ(rule.effective_priority(context, a1_crit), 5);
    EXPECT_EQ(rule.effective_priority(context, a2_crit), 5);

    const auto branches = ptpn::engine::priority_branches({a1_crit, a2_crit}, sys.net, rule, context);
    ASSERT_EQ(branches.size(), 2u);
    EXPECT_EQ(branches[0], (TransitionSet{std::min(a1_crit, a2_crit)}));
    EXPECT_EQ(branches[1], (TransitionSet{std::max(a1_crit, a2_crit)}));
}

TEST(PipPolicyTest, AmbiguousChainsAndMultipleHoldersFallBackToBase)
{
    const LoweredSystem direct = lower(parse_tdg(kPipDirectJson));
    const PipRule direct_rule(direct.net, direct.trace);
    const std::size_t acquire = kLockAcquireBase;
    const std::size_t h_entry = chain_place(direct, "H", 0);
    StateClass state;
    state.marking.assign(direct.net.num_places(), 0);
    state.marking[chain_place(direct, "L", acquire + 1)] = 1;
    state.marking[chain_place(direct, "H", acquire - 1)] = 1;
    state.marking[h_entry] = 1; // second in-flight job token
    const PolicyContext direct_context{direct.net, &state};
    EXPECT_EQ(direct_rule.effective_priority(direct_context, chain_transition(direct, "L", acquire + 2)), 1);
    EXPECT_EQ(direct_rule.effective_priority(direct_context, chain_transition(direct, "H", acquire)), 3);

    const LoweredSystem two = lower(parse_tdg(kPipTwoHoldersJson));
    const PipRule two_rule(two.net, two.trace);
    StateClass two_state;
    two_state.marking.assign(two.net.num_places(), 0);
    two_state.marking[chain_place(two, "A", acquire + 1)] = 1;
    two_state.marking[chain_place(two, "B", acquire + 1)] = 1;
    two_state.marking[chain_place(two, "H", acquire - 1)] = 1;
    const PolicyContext two_context{two.net, &two_state};
    EXPECT_EQ(two_rule.effective_priority(two_context, chain_transition(two, "A", acquire + 2)), 1);
    EXPECT_EQ(two_rule.effective_priority(two_context, chain_transition(two, "B", acquire + 2)), 2);
    EXPECT_EQ(two_rule.effective_priority(two_context, chain_transition(two, "H", acquire)), 3);
}

TEST(PipPolicyTest, PipUsesResumeLoweringAndNetAwareRule)
{
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Pip));

    const LoweredSystem sys = lower(parse_tdg(kPipDirectJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Pip);

    // Resume-style lowering: no structural core place, suspendable execution
    // segments.
    EXPECT_EQ(find_place(sys.net, "core0"), SIZE_MAX);
    const std::size_t h_exec = find_transition(sys.net, "H_exec_2");
    ASSERT_NE(h_exec, SIZE_MAX);
    EXPECT_TRUE(sys.net.transition(TransitionId{h_exec}).suspendable);

    auto net_rule = make_scheduler_rule(SchedulePolicy::Pip, sys.net, &sys.trace);
    const PipRule direct_rule(sys.net, sys.trace);
    ASSERT_NE(dynamic_cast<PipRule *>(net_rule.get()), nullptr);
    EXPECT_EQ(net_rule->preemption_mode(), PreemptionMode::Resume);

    const std::size_t acquire = kLockAcquireBase;
    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[chain_place(sys, "L", acquire + 1)] = 1;
    state.marking[chain_place(sys, "H", acquire - 1)] = 1;
    const PolicyContext context{sys.net, &state};
    const std::size_t l_crit = chain_transition(sys, "L", acquire + 2);
    EXPECT_EQ(net_rule->effective_priority(context, l_crit), 3);
    EXPECT_EQ(direct_rule.effective_priority(context, l_crit), 3);
}

// ---------------------------------------------------------------------------
// 8. PCP: static lock ceilings + ceiling blocking + inheritance
// ---------------------------------------------------------------------------

namespace
{
constexpr std::size_t kPcpAcquire = kLockAcquireBase;
} // namespace

TEST(PcpPolicyTest, CeilingBlockingPreventsMediumPriorityPreemption)
{
    const LoweredSystem fixed_sys = lower(parse_tdg(pcp_ceiling_json("fixed")));
    const LoweredSystem pip_sys = lower(parse_tdg(pcp_ceiling_json("pip")));
    const LoweredSystem pcp_sys = lower(parse_tdg(pcp_ceiling_json("pcp")));
    ASSERT_EQ(fixed_sys.trace.policy, SchedulePolicy::Fixed);
    ASSERT_EQ(pip_sys.trace.policy, SchedulePolicy::Pip);
    ASSERT_EQ(pcp_sys.trace.policy, SchedulePolicy::Pcp);

    const auto fixed_report = analyze(fixed_sys);
    const auto pip_report = analyze(pip_sys);
    const auto pcp_report = analyze(pcp_sys);

    const auto &fixed_h = task_metrics(fixed_report, "H");
    const auto &pip_h = task_metrics(pip_report, "H");
    const auto &pcp_h = task_metrics(pcp_report, "H");
    ASSERT_TRUE(fixed_h.observed);
    ASSERT_TRUE(pip_h.observed);
    ASSERT_TRUE(pcp_h.observed);
    ASSERT_FALSE(fixed_h.wcrt.infinite);
    ASSERT_FALSE(pip_h.wcrt.infinite);
    ASSERT_FALSE(pcp_h.wcrt.infinite);

    // M (priority 2) wants free mutexB while L (priority 1) holds mutexA, whose
    // ceiling is 3 (H). Under fixed/PIP, M acquires and preempts L, delaying
    // H's first job. Under PCP the acquire is inadmissible while the system
    // ceiling is 3, so L keeps running and H finishes earlier.
    EXPECT_GT(fixed_h.wcrt.value, pcp_h.wcrt.value);
    EXPECT_GT(pip_h.wcrt.value, pcp_h.wcrt.value);
    EXPECT_EQ(fixed_h.wcrt.value, 15);
    EXPECT_EQ(pip_h.wcrt.value, 15);
    EXPECT_EQ(pcp_h.wcrt.value, 13);

    // The medium task still executes under PCP, just later.
    EXPECT_TRUE(task_metrics(pcp_report, "M").observed);
}

TEST(PcpPolicyTest, DirectBlockingInheritsAndReverts)
{
    // End-to-end: M has no locks, so PCP reduces to direct blocking like PIP.
    const auto fixed_report = analyze(lower(parse_tdg(pip_inversion_json("fixed"))));
    const auto pcp_report = analyze(lower(parse_tdg(pip_inversion_json("pcp"))));
    const auto &fixed_h = task_metrics(fixed_report, "H");
    const auto &pcp_h = task_metrics(pcp_report, "H");
    ASSERT_FALSE(fixed_h.wcrt.infinite);
    ASSERT_FALSE(pcp_h.wcrt.infinite);
    EXPECT_EQ(fixed_h.wcrt.value, 10);
    EXPECT_EQ(pcp_h.wcrt.value, 8);

    // Direct rule: H waits on mutex1 held by L.
    const LoweredSystem sys = lower(parse_tdg(kPcpDirectJson));
    const PcpRule rule(sys.net, sys.trace);
    const std::size_t l_hold = chain_place(sys, "L", kPcpAcquire + 1);
    const std::size_t h_pre = chain_place(sys, "H", kPcpAcquire - 1);
    const std::size_t h_acquire = chain_transition(sys, "H", kPcpAcquire);
    const std::size_t l_crit = chain_transition(sys, "L", kPcpAcquire + 2);
    const std::size_t l_consume = find_transition(sys.net, "L_consume");
    const std::size_t lock = sys.trace.lock_places.at("mutex1").index();
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(h_pre, SIZE_MAX);
    ASSERT_NE(h_acquire, SIZE_MAX);
    ASSERT_NE(l_crit, SIZE_MAX);
    ASSERT_NE(l_consume, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1;
    state.marking[h_pre] = 1;
    const PolicyContext context{sys.net, &state};

    EXPECT_EQ(rule.effective_priority(context, l_crit), 3);
    EXPECT_EQ(rule.effective_priority(context, h_acquire), 3);
    EXPECT_TRUE(rule.admissible(context, h_acquire));
    EXPECT_EQ(rule.effective_priority(context, l_consume), 0);

    state.marking[lock] = 1;
    EXPECT_EQ(rule.effective_priority(context, l_crit), 1);
    EXPECT_EQ(rule.effective_priority(context, h_acquire), 3);

    state.marking[lock] = 0;
    state.marking[l_hold] = 0;
    state.marking[h_pre] = 0;
    EXPECT_EQ(rule.effective_priority(context, l_crit), 1);
}

TEST(PcpPolicyTest, AdmissionThresholdUsesStrictBasePriorityComparison)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpAdmissionJson));
    const PcpRule rule(sys.net, sys.trace);
    const auto &locks = sys.trace.lock_places;

    const std::size_t h_hold = chain_place(sys, "H", kPcpAcquire + 1);
    const std::size_t h_consume = find_transition(sys.net, "H_consume");
    const std::size_t m_acquire = chain_transition(sys, "M", kPcpAcquire);
    const std::size_t e_acquire = chain_transition(sys, "E", kPcpAcquire);
    const std::size_t k_acquire = chain_transition(sys, "K", kPcpAcquire);
    const std::size_t z_acquire = chain_transition(sys, "Z", kPcpAcquire);
    ASSERT_NE(h_hold, SIZE_MAX);
    ASSERT_NE(h_consume, SIZE_MAX);
    ASSERT_NE(m_acquire, SIZE_MAX);
    ASSERT_NE(e_acquire, SIZE_MAX);
    ASSERT_NE(k_acquire, SIZE_MAX);
    ASSERT_NE(z_acquire, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    for (const auto &[name, place] : locks)
    {
        state.marking[place.index()] = 1;
    }
    state.marking[h_hold] = 1;
    state.marking[locks.at("mutexA").index()] = 0;
    const PolicyContext context{sys.net, &state};

    EXPECT_FALSE(rule.admissible(context, m_acquire));
    EXPECT_FALSE(rule.admissible(context, e_acquire));
    EXPECT_TRUE(rule.admissible(context, k_acquire));
    EXPECT_FALSE(rule.admissible(context, z_acquire));
    EXPECT_TRUE(rule.admissible(context, h_consume));

    state.marking[h_hold] = 0;
    state.marking[locks.at("mutexA").index()] = 1;
    EXPECT_TRUE(rule.admissible(context, z_acquire));
    EXPECT_TRUE(rule.admissible(context, m_acquire));
}

TEST(PcpPolicyTest, LockCeilingsUseMaximumUserBasePriority)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpCeilingsJson));
    const PcpRule rule(sys.net, sys.trace);

    const auto mutex_a = rule.lock_ceiling("mutexA");
    ASSERT_TRUE(mutex_a.has_value());
    EXPECT_EQ(*mutex_a, 4);

    const auto mutex_h = rule.lock_ceiling("mutexH");
    ASSERT_TRUE(mutex_h.has_value());
    EXPECT_EQ(*mutex_h, 5);

    EXPECT_FALSE(rule.lock_ceiling("mutexUnused").has_value());
    EXPECT_FALSE(rule.lock_ceiling("missingLock").has_value());
}

TEST(PcpPolicyTest, NestedLocksAdmitOnlyAboveOtherTasksCeiling)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpNestedJson));
    const PcpRule rule(sys.net, sys.trace);
    const auto &locks = sys.trace.lock_places;

    const std::size_t j_holds_r1 = chain_place(sys, "J", kPcpAcquire + 3);
    const std::size_t j_acquire_r2 = chain_transition(sys, "J", kPcpAcquire + 4);
    const std::size_t k_holds_r3 = chain_place(sys, "K", kPcpAcquire + 1);
    const std::size_t k_crit = chain_transition(sys, "K", kPcpAcquire + 2);
    const std::size_t k_after_release = chain_place(sys, "K", kPcpAcquire + 3);
    const std::size_t k2_holds_r4 = chain_place(sys, "K2", kPcpAcquire + 1);
    const std::size_t k2_crit = chain_transition(sys, "K2", kPcpAcquire + 2);
    const std::size_t k_exit = chain_place(sys, "K", 10);
    ASSERT_NE(j_holds_r1, SIZE_MAX);
    ASSERT_NE(j_acquire_r2, SIZE_MAX);
    ASSERT_NE(k_holds_r3, SIZE_MAX);
    ASSERT_NE(k_crit, SIZE_MAX);
    ASSERT_NE(k_after_release, SIZE_MAX);
    ASSERT_NE(k2_holds_r4, SIZE_MAX);
    ASSERT_NE(k2_crit, SIZE_MAX);
    ASSERT_NE(k_exit, SIZE_MAX);
    ASSERT_EQ(j_holds_r1, chain_place(sys, "J", 8));

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    for (const auto &[name, place] : locks)
    {
        state.marking[place.index()] = 1;
    }
    state.marking[j_holds_r1] = 1;
    state.marking[locks.at("mutexR1").index()] = 0; // J holds R1
    state.marking[k_holds_r3] = 1;
    state.marking[locks.at("mutexR3").index()] = 0; // K holds R3
    const PolicyContext context{sys.net, &state};

    const auto r3_ceiling = rule.lock_ceiling("mutexR3");
    ASSERT_TRUE(r3_ceiling.has_value());
    EXPECT_EQ(*r3_ceiling, 5);
    EXPECT_FALSE(rule.admissible(context, j_acquire_r2));
    EXPECT_EQ(rule.effective_priority(context, k_crit), 2);

    state.marking[k_holds_r3] = 0;
    state.marking[k_after_release] = 1;
    state.marking[locks.at("mutexR3").index()] = 1;
    EXPECT_TRUE(rule.admissible(context, j_acquire_r2));
    EXPECT_EQ(rule.effective_priority(context, k_crit), 1);

    state.marking[k_after_release] = 0;
    state.marking[k_exit] = 1;
    state.marking[k2_holds_r4] = 1;
    state.marking[locks.at("mutexR4").index()] = 0;
    EXPECT_TRUE(rule.admissible(context, j_acquire_r2));
    EXPECT_EQ(rule.effective_priority(context, k2_crit), 1);
}

TEST(PcpPolicyTest, CeilingTieBreaksOnLexicographicallySmallestLock)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpCeilingTieJson));
    const PcpRule rule(sys.net, sys.trace);
    const auto &locks = sys.trace.lock_places;

    const std::size_t a1_holds_a = chain_place(sys, "A1", kPcpAcquire + 1);
    const std::size_t a2_holds_b = chain_place(sys, "A2", kPcpAcquire + 1);
    const std::size_t j_pre = chain_place(sys, "J", kPcpAcquire - 1);
    const std::size_t a1_crit = chain_transition(sys, "A1", kPcpAcquire + 2);
    const std::size_t a2_crit = chain_transition(sys, "A2", kPcpAcquire + 2);
    ASSERT_NE(a1_holds_a, SIZE_MAX);
    ASSERT_NE(a2_holds_b, SIZE_MAX);
    ASSERT_NE(j_pre, SIZE_MAX);
    ASSERT_NE(a1_crit, SIZE_MAX);
    ASSERT_NE(a2_crit, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    for (const auto &[name, place] : locks)
    {
        state.marking[place.index()] = 1;
    }
    state.marking[a1_holds_a] = 1;
    state.marking[locks.at("mutexA").index()] = 0; // held by A1, base 1
    state.marking[a2_holds_b] = 1;
    state.marking[locks.at("mutexB").index()] = 0; // held by A2, base 3
    state.marking[j_pre] = 1;                      // J requests free mutexJ
    const PolicyContext context{sys.net, &state};

    const auto ceiling_a = rule.lock_ceiling("mutexA");
    const auto ceiling_b = rule.lock_ceiling("mutexB");
    ASSERT_TRUE(ceiling_a.has_value());
    ASSERT_TRUE(ceiling_b.has_value());
    EXPECT_EQ(*ceiling_a, 5);
    EXPECT_EQ(*ceiling_b, 5);
    EXPECT_FALSE(rule.admissible(context, chain_transition(sys, "J", kPcpAcquire)));
    EXPECT_EQ(rule.effective_priority(context, a1_crit), 4);
    EXPECT_EQ(rule.effective_priority(context, a2_crit), 3);
}

TEST(PcpPolicyTest, OwnLocksDoNotBlockAdmission)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpNestedJson));
    const PcpRule rule(sys.net, sys.trace);
    const auto &locks = sys.trace.lock_places;

    const std::size_t j_holds_r1 = chain_place(sys, "J", 8);
    const std::size_t j_acquire_r2 = chain_transition(sys, "J", kPcpAcquire + 4);
    ASSERT_NE(j_holds_r1, SIZE_MAX);
    ASSERT_NE(j_acquire_r2, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    for (const auto &[name, place] : locks)
    {
        state.marking[place.index()] = 1;
    }
    state.marking[j_holds_r1] = 1;
    state.marking[locks.at("mutexR1").index()] = 0;
    const PolicyContext context{sys.net, &state};
    EXPECT_TRUE(rule.admissible(context, j_acquire_r2));

    state.marking[j_holds_r1] = 0;
    state.marking[locks.at("mutexR1").index()] = 1;
    EXPECT_TRUE(rule.admissible(context, chain_transition(sys, "K2", kPcpAcquire)));

    const LoweredSystem admission_sys = lower(parse_tdg(kPcpAdmissionJson));
    const PcpRule admission_rule(admission_sys.net, admission_sys.trace);
    StateClass empty;
    empty.marking.assign(admission_sys.net.num_places(), 0);
    for (const auto &[name, place] : admission_sys.trace.lock_places)
    {
        empty.marking[place.index()] = 1;
    }
    const PolicyContext empty_context{admission_sys.net, &empty};
    EXPECT_TRUE(admission_rule.admissible(empty_context, chain_transition(admission_sys, "Z", kPcpAcquire)));
}

TEST(PcpPolicyTest, EqualInheritedPrioritiesEnumerateBothBranches)
{
    const LoweredSystem sys = lower(parse_tdg(kPcpTieJson));
    const PcpRule rule(sys.net, sys.trace);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[chain_place(sys, "A1", kPcpAcquire + 1)] = 1;
    state.marking[chain_place(sys, "A2", kPcpAcquire + 1)] = 1;
    state.marking[chain_place(sys, "B1", kPcpAcquire - 1)] = 1;
    state.marking[chain_place(sys, "B2", kPcpAcquire - 1)] = 1;
    const PolicyContext context{sys.net, &state};

    const std::size_t a1_crit = chain_transition(sys, "A1", kPcpAcquire + 2);
    const std::size_t a2_crit = chain_transition(sys, "A2", kPcpAcquire + 2);
    ASSERT_NE(a1_crit, SIZE_MAX);
    ASSERT_NE(a2_crit, SIZE_MAX);
    EXPECT_EQ(rule.effective_priority(context, a1_crit), 5);
    EXPECT_EQ(rule.effective_priority(context, a2_crit), 5);

    const auto branches = ptpn::engine::priority_branches({a1_crit, a2_crit}, sys.net, rule, context);
    ASSERT_EQ(branches.size(), 2u);
    EXPECT_EQ(branches[0], (TransitionSet{std::min(a1_crit, a2_crit)}));
    EXPECT_EQ(branches[1], (TransitionSet{std::max(a1_crit, a2_crit)}));
}

TEST(PcpPolicyTest, CeilingsPreventHoldAndWaitDeadlock)
{
    const auto fixed_report = analyze(lower(parse_tdg(pcp_deadlock_json("fixed"))));
    const auto pcp_report = analyze(lower(parse_tdg(pcp_deadlock_json("pcp"))));

    EXPECT_FALSE(fixed_report.deadlock_states.empty());
    EXPECT_FALSE(fixed_report.schedulable);

    EXPECT_TRUE(pcp_report.deadlock_states.empty());
    EXPECT_TRUE(pcp_report.schedulable);
}

TEST(PcpPolicyTest, LoweringUsesResumeResourcesAndRejectsAmbiguousJobs)
{
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Pcp));

    const LoweredSystem sys = lower(parse_tdg(kPcpDirectJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Pcp);

    EXPECT_EQ(find_place(sys.net, "core0"), SIZE_MAX);
    const std::size_t h_exec = find_transition(sys.net, "H_exec_2");
    ASSERT_NE(h_exec, SIZE_MAX);
    EXPECT_TRUE(sys.net.transition(TransitionId{h_exec}).suspendable);

    auto net_rule = make_scheduler_rule(SchedulePolicy::Pcp, sys.net, &sys.trace);
    const PcpRule direct_rule(sys.net, sys.trace);
    ASSERT_NE(dynamic_cast<PcpRule *>(net_rule.get()), nullptr);
    EXPECT_EQ(net_rule->preemption_mode(), PreemptionMode::Resume);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[chain_place(sys, "L", kPcpAcquire + 1)] = 1;
    state.marking[chain_place(sys, "H", kPcpAcquire - 1)] = 1;
    const PolicyContext context{sys.net, &state};
    const std::size_t l_crit = chain_transition(sys, "L", kPcpAcquire + 2);
    EXPECT_EQ(net_rule->effective_priority(context, l_crit), 3);
    EXPECT_EQ(direct_rule.effective_priority(context, l_crit), 3);

    const std::string capacity_json = R"({
    "graph": {"name": "PcpCapacityTwo"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "pcp",
      "task_place_capacity": 2,
      "shared_locks": ["mutex1"]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
      {"id": "L", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
    try
    {
        lower(parse_tdg(capacity_json));
        FAIL() << "expected lowering to reject task_place_capacity > 1 for pcp";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("task_place_capacity"), std::string::npos);
    }

    const std::string start_json = R"({
    "graph": {"name": "PcpStartTokens"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "pcp",
      "start": [{"task": "H", "tokens": 2}],
      "shared_locks": ["mutex1"]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
    try
    {
        lower(parse_tdg(start_json));
        FAIL() << "expected lowering to reject multiple initial PCP jobs";
    }
    catch (const std::invalid_argument &error)
    {
        EXPECT_NE(std::string(error.what()).find("one initial job"), std::string::npos);
    }

    EXPECT_NO_THROW(lower(parse_tdg(kPcpDirectJson)));
}

TEST(PcpPolicyTest, AmbiguousChainsFallBackToBasePriority)
{
    // Two job tokens in H's chain make the chain position ambiguous. The
    // affected task contributes no inheritance; L stays at its base priority and
    // H keeps its base priority. This is the documented defensive fallback, not
    // a proven upper bound.
    const LoweredSystem net = lower(parse_tdg(kPcpDirectJson));
    const PcpRule rule(net.net, net.trace);
    StateClass state;
    state.marking.assign(net.net.num_places(), 0);
    state.marking[chain_place(net, "L", kPcpAcquire + 1)] = 1;
    state.marking[chain_place(net, "H", kPcpAcquire - 1)] = 1;
    state.marking[chain_place(net, "H", 0)] = 1;
    const PolicyContext context{net.net, &state};
    EXPECT_EQ(rule.effective_priority(context, chain_transition(net, "L", kPcpAcquire + 2)), 1);
    EXPECT_EQ(rule.effective_priority(context, chain_transition(net, "H", kPcpAcquire)), 3);
}

// ---------------------------------------------------------------------------
// 9. SRP: ceiling start gate, no inheritance, deadlock avoidance
// ---------------------------------------------------------------------------

namespace
{
constexpr std::size_t kSrpAcquire = kLockAcquireBase;
} // namespace

TEST(SrpPolicyTest, StartGateRejectsTasksAtOrBelowSystemCeiling)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpStartGateJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Srp);
    const SrpRule rule(sys.net, sys.trace);

    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t h_entry = chain_place(sys, "H", 0);
    const std::size_t m_entry = chain_place(sys, "M", 0);
    const std::size_t k_entry = chain_place(sys, "K", 0);
    const std::size_t z_entry = chain_place(sys, "Z", 0);
    const std::size_t h_get = chain_transition(sys, "H", 1);
    const std::size_t m_get = chain_transition(sys, "M", 1);
    const std::size_t k_get = chain_transition(sys, "K", 1);
    const std::size_t z_get = chain_transition(sys, "Z", 1);
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(h_entry, SIZE_MAX);
    ASSERT_NE(m_entry, SIZE_MAX);
    ASSERT_NE(k_entry, SIZE_MAX);
    ASSERT_NE(z_entry, SIZE_MAX);
    ASSERT_NE(h_get, SIZE_MAX);
    ASSERT_NE(m_get, SIZE_MAX);
    ASSERT_NE(k_get, SIZE_MAX);
    ASSERT_NE(z_get, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1; // L holds mutexA; the lock place stays empty
    state.marking[h_entry] = 1;
    state.marking[m_entry] = 1;
    state.marking[k_entry] = 1;
    state.marking[z_entry] = 1;
    const PolicyContext context{sys.net, &state};

    // ceiling(mutexA) = 3 (H and L use it).
    const auto mutex_a = rule.lock_ceiling("mutexA");
    ASSERT_TRUE(mutex_a.has_value());
    EXPECT_EQ(*mutex_a, 3);

    // Strict comparison: 3 <= 3 is rejected, 4 > 3 is admitted. A priority-0
    // task is rejected too.
    EXPECT_FALSE(rule.admissible(context, h_get));
    EXPECT_FALSE(rule.admissible(context, m_get));
    EXPECT_TRUE(rule.admissible(context, k_get));
    EXPECT_FALSE(rule.admissible(context, z_get));

    // Every non-get_core transition stays admissible.
    EXPECT_TRUE(rule.admissible(context, chain_transition(sys, "M", 3)));
    EXPECT_TRUE(rule.admissible(context, chain_transition(sys, "L", kSrpAcquire + 2)));

    // Empty system ceiling: no lock held -> even priority 0 is admitted.
    state.marking[l_hold] = 0;
    state.marking[chain_place(sys, "L", 0)] = 1;
    EXPECT_TRUE(rule.admissible(context, z_get));
    EXPECT_TRUE(rule.admissible(context, h_get));
    EXPECT_TRUE(rule.admissible(context, m_get));
}

TEST(SrpPolicyTest, StartedTasksAreNeverBlockedByLaterCeilingRise)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpStartGateJson));
    const SrpRule rule(sys.net, sys.trace);

    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t m_ready = chain_place(sys, "M", 2);
    const std::size_t m_seg1 = chain_place(sys, "M", 4);
    const std::size_t m_get = chain_transition(sys, "M", 1);
    const std::size_t m_exec1 = chain_transition(sys, "M", 3);
    const std::size_t m_exec2 = chain_transition(sys, "M", 5);
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(m_ready, SIZE_MAX);
    ASSERT_NE(m_seg1, SIZE_MAX);
    ASSERT_NE(m_get, SIZE_MAX);
    ASSERT_NE(m_exec1, SIZE_MAX);
    ASSERT_NE(m_exec2, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1;  // system ceiling 3
    state.marking[m_ready] = 1; // M (2) already started and is at ready
    const PolicyContext context{sys.net, &state};

    // M's token is past position 0: SRP never blocks it again, even though
    // 2 <= 3 and a fresh M job would be gated at entry.
    EXPECT_TRUE(rule.admissible(context, m_get));
    EXPECT_TRUE(rule.admissible(context, m_exec1));

    // Same after the first segment completed (token on the segment-done place).
    state.marking[m_ready] = 0;
    state.marking[m_seg1] = 1;
    EXPECT_TRUE(rule.admissible(context, m_exec2));
}

TEST(SrpPolicyTest, NoPriorityInheritanceFromWaiters)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpDirectJson));
    const SrpRule srp(sys.net, sys.trace);
    const PipRule pip(sys.net, sys.trace);
    const PcpRule pcp(sys.net, sys.trace);

    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t h_pre = chain_place(sys, "H", kSrpAcquire - 1);
    const std::size_t l_crit = chain_transition(sys, "L", kSrpAcquire + 2);
    const std::size_t h_acquire = chain_transition(sys, "H", kSrpAcquire);
    const std::size_t l_consume = find_transition(sys.net, "L_consume");
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(h_pre, SIZE_MAX);
    ASSERT_NE(l_crit, SIZE_MAX);
    ASSERT_NE(h_acquire, SIZE_MAX);
    ASSERT_NE(l_consume, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1; // L holds mutex1
    state.marking[h_pre] = 1;  // H waits for it
    const PolicyContext context{sys.net, &state};

    // SRP: the holder keeps its base priority; H keeps its own.
    EXPECT_EQ(srp.effective_priority(context, l_crit), 1);
    EXPECT_EQ(srp.effective_priority(context, h_acquire), 3);
    EXPECT_EQ(srp.effective_priority(context, l_consume), 0);

    // Contrast: PIP/PCP boost the holder to the waiter's priority.
    EXPECT_EQ(pip.effective_priority(context, l_crit), 3);
    EXPECT_EQ(pcp.effective_priority(context, l_crit), 3);

    const auto srp_branches = ptpn::engine::priority_branches({l_crit, h_acquire}, sys.net, srp, context);
    ASSERT_EQ(srp_branches.size(), 1u);
    EXPECT_EQ(srp_branches[0], (TransitionSet{h_acquire}));
    const auto pip_branches = ptpn::engine::priority_branches({l_crit, h_acquire}, sys.net, pip, context);
    EXPECT_EQ(pip_branches.size(), 2u);
}

TEST(SrpPolicyTest, LockCeilingsUseMaximumUserBasePriority)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpCeilingsJson));
    const SrpRule rule(sys.net, sys.trace);

    const auto mutex_a = rule.lock_ceiling("mutexA");
    ASSERT_TRUE(mutex_a.has_value());
    EXPECT_EQ(*mutex_a, 4);

    const auto mutex_h = rule.lock_ceiling("mutexH");
    ASSERT_TRUE(mutex_h.has_value());
    EXPECT_EQ(*mutex_h, 5);

    EXPECT_FALSE(rule.lock_ceiling("mutexUnused").has_value());
    EXPECT_FALSE(rule.lock_ceiling("missingLock").has_value());
}

TEST(SrpPolicyTest, SystemCeilingIsMaximumOverAllHeldLocks)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpNestedJson));
    const SrpRule rule(sys.net, sys.trace);
    const auto &locks = sys.trace.lock_places;

    const std::size_t h_entry = chain_place(sys, "H", 0);
    const std::size_t h_get = chain_transition(sys, "H", 1);
    const std::size_t j_holds_r1 = chain_place(sys, "J", 8);
    const std::size_t k_holds_r3 = chain_place(sys, "K", kSrpAcquire + 1);
    const std::size_t k_after_release = chain_place(sys, "K", kSrpAcquire + 3);
    ASSERT_NE(h_entry, SIZE_MAX);
    ASSERT_NE(h_get, SIZE_MAX);
    ASSERT_NE(j_holds_r1, SIZE_MAX);
    ASSERT_NE(k_holds_r3, SIZE_MAX);
    ASSERT_NE(k_after_release, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    for (const auto &[name, place] : locks)
    {
        state.marking[place.index()] = 1;
    }
    state.marking[h_entry] = 1;
    state.marking[j_holds_r1] = 1;
    state.marking[locks.at("mutexR1").index()] = 0;
    state.marking[k_holds_r3] = 1;
    state.marking[locks.at("mutexR3").index()] = 0;
    const PolicyContext context{sys.net, &state};

    EXPECT_FALSE(rule.admissible(context, h_get));

    state.marking[k_holds_r3] = 0;
    state.marking[k_after_release] = 1;
    state.marking[locks.at("mutexR3").index()] = 1;
    EXPECT_TRUE(rule.admissible(context, h_get));
}

TEST(SrpPolicyTest, StartGateBlocksMediumPreemptionEndToEnd)
{
    const auto fixed_report = analyze(lower(parse_tdg(pip_inversion_json("fixed"))));
    const auto pip_report = analyze(lower(parse_tdg(pip_inversion_json("pip"))));
    const auto pcp_report = analyze(lower(parse_tdg(pip_inversion_json("pcp"))));
    const auto srp_report = analyze(lower(parse_tdg(pip_inversion_json("srp"))));

    const auto &fixed_h = task_metrics(fixed_report, "H");
    const auto &pip_h = task_metrics(pip_report, "H");
    const auto &pcp_h = task_metrics(pcp_report, "H");
    const auto &srp_h = task_metrics(srp_report, "H");
    ASSERT_TRUE(fixed_h.observed);
    ASSERT_TRUE(pip_h.observed);
    ASSERT_TRUE(pcp_h.observed);
    ASSERT_TRUE(srp_h.observed);
    ASSERT_FALSE(fixed_h.wcrt.infinite);
    ASSERT_FALSE(pip_h.wcrt.infinite);
    ASSERT_FALSE(pcp_h.wcrt.infinite);
    ASSERT_FALSE(srp_h.wcrt.infinite);

    EXPECT_GT(fixed_h.wcrt.value, srp_h.wcrt.value);
    EXPECT_EQ(fixed_h.wcrt.value, 10);
    EXPECT_EQ(pip_h.wcrt.value, 8);
    EXPECT_EQ(pcp_h.wcrt.value, 8);
    EXPECT_EQ(srp_h.wcrt.value, 8);
    EXPECT_TRUE(task_metrics(srp_report, "M").observed);

    const LoweredSystem sys = lower(parse_tdg(pip_inversion_json("srp")));
    const SrpRule srp(sys.net, sys.trace);
    const PipRule pip(sys.net, sys.trace);
    const PcpRule pcp(sys.net, sys.trace);
    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t m_entry = chain_place(sys, "M", 0);
    const std::size_t m_get = chain_transition(sys, "M", 1);
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(m_entry, SIZE_MAX);
    ASSERT_NE(m_get, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1;
    state.marking[m_entry] = 1;
    const PolicyContext context{sys.net, &state};
    EXPECT_FALSE(srp.admissible(context, m_get));
    EXPECT_TRUE(pip.admissible(context, m_get));
    EXPECT_TRUE(pcp.admissible(context, m_get));
}

TEST(SrpPolicyTest, StartGatePreventsHoldAndWaitDeadlock)
{
    const LoweredSystem fixed_sys = lower(parse_tdg(srp_deadlock_json("fixed")), TieMode::Arbitrary);
    const auto fixed_report = analyze(fixed_sys);
    EXPECT_FALSE(fixed_report.deadlock_states.empty());
    EXPECT_FALSE(fixed_report.schedulable);

    const auto fifo_report = analyze(lower(parse_tdg(srp_deadlock_json("fixed"))));
    EXPECT_TRUE(fifo_report.deadlock_states.empty());
    EXPECT_TRUE(fifo_report.schedulable);

    const auto srp_report = analyze(lower(parse_tdg(srp_deadlock_json("srp"))));
    EXPECT_TRUE(srp_report.deadlock_states.empty());
    EXPECT_TRUE(srp_report.schedulable);
}

TEST(SrpPolicyTest, UsesResumeLoweringAndRejectsAmbiguousJobs)
{
    EXPECT_TRUE(tdg::is_resume_policy(SchedulePolicy::Srp));

    const LoweredSystem sys = lower(parse_tdg(kSrpDirectJson));
    ASSERT_EQ(sys.trace.policy, SchedulePolicy::Srp);

    EXPECT_EQ(find_place(sys.net, "core0"), SIZE_MAX);
    const std::size_t h_exec = find_transition(sys.net, "H_exec_2");
    ASSERT_NE(h_exec, SIZE_MAX);
    EXPECT_TRUE(sys.net.transition(TransitionId{h_exec}).suspendable);

    const std::string capacity_json = R"({
    "graph": {"name": "SrpCapacityTwo"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "srp",
      "task_place_capacity": 2,
      "shared_locks": ["mutex1"]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]},
      {"id": "L", "type": "task", "priority": 1, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
    try
    {
        lower(parse_tdg(capacity_json));
        FAIL() << "expected lowering to reject task_place_capacity > 1 for srp";
    }
    catch (const std::invalid_argument &error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find(tdg::to_string(SchedulePolicy::Srp)), std::string::npos);
        EXPECT_NE(message.find("task_place_capacity"), std::string::npos);
    }

    const std::string start_json = R"({
    "graph": {"name": "SrpStartTokens"},
    "configuration": {
      "num_cpus": 1,
      "cores_per_cpu": 1,
      "policy": "srp",
      "start": [{"task": "H", "tokens": 2}],
      "shared_locks": ["mutex1"]
    },
    "nodes": [
      {"id": "H", "type": "task", "priority": 3, "core": 0,
       "time": [[1, 1], [1, 1], [1, 1]], "locks": ["mutex1"]}
    ],
    "edges": []
  })";
    try
    {
        lower(parse_tdg(start_json));
        FAIL() << "expected lowering to reject multiple initial SRP jobs";
    }
    catch (const std::invalid_argument &error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find(tdg::to_string(SchedulePolicy::Srp)), std::string::npos);
        EXPECT_NE(message.find("one initial job"), std::string::npos);
    }

    EXPECT_NO_THROW(lower(parse_tdg(kSrpDirectJson)));
}

TEST(SrpPolicyTest, FactoryReturnsDynamicRuleWithSharedBehavior)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpStartGateJson));

    auto net_rule = make_scheduler_rule(SchedulePolicy::Srp, sys.net, &sys.trace);
    const SrpRule direct_rule(sys.net, sys.trace);
    ASSERT_NE(dynamic_cast<SrpRule *>(net_rule.get()), nullptr);
    EXPECT_EQ(net_rule->preemption_mode(), PreemptionMode::Resume);

    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t m_entry = chain_place(sys, "M", 0);
    const std::size_t k_entry = chain_place(sys, "K", 0);
    const std::size_t m_get = chain_transition(sys, "M", 1);
    const std::size_t k_get = chain_transition(sys, "K", 1);
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(m_entry, SIZE_MAX);
    ASSERT_NE(k_entry, SIZE_MAX);
    ASSERT_NE(m_get, SIZE_MAX);
    ASSERT_NE(k_get, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1;
    state.marking[m_entry] = 1;
    state.marking[k_entry] = 1;
    const PolicyContext context{sys.net, &state};

    EXPECT_FALSE(net_rule->admissible(context, m_get));
    EXPECT_FALSE(direct_rule.admissible(context, m_get));
    EXPECT_TRUE(net_rule->admissible(context, k_get));
    EXPECT_TRUE(direct_rule.admissible(context, k_get));
    EXPECT_EQ(net_rule->effective_priority(context, m_get), direct_rule.effective_priority(context, m_get));
}

TEST(SchedulingPolicyTest, FifoTiePrefersAdmittedJobsAndKeepsRunningOnes)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpTieJson));
    const auto probes = ptpn::passes::build_job_probes(sys.net, sys.trace);
    const std::size_t a_ready = chain_place(sys, "A", 2);
    const std::size_t a_exec = chain_transition(sys, "A", 3);
    const std::size_t b_entry = chain_place(sys, "B", 0);
    const std::size_t b_ready = chain_place(sys, "B", 2);
    const std::size_t b_get = chain_transition(sys, "B", 1);
    const std::size_t b_exec = chain_transition(sys, "B", 3);
    ASSERT_NE(a_ready, SIZE_MAX);
    ASSERT_NE(a_exec, SIZE_MAX);
    ASSERT_NE(b_entry, SIZE_MAX);
    ASSERT_NE(b_ready, SIZE_MAX);
    ASSERT_NE(b_get, SIZE_MAX);
    ASSERT_NE(b_exec, SIZE_MAX);

    // Case 1: A is in service (its token left the entry place), B waits at its
    // entry. FIFO prefers A; arbitrary keeps both tie resolutions.
    {
        StateClass state;
        state.marking.assign(sys.net.num_places(), 0);
        state.marking[a_ready] = 1;
        state.marking[b_entry] = 1;

        DefaultPtpnRule fifo(PreemptionMode::Resume);
        const PolicyContext context{sys.net, &state, nullptr, probes};
        const auto branches = ptpn::engine::priority_branches({a_exec, b_get}, sys.net, fifo, context);
        ASSERT_EQ(branches.size(), 1u);
        EXPECT_EQ(branches[0], (TransitionSet{a_exec}));

        DefaultPtpnRule arbitrary(PreemptionMode::Resume);
        arbitrary.set_tie_mode(TieMode::Arbitrary);
        const auto both = ptpn::engine::priority_branches({a_exec, b_get}, sys.net, arbitrary, context);
        ASSERT_EQ(both.size(), 2u);
    }

    // Case 2: both jobs are in service; the running transition keeps its slot.
    {
        StateClass state;
        state.marking.assign(sys.net.num_places(), 0);
        state.marking[a_ready] = 1;
        state.marking[b_ready] = 1;
        const TransitionSet running{a_exec};

        DefaultPtpnRule fifo(PreemptionMode::Resume);
        const PolicyContext context{sys.net, &state, &running, probes};
        const auto branches = ptpn::engine::priority_branches({a_exec, b_exec}, sys.net, fifo, context);
        ASSERT_EQ(branches.size(), 1u);
        EXPECT_EQ(branches[0], (TransitionSet{a_exec}));

        DefaultPtpnRule arbitrary(PreemptionMode::Resume);
        arbitrary.set_tie_mode(TieMode::Arbitrary);
        const auto both = ptpn::engine::priority_branches({a_exec, b_exec}, sys.net, arbitrary, context);
        ASSERT_EQ(both.size(), 2u);
    }
}

TEST(SrpPolicyTest, EqualPriorityTransitionsEnumerateBothBranches)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpTieJson));
    const SrpRule rule(sys.net, sys.trace);

    const std::size_t a_entry = chain_place(sys, "A", 0);
    const std::size_t b_entry = chain_place(sys, "B", 0);
    const std::size_t a_get = chain_transition(sys, "A", 1);
    const std::size_t b_get = chain_transition(sys, "B", 1);
    ASSERT_NE(a_entry, SIZE_MAX);
    ASSERT_NE(b_entry, SIZE_MAX);
    ASSERT_NE(a_get, SIZE_MAX);
    ASSERT_NE(b_get, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[a_entry] = 1;
    state.marking[b_entry] = 1;
    const PolicyContext context{sys.net, &state};

    EXPECT_EQ(rule.effective_priority(context, a_get), 5);
    EXPECT_EQ(rule.effective_priority(context, b_get), 5);
    EXPECT_TRUE(rule.admissible(context, a_get));
    EXPECT_TRUE(rule.admissible(context, b_get));

    const auto branches = ptpn::engine::priority_branches({a_get, b_get}, sys.net, rule, context);
    ASSERT_EQ(branches.size(), 2u);
    EXPECT_EQ(branches[0], (TransitionSet{std::min(a_get, b_get)}));
    EXPECT_EQ(branches[1], (TransitionSet{std::max(a_get, b_get)}));
}

TEST(SrpPolicyTest, UnsupportedMarkingsSkipTheGateDefensively)
{
    const LoweredSystem sys = lower(parse_tdg(kSrpStartGateJson));
    const SrpRule rule(sys.net, sys.trace);

    const std::size_t l_hold = chain_place(sys, "L", kSrpAcquire + 1);
    const std::size_t m_entry = chain_place(sys, "M", 0);
    const std::size_t m_ready = chain_place(sys, "M", 2);
    const std::size_t m_get = chain_transition(sys, "M", 1);
    ASSERT_NE(l_hold, SIZE_MAX);
    ASSERT_NE(m_entry, SIZE_MAX);
    ASSERT_NE(m_ready, SIZE_MAX);
    ASSERT_NE(m_get, SIZE_MAX);

    StateClass state;
    state.marking.assign(sys.net.num_places(), 0);
    state.marking[l_hold] = 1;
    state.marking[m_entry] = 1;
    state.marking[m_ready] = 1;
    const PolicyContext context{sys.net, &state};

    EXPECT_TRUE(rule.admissible(context, m_get));

    state.marking.pop_back();
    EXPECT_TRUE(rule.admissible(context, m_get));
}
