# Experiment 2 Report: Maximum Continuous Suspension & Threshold Queries

- **Git Commit**: `738daa0896f31c8e7cb1819284c7fdd9b6ca5eb0`
- **Romeo Stopwatch Tool Status**: `not_installed_ptpn_three_mode_comparison_only`
- **Query Modes Compared**: `projected_lp` (default projection + path LP), `keep_susp_clocks` (`--keep-suspension-clocks`), `passive_observer` (`--suspension-observer <task>`)

## 1. Minimal Acceptance Summary

| Case | Task | Theta | Flags | Mode | Verdict | Max Cont [LB, UB] | Raw Clock UB | Discrepancy | States | Edges | LP Queries |
| :--- | :--- | ---: | :--- | :--- | :--- | :--- | ---: | :--- | ---: | ---: | ---: |
| `01_deadline_met_susp_violated` | `L` | 1.0 | `` | `projected_lp` | **violated** | [2.0, 2.0] |  | False | 5 | 5 | 1 |
| `01_deadline_met_susp_violated` | `L` | 2.0 | `` | `projected_lp` | **safe** | [2.0, 2.0] |  | False | 5 | 5 | 1 |
| `02_cumulative_vs_single_max` | `L` | 1.0 | `` | `projected_lp` | **safe** | [1.0, 1.0] |  | False | 9 | 9 | 1 |
| `02_cumulative_vs_single_max` | `L` | 0.5 | `` | `projected_lp` | **violated** | [1.0, 1.0] |  | False | 9 | 9 | 1 |
| `03a_simultaneous_direct_LH` | `L` | 0.0 | `` | `projected_lp` | **safe** | [0.0, 0.0] |  | False | 3 | 2 | 0 |
| `03b_explicit_req_LH` | `L` | 0.0 | `` | `projected_lp` | **safe** | [0.0, 0.0] |  | False | 4 | 3 | 0 |
| `04_zero_duration_merge` | `L` | 1.5 | `` | `projected_lp` | **violated** | [2.0, 2.0] |  | False | 7 | 7 | 2 |
| `04_zero_duration_merge` | `L` | 1.5 | `` | `keep_susp_clocks` | **violated** | [2.0, 2.0] | 1.0 | True | 7 | 7 | 2 |
| `04_zero_duration_merge` | `L` | 1.5 | `` | `passive_observer` | **violated** | [2.0, 2.0] | 1.0 | True | 7 | 7 | 2 |
| `05_permanent_suspension` | `L` | 10.0 | `` | `projected_lp` | **violated** | [20.0, inf] |  | False | 75 | 95 | 6 |
| `05_permanent_suspension` | `L` | 10.0 | `` | `keep_susp_clocks` | **violated** | [20.0, inf] | 4.0 | True | 77 | 98 | 6 |
| `05_permanent_suspension` | `L` | 10.0 | `` | `passive_observer` | **violated** | [20.0, inf] | 4.0 | True | 75 | 95 | 6 |
| `05_permanent_suspension` | `L` | 10.0 | `--max-states 2` | `projected_lp` | **undecided** | [0.0, inf] |  | False | 2 | 1 | 0 |

## 2. ABF & S-Bench 3-Way Observer Cost and Verdict Comparison

| Benchmark | Task | Theta | Mode | Verdict | Max Cont | Raw UB | Proj / Kept Dims | Peak Dim | States | Edges | Wall (ms) |
| :--- | :--- | ---: | :--- | :--- | ---: | ---: | :--- | ---: | ---: | ---: | ---: |
| `hw_abf` | `F` | 2.0 | `projected_lp` | **violated** | 3.0 |  | 1 / 0 | 4 | 9 | 9 | 23.921 |
| `hw_abf` | `F` | 2.0 | `keep_susp_clocks` | **violated** | 3.0 | 3.0 | 0 / 1 | 5 | 9 | 9 | 24.136 |
| `hw_abf` | `F` | 2.0 | `passive_observer` | **violated** | 3.0 | 3.0 | 1 / 1 | 5 | 9 | 9 | 24.545 |
| `hw_abf` | `F` | 3.0 | `projected_lp` | **safe** | 3.0 |  | 1 / 0 | 4 | 9 | 9 | 23.344 |
| `hw_abf` | `F` | 3.0 | `keep_susp_clocks` | **safe** | 3.0 | 3.0 | 0 / 1 | 5 | 9 | 9 | 24.115 |
| `hw_abf` | `F` | 3.0 | `passive_observer` | **safe** | 3.0 | 3.0 | 1 / 1 | 5 | 9 | 9 | 23.965 |
| `hw_abf` | `F` | 4.0 | `projected_lp` | **safe** | 3.0 |  | 1 / 0 | 4 | 9 | 9 | 23.9 |
| `hw_abf` | `F` | 4.0 | `keep_susp_clocks` | **safe** | 3.0 | 3.0 | 0 / 1 | 5 | 9 | 9 | 23.346 |
| `hw_abf` | `F` | 4.0 | `passive_observer` | **safe** | 3.0 | 3.0 | 1 / 1 | 5 | 9 | 9 | 23.907 |
| `sbench_a` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 38 | 31.451 |
| `sbench_a` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 33 | 38 | 31.962 |
| `sbench_a` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 38 | 32.025 |
| `sbench_a` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 38 | 32.214 |
| `sbench_a` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 33 | 38 | 32.974 |
| `sbench_a` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 38 | 34.666 |
| `sbench_b` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.357 |
| `sbench_b` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 23 | 27 | 31.711 |
| `sbench_b` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.282 |
| `sbench_b` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.11 |
| `sbench_b` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 23 | 27 | 30.787 |
| `sbench_b` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.738 |
| `sbench_c` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 30.664 |
| `sbench_c` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 23 | 27 | 30.182 |
| `sbench_c` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.097 |
| `sbench_c` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 31.474 |
| `sbench_c` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 23 | 27 | 29.555 |
| `sbench_c` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 23 | 27 | 30.259 |
| `sbench_d` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 37 | 30.768 |
| `sbench_d` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 33 | 37 | 33.33 |
| `sbench_d` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 37 | 31.217 |
| `sbench_d` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 37 | 31.647 |
| `sbench_d` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 33 | 37 | 31.38 |
| `sbench_d` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 33 | 37 | 31.461 |
| `sbench_e` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 26 | 34 | 30.834 |
| `sbench_e` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 26 | 34 | 30.858 |
| `sbench_e` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 26 | 34 | 30.424 |
| `sbench_e` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 26 | 34 | 30.567 |
| `sbench_e` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 26 | 34 | 31.182 |
| `sbench_e` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 26 | 34 | 31.115 |
| `sbench_f` | `F` | 2.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 22 | 25 | 30.513 |
| `sbench_f` | `F` | 2.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 22 | 25 | 30.024 |
| `sbench_f` | `F` | 2.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 22 | 25 | 31.854 |
| `sbench_f` | `F` | 5.0 | `projected_lp` | **safe** | 0.0 |  | 1 / 0 | 6 | 22 | 25 | 29.706 |
| `sbench_f` | `F` | 5.0 | `keep_susp_clocks` | **safe** | 0.0 |  | 0 / 1 | 7 | 22 | 25 | 31.013 |
| `sbench_f` | `F` | 5.0 | `passive_observer` | **safe** | 0.0 |  | 1 / 0 | 6 | 22 | 25 | 31.479 |
