# Experiment 2: Maximum Continuous Suspension Intervals and Threshold Queries

This directory implements and executes Order 2 of the PrioritizedTPN supplementary experimental evaluation.

## Reproduction (from Repository Root)

```powershell
# 1. Build ptpn CLI and C++ test suite
cmake --build build-vs --config Release --target ptpn ptpn_test --parallel

# 2. Run C++ unit and acceptance tests
ctest --test-dir build-vs -C Release --output-on-failure

# 3. Run full Experiment 2 suite (minimal cases + ABF & S-Bench 3-mode comparison)
python benchmarks/supp_experiments/exp2_max_suspension/run_exp2.py
```

## Query Modes Compared

1. `projected_lp` (default): Projects suspension clocks from DBM state classes (`project_suspension_clocks=true`) and evaluates exact post-service continuous suspension episodes via Path LP (`solve_scg_suspension_episode_lp`) with zero-duration rescheduling merging.
2. `keep_susp_clocks` (`--keep-suspension-clocks`): Retains DBM `w_t` clocks alongside path-LP analysis, exposing raw clock readouts and flagging resets caused by zero-duration rescheduling.
3. `passive_observer` (`--suspension-observer <task>`): Tracks a passive post-service suspension clock exclusively for the target task without altering firing windows or scheduling semantics.

## Outputs (`results/`)

- `exp2_minimal_summary.csv` & `exp2_minimal_traces.json`: Minimal acceptance cases (deadline-met threshold violations, cumulative vs single max episode, initial wait exclusion, zero-duration clock discrepancy, permanent suspension vs truncated undecided).
- `exp2_observer_comparison.csv`: 3-way comparison on `hw.json` (ABF) and `s-bench/a..f.json`, including projection dimensions, state counts, exploration/metrics times, LP budget usage, and verdicts.
- `exp2_run_metadata.json` & `REPORT.md`: Provenance metadata and formatted report.
