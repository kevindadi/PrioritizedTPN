#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "analysis/allocation/allocation_pruner.h"
#include "analysis/lp/lp_solver.h"
#include "analysis/lp/path_witness_lp.h"
#include "model/petri.h"
#include "model/tdg.h"

namespace {

TEST(LpVerificationTest, SolvesLinearProgramAndMilpSilently) {
  lp::LinearProgram prog;
  prog.num_vars = 2;
  prog.maximize = false;
  prog.obj = {2.0, 3.0};
  prog.col_lower = {0.0, 0.0};
  prog.col_upper = {10.0, 10.0};
  prog.is_integer = {true, true};

  lp::SparseRow row;
  row.cols = {0, 1};
  row.coeffs = {1.0, 1.0};
  row.lower = 3.5;
  row.upper = std::numeric_limits<double>::infinity();
  prog.rows.push_back(std::move(row));

  const lp::SolveResult res = lp::solve_linear_program(prog);
  ASSERT_TRUE(res.optimal);
  EXPECT_FALSE(res.infeasible);
  // Optimal integer solution: x0=4, x1=0 => obj=8.0.
  EXPECT_NEAR(res.objective, 8.0, 1e-6);
}

TEST(LpVerificationTest, ExactPathTimingLpHandlesPreemptedStopwatchExecution) {
  // Low task L runs [4, 6] on core 0; higher-priority H interrupts for [2, 3] on core 0.
  petri::PTPN net;
  net.set_schedule_policy(SchedulePolicy::FIXED_PRIOR_WITH_RESUME);

  const petri::PlaceId p_l_ready = net.add_place("L_ready", 1);
  const petri::PlaceId p_l_done = net.add_place("L_done", 1);
  const petri::PlaceId p_h_rel = net.add_place("H_rel", 1);
  const petri::PlaceId p_h_ready = net.add_place("H_ready", 1);
  const petri::PlaceId p_h_done = net.add_place("H_done", 1);

  net.set_initial_marking(p_l_ready, 1);
  net.set_initial_marking(p_h_rel, 1);

  const petri::TransitionId t_l_exec =
      net.add_transition("L_exec", petri::TimeInterval(4, 6), /*priority=*/1, /*core=*/0, true);
  const petri::TransitionId t_h_arr =
      net.add_transition("H_arrive", petri::TimeInterval(1, 2), /*priority=*/10, /*core=*/-1, false);
  const petri::TransitionId t_h_exec =
      net.add_transition("H_exec", petri::TimeInterval(2, 3), /*priority=*/10, /*core=*/0, true);

  net.set_pre_arc(p_l_ready, t_l_exec, 1);
  net.set_post_arc(t_l_exec, p_l_done, 1);
  net.set_pre_arc(p_h_rel, t_h_arr, 1);
  net.set_post_arc(t_h_arr, p_h_ready, 1);
  net.set_pre_arc(p_h_ready, t_h_exec, 1);
  net.set_post_arc(t_h_exec, p_h_done, 1);

  // Firing sequence: H arrives (preempting L after [1,2]), H executes [2,3], L finishes.
  // Total L response = active_L ([4,6]) + active_H ([2,3]) -> [6, 9].
  const lp::PathTimingResult res = lp::verify_path_timing_lp(
      net, {t_h_arr.index(), t_h_exec.index(), t_l_exec.index()});
  ASSERT_TRUE(res.feasible);
  EXPECT_NEAR(res.min_response, 6.0, 1e-6);
  EXPECT_NEAR(res.max_response, 9.0, 1e-6);
}

TEST(LpVerificationTest, PrunerAndMilpSeedFindBalancedAllocation) {
  tdg::TDG dummy(2, 1);
  std::vector<allocation::pruner::TaskAllocationSpec> specs = {
      {"T0", {0, 1}, 6, 4, 10, 10, false},
      {"T1", {0, 1}, 6, 4, 10, 10, false},
      {"T2", {0, 1}, 6, 4, 10, 10, false},
  };

  // Putting all 3 tasks (sum BCET/T = 1.2 > 1.0) on core 0 violates capacity.
  const auto overloaded =
      allocation::pruner::check_capacity_lower_bound(dummy, specs, {0, 0, 0}, 2);
  EXPECT_TRUE(overloaded.prunable);

  // MILP seed splits across cores 0 and 1 so utilization per core <= 0.8 (BCET sum <= 0.8 <= 1.0).
  const auto seed = allocation::pruner::compute_milp_seed_assignment(specs, 2, true);
  ASSERT_TRUE(seed.has_value());
  const auto balanced =
      allocation::pruner::check_capacity_lower_bound(dummy, specs, *seed, 2);
  EXPECT_FALSE(balanced.prunable);
}

}  // namespace
