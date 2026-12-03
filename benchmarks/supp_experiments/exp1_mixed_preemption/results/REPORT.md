# Experiment 1 Report: Mixed Preemption Semantics, Blocking, and Model Edit Effort

- **Git Commit**: `2a714567d0a781b10355dce110c6ded41c72a5f0`
- **Time Unit**: abstract integer time unit matching input JSON
- **Verifyta Status**: `not_installed_static_construction_only` (static C-TPN constructions only)
- **Rounding Rule**: `floor` on eligible same-core positive-duration preemptible segments

## 1. Minimal Acceptance Verification

| Case | Entity | BCRT | WCRT | Initial Wait | Interference | Blocking | SCG States | Edges |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `01_preemptible_LH` | `H` (task) | 2 | 2 | 0 | 0 | 0 | 6 | 6 |
| `01_preemptible_LH` | `L` (task) | 6 | 6 | 0 | 2 | 0 | 6 | 6 |
| `02_nonpreemptible_LH` | `H` (task) | 2 | 5 | 3 | 3 | 3 | 6 | 6 |
| `02_nonpreemptible_LH` | `L` (task) | 4 | 4 | 0 | 0 | 0 | 6 | 6 |
| `03_simultaneous_release_LH` | `H` (task) | 2 | 2 | 0 | 0 | 0 | 3 | 2 |
| `03_simultaneous_release_LH` | `L` (task) | 6 | 6 | 2 | 0 | 0 | 3 | 2 |
| `04_split_boundary_LH` | `H` (task) | 2 | 3 | 1 | 1 | 1 | 7 | 7 |
| `04_split_boundary_LH` | `L_seg1` (task) | 2 | 2 | 0 | 0 | 0 | 7 | 7 |
| `04_split_boundary_LH` | `L_seg2` (task) | 4 | 4 | 2 | 0 | 0 | 7 | 7 |
| `04_split_boundary_LH` | `L` (chain) | 6 | 6 |  |  |  | 7 | 7 |
| `05_equal_priority_pos_AB` | `A` (task) | 2 | 5 | 3 | 0 | 0 | 5 | 4 |
| `05_equal_priority_pos_AB` | `B` (task) | 3 | 5 | 2 | 0 | 0 | 5 | 4 |
| `06_equal_priority_zero_Z1Z2` | `Z1` (task) | 0 | 0 | 0 | 0 | 0 | 5 | 4 |
| `06_equal_priority_zero_Z1Z2` | `Z2` (task) | 0 | 0 | 0 | 0 | 0 | 5 | 4 |
| `07_self_reenabling_L` | `H` (task) | 2 | 4 | 2 | 2 | 2 | 26 | 31 |
| `07_self_reenabling_L` | `L` (task) | 4 | 6 | 2 | 0 | 0 | 26 | 31 |

## 2. Added Segment-Boundary Pairs (Separate from Existing-Boundary Edits)

| Pair Group | Variant | Focus Task | BCRT | WCRT | Initial Wait | Blocking | States | Edges |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `minimal_LH` | `preemptible_unsplit` | `H` | 2 | 2 | 0 | 0 | 6 | 6 |
| `minimal_LH` | `np_unsplit` | `H` | 2 | 5 | 3 | 3 | 6 | 6 |
| `minimal_LH` | `np_split_added_boundary` | `H` | 2 | 3 | 1 | 1 | 7 | 7 |
| `s_bench_a` | `preemptible_unsplit` | `B` | 5 | 5 | 0 | 0 | 33 | 38 |
| `s_bench_a` | `np_unsplit` | `B` | 5 | 5 | 0 | 0 | 33 | 38 |
| `s_bench_a` | `np_split_added_boundary` | `B` | 5 | 5 | 0 | 0 | 34 | 39 |

## 3. Paired Preemption Sweep Summary (S-Bench & L-Bench)

| Group | Variant | Protected / Eligible | Core Task Counts | States | Edges | Peak Dim | Mem (KB) | Wall (ms) | Exact |
| :--- | :--- | ---: | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `s-bench` | `s_a_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 33 | 38 | 6 | 7224 | 30.763 | True |
| `s-bench` | `s_a_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 33 | 38 | 6 | 7240 | 32.157 | True |
| `s-bench` | `s_a_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 33 | 38 | 6 | 7232 | 32.416 | True |
| `s-bench` | `s_b_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7276 | 30.646 | True |
| `s-bench` | `s_b_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7232 | 29.92 | True |
| `s-bench` | `s_b_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7224 | 29.441 | True |
| `s-bench` | `s_c_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7236 | 29.767 | True |
| `s-bench` | `s_c_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7232 | 29.796 | True |
| `s-bench` | `s_c_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 23 | 27 | 6 | 7224 | 30.856 | True |
| `s-bench` | `s_d_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 33 | 37 | 6 | 7236 | 29.83 | True |
| `s-bench` | `s_d_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 33 | 37 | 6 | 7232 | 30.936 | True |
| `s-bench` | `s_d_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 33 | 37 | 6 | 7232 | 31.016 | True |
| `s-bench` | `s_e_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 26 | 34 | 6 | 7228 | 30.267 | True |
| `s-bench` | `s_e_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 26 | 34 | 6 | 7224 | 30.868 | True |
| `s-bench` | `s_e_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 26 | 34 | 6 | 7268 | 31.131 | True |
| `s-bench` | `s_f_p0_baseline` | 0 / 6 | `c0:3;c1:3` | 22 | 25 | 6 | 7232 | 30.365 | True |
| `s-bench` | `s_f_p25_shortest` | 1 / 6 | `c0:3;c1:3` | 22 | 25 | 6 | 7236 | 29.781 | True |
| `s-bench` | `s_f_p50_shortest` | 3 / 6 | `c0:3;c1:3` | 22 | 25 | 6 | 7224 | 30.243 | True |
| `l-bench` | `pipeline-10t-2c_p0_baseline` | 0 / 14 | `c0:5;c1:5` | 20 | 22 | 4 | 7300 | 31.763 | True |
| `l-bench` | `pipeline-10t-2c_p25_shortest` | 3 / 14 | `c0:5;c1:5` | 20 | 22 | 4 | 7268 | 31.12 | True |
| `l-bench` | `pipeline-10t-2c_p50_shortest` | 7 / 14 | `c0:5;c1:5` | 20 | 22 | 4 | 7240 | 31.232 | True |
| `l-bench` | `pipeline-20t-4c_p0_baseline` | 0 / 24 | `c0:5;c1:5;c2:5;c3:5` | 99 | 131 | 6 | 7396 | 60.644 | True |
| `l-bench` | `pipeline-20t-4c_p25_shortest` | 6 / 24 | `c0:5;c1:5;c2:5;c3:5` | 99 | 131 | 6 | 7400 | 61.094 | True |
| `l-bench` | `pipeline-20t-4c_p50_shortest` | 12 / 24 | `c0:5;c1:5;c2:5;c3:5` | 99 | 131 | 6 | 7408 | 61.272 | True |
| `l-bench` | `pipeline-30t-6c_p0_baseline` | 0 / 34 | `c0:5;c1:5;c2:5;c3:5;c4:5;c5:5` | 410 | 613 | 9 | 7744 | 616.685 | True |
| `l-bench` | `pipeline-30t-6c_p25_shortest` | 8 / 34 | `c0:5;c1:5;c2:5;c3:5;c4:5;c5:5` | 410 | 613 | 9 | 7772 | 586.257 | True |
| `l-bench` | `pipeline-30t-6c_p50_shortest` | 17 / 34 | `c0:5;c1:5;c2:5;c3:5;c4:5;c5:5` | 410 | 613 | 9 | 7764 | 605.707 | True |

### 3b. Observed Task-Level WCRT & Blocking Shifts Across Paired Variants

| Variant | Task | Base WCRT -> Var WCRT | Base Blocking -> Var Blocking | Var Initial Wait |
| :--- | :--- | :--- | :--- | ---: |
| `s_a_p50_random_seed2` | `C` | 8 -> 36 | 0 -> 28 | 28 |
| `s_a_p50_random_seed2` | `D` | 12 -> 10 | 0 -> 0 | 2 |
| `s_a_p50_random_seed3` | `C` | 8 -> 36 | 0 -> 28 | 28 |
| `s_a_p50_random_seed3` | `D` | 12 -> 10 | 0 -> 0 | 2 |
| `s_b_p50_random_seed2` | `C` | 8 -> 30 | 0 -> 22 | 22 |
| `s_b_p50_random_seed2` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_b_p50_random_seed2` | `E` | 36 -> 28 | 0 -> 0 | 0 |
| `s_b_p50_random_seed3` | `C` | 8 -> 30 | 0 -> 22 | 22 |
| `s_b_p50_random_seed3` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_b_p50_random_seed3` | `E` | 36 -> 28 | 0 -> 0 | 0 |
| `s_c_p50_random_seed2` | `C` | 9 -> 32 | 0 -> 23 | 23 |
| `s_c_p50_random_seed2` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_c_p50_random_seed2` | `E` | 37 -> 28 | 0 -> 0 | 0 |
| `s_c_p50_random_seed3` | `C` | 9 -> 32 | 0 -> 23 | 23 |
| `s_c_p50_random_seed3` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_c_p50_random_seed3` | `E` | 37 -> 28 | 0 -> 0 | 0 |
| `s_d_p50_random_seed2` | `C` | 8 -> 32 | 0 -> 24 | 24 |
| `s_d_p50_random_seed2` | `D` | 12 -> 9 | 0 -> 0 | 0 |
| `s_d_p50_random_seed2` | `E` | 36 -> 28 | 0 -> 0 | 0 |
| `s_d_p50_random_seed3` | `C` | 8 -> 32 | 0 -> 24 | 24 |
| `s_d_p50_random_seed3` | `D` | 12 -> 9 | 0 -> 0 | 0 |
| `s_d_p50_random_seed3` | `E` | 36 -> 28 | 0 -> 0 | 0 |
| `s_e_p50_random_seed2` | `C` | 8 -> 33 | 0 -> 25 | 25 |
| `s_e_p50_random_seed2` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_e_p50_random_seed2` | `E` | 38 -> 30 | 0 -> 0 | 0 |
| `s_e_p50_random_seed3` | `C` | 8 -> 33 | 0 -> 25 | 25 |
| `s_e_p50_random_seed3` | `D` | 12 -> 8 | 0 -> 0 | 0 |
| `s_e_p50_random_seed3` | `E` | 38 -> 30 | 0 -> 0 | 0 |
| `s_f_p50_random_seed2` | `C` | 8 -> 31 | 0 -> 23 | 23 |
| `s_f_p50_random_seed2` | `D` | 10 -> 8 | 0 -> 0 | 0 |
| `s_f_p50_random_seed2` | `E` | 36 -> 28 | 0 -> 0 | 0 |
| `s_f_p50_random_seed3` | `C` | 8 -> 31 | 0 -> 23 | 23 |
| `s_f_p50_random_seed3` | `D` | 10 -> 8 | 0 -> 0 | 0 |
| `s_f_p50_random_seed3` | `E` | 36 -> 28 | 0 -> 0 | 0 |

## 4. Formal Edit-Effort Comparison (`N in {4, 8, 16}`, Trajectory-Verified)

| N | Base Pair Wires | Band | k | Formalism | Manual Edits | Expanded Refs | Other Tasks | Total Pair Wires |
| ---: | ---: | :--- | ---: | :--- | ---: | ---: | ---: | ---: |
| 4 | 6 | `low_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 4 | 6 | `low_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 4 | 6 | `low_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 5 | 3 | 0 |
| 4 | 6 | `low_k1` | 1 | C-TPN (UPPAAL static) | 2 | 4 | 3 | 0 |
| 4 | 6 | `low_k1` | 1 | SwTPN (Inhibitor Net) | 13 | 13 | 3 | 9 |
| 4 | 6 | `mid_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 4 | 6 | `mid_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 4 | 6 | `mid_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 3 | 1 | 0 |
| 4 | 6 | `mid_k1` | 1 | C-TPN (UPPAAL static) | 2 | 2 | 1 | 0 |
| 4 | 6 | `mid_k1` | 1 | SwTPN (Inhibitor Net) | 7 | 7 | 1 | 7 |
| 4 | 6 | `high_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 4 | 6 | `high_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 4 | 6 | `high_k1` | 1 | Lit-pTPN (shared-predicate) | 2 | 2 | 0 | 0 |
| 4 | 6 | `high_k1` | 1 | C-TPN (UPPAAL static) | 2 | 1 | 0 | 0 |
| 4 | 6 | `high_k1` | 1 | SwTPN (Inhibitor Net) | 4 | 4 | 0 | 6 |
| 4 | 6 | `mid_multi_half` | 2 | P-TPN | 2 | 2 | 0 | 0 |
| 4 | 6 | `mid_multi_half` | 2 | Lit-pTPN (ceiling-split) | 2 | 2 | 0 | 0 |
| 4 | 6 | `mid_multi_half` | 2 | Lit-pTPN (shared-predicate) | 5 | 7 | 2 | 0 |
| 4 | 6 | `mid_multi_half` | 2 | C-TPN (UPPAAL static) | 3 | 5 | 2 | 0 |
| 4 | 6 | `mid_multi_half` | 2 | SwTPN (Inhibitor Net) | 23 | 23 | 2 | 11 |
| 8 | 28 | `low_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 8 | 28 | `low_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 8 | 28 | `low_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 9 | 7 | 0 |
| 8 | 28 | `low_k1` | 1 | C-TPN (UPPAAL static) | 2 | 8 | 7 | 0 |
| 8 | 28 | `low_k1` | 1 | SwTPN (Inhibitor Net) | 25 | 25 | 7 | 35 |
| 8 | 28 | `mid_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 8 | 28 | `mid_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 8 | 28 | `mid_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 5 | 3 | 0 |
| 8 | 28 | `mid_k1` | 1 | C-TPN (UPPAAL static) | 2 | 4 | 3 | 0 |
| 8 | 28 | `mid_k1` | 1 | SwTPN (Inhibitor Net) | 13 | 13 | 3 | 31 |
| 8 | 28 | `high_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 8 | 28 | `high_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 8 | 28 | `high_k1` | 1 | Lit-pTPN (shared-predicate) | 2 | 2 | 0 | 0 |
| 8 | 28 | `high_k1` | 1 | C-TPN (UPPAAL static) | 2 | 1 | 0 | 0 |
| 8 | 28 | `high_k1` | 1 | SwTPN (Inhibitor Net) | 4 | 4 | 0 | 28 |
| 8 | 28 | `mid_multi_half` | 4 | P-TPN | 4 | 4 | 0 | 0 |
| 8 | 28 | `mid_multi_half` | 4 | Lit-pTPN (ceiling-split) | 4 | 4 | 0 | 0 |
| 8 | 28 | `mid_multi_half` | 4 | Lit-pTPN (shared-predicate) | 9 | 15 | 4 | 0 |
| 8 | 28 | `mid_multi_half` | 4 | C-TPN (UPPAAL static) | 5 | 11 | 4 | 0 |
| 8 | 28 | `mid_multi_half` | 4 | SwTPN (Inhibitor Net) | 82 | 82 | 4 | 50 |
| 16 | 120 | `low_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 16 | 120 | `low_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 16 | 120 | `low_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 17 | 15 | 0 |
| 16 | 120 | `low_k1` | 1 | C-TPN (UPPAAL static) | 2 | 16 | 15 | 0 |
| 16 | 120 | `low_k1` | 1 | SwTPN (Inhibitor Net) | 49 | 49 | 15 | 135 |
| 16 | 120 | `mid_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 16 | 120 | `mid_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 16 | 120 | `mid_k1` | 1 | Lit-pTPN (shared-predicate) | 3 | 9 | 7 | 0 |
| 16 | 120 | `mid_k1` | 1 | C-TPN (UPPAAL static) | 2 | 8 | 7 | 0 |
| 16 | 120 | `mid_k1` | 1 | SwTPN (Inhibitor Net) | 25 | 25 | 7 | 127 |
| 16 | 120 | `high_k1` | 1 | P-TPN | 1 | 1 | 0 | 0 |
| 16 | 120 | `high_k1` | 1 | Lit-pTPN (ceiling-split) | 1 | 1 | 0 | 0 |
| 16 | 120 | `high_k1` | 1 | Lit-pTPN (shared-predicate) | 2 | 2 | 0 | 0 |
| 16 | 120 | `high_k1` | 1 | C-TPN (UPPAAL static) | 2 | 1 | 0 | 0 |
| 16 | 120 | `high_k1` | 1 | SwTPN (Inhibitor Net) | 4 | 4 | 0 | 120 |
| 16 | 120 | `mid_multi_half` | 8 | P-TPN | 8 | 8 | 0 | 0 |
| 16 | 120 | `mid_multi_half` | 8 | Lit-pTPN (ceiling-split) | 8 | 8 | 0 | 0 |
| 16 | 120 | `mid_multi_half` | 8 | Lit-pTPN (shared-predicate) | 17 | 31 | 8 | 0 |
| 16 | 120 | `mid_multi_half` | 8 | C-TPN (UPPAAL static) | 9 | 23 | 8 | 0 |
| 16 | 120 | `mid_multi_half` | 8 | SwTPN (Inhibitor Net) | 308 | 308 | 8 | 212 |
