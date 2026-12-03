# Round-2 Evaluation Report (E1-E5)

Generated automatically by `benchmarks/round2_evaluation/run_round2_suite.py`.
External UPPAAL C-TPN status: `skipped` (verifyta binary not found under benchmarks/tools/uppaal or UPPAAL_VERIFYTA).

## E1. Unified Observation Points, C-TPN Comparison, and 6-Case Matrix

PrioritizedTPN measures task response relative to release (`[BCRT, WCRT]` over `t_comp - t_rel`). On the motivating example `hw`, `TaskF` satisfies `t_disp - t_rel in [4, 6]` (initial wait before A completes) and `t_comp - t_disp in [4, 13]` (dispatch-to-completion), yielding release-to-completion `F:[8, 19]`. Notice how `benchmarks/round2_evaluation/uppaal/ctpn_hw.xml` explicitly tracks both `TaskF.respF` (`[8, 19]`) and `TaskF.dispRespF` (`[4, 13]`) using Nigro & Cicirelli (2024) C-TPN suspension predicates `susp_F() = readyA || readyB`.

| Case | PrioritizedTPN Exact-LP | PrioritizedTPN `--no-exact-wcrt` | Time Exact / Raw (ms) | UPPAAL 5.0.0* | Oris/Sirio 2.0.5* | Romeo 3.10.13 CLI* | PToPNer* | TINA 4.0.0* |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `hw_zero_comm` | 7/7, `F:[8, 19]`, `exact_lp` | `F:[8, 19]`, `exact=False`, `dbm_overapproximation` | 23.18 / 21.31 | F:[8,19] (MAY, 6/7) | F:[8,19] (exact, 7/7) | F:[8,19] (7/7) | WCRT(F)=19 (WCET-only, 14/13) | -W:7/7 (no pr) / -S:7/7 |
| `hw` | 9/9, `F:[8, 19]`, `exact_lp` | `F:[8, 19]`, `exact=False`, `dbm_overapproximation` | 26.22 / 23.55 | F:[8,19] (MAY, 8/9) | Spurious F:[9,20] (Reset, 9/10) | Wrong BCRT=9, AF[0,20]=F (Reset) | WCRT(F)=19 (WCET-only, 17/16) | -W:9/9 (no pr) / -S:9/9 |
| `hw_comm2` | 10/11, `F:[6, 19]`, `exact_lp` | `F:[6, 19]`, `exact=False`, `dbm_overapproximation` | 27.77 / 26.82 | F:[6,19] (MAY) | Spurious [10,20] (Reset) | AF[0,21]=F (Reset) | WCRT=19 (misses BCRT=6) | -W:10/11 (no pr) / -S:10/11 |
| `hw_multi_preempt` | 15/17, `F:[18, 32]`, `exact_lp` | `F:[18, 35]`, `exact=False`, `dbm_overapproximation` | 25.15 / 22.45 | F:[18,32] (MAY) | False starvation (Reset) | False starvation AF[0,100]=F (Reset) | WCRT(F)=32 (WCET-only, 26/25) | -W:9/9 / -S:9/9 |
| `hw_prio_swap` | 10/11, `A:[4, 16]`, `F:[2, 10]`, `exact_lp` | `A:[4, 16]`, `exact=False`, `dbm_overapproximation` | 27.47 / 23.3 | F:[2,10], A:[4,16] (MAY) | F:[2,10], A:[4,6]/[6,16] | AF[0,10](F)=T, AF[0,16](A)=T | WCRT(A)=16, F=10 | -W:9/11 (wrong prio) / -S:5/5 |
| `hw_jitter_cancel` | 25/29, `L:[11, 11]`, `exact_lp` | `L:[6, 19]`, `exact=False`, `dbm_overapproximation` | 26.04 / 23.04 | L:[6,13] false miss <=11 (DBM) | Spurious L:[15,15] (Reset) | False miss AF[0,11]=F (Reset) | Single offset H1=3 only (90/89) | Hits -c 100 limit (100/117) |

*Columns marked with `*` cross-reference the 6-tool measurements already recorded in `benchmarks/hw_comparison/COMPARISON.md` using the aligned models under `benchmarks/hw_comparison/`.*

## E2. Multicore Lock Modes: Busy Spin-Wait vs. Suspending Mutex

| Case | Lock Kind | States / Trans | `SpinH` WCRT | `SpinH` `worst_spin_wait` | `LocalL` WCRT | `LocalL` `worst_interference` | `OtherH` WCRT | exact |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `e2_spin_lock` | `spin` | 10 / 9 | 9 | **4** | **11** | 9 | 6 | `True` |
| `e2_mutex_lock` | `mutex` | 10 / 9 | 9 | **0** | **3** | 1 | 6 | `True` |

## E3. Resource Sharing Protocols: Fixed vs. PIP vs. Original PCP

### E3a. Classic 3-Task Priority Inversion (`L`, `M`, `H` on 1 Core)

| Case | Policy | States / Trans | Deadlocks | `H` WCRT | `L` WCRT | `M` WCRT | `H` `worst_blocking` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `e3_prio_inv_fixed` | `fixed` | 22 / 25 | 0 | **7** | 7 | 4 | 6 |
| `e3_prio_inv_pip` | `pip` | 22 / 25 | 0 | **3** | 3 | 6 | 2 |
| `e3_prio_inv_pcp` | `pcp` | 22 / 25 | 0 | **3** | 3 | 6 | 2 |

### E3b. Crossed Nested Locks (`T1: mutex1->mutex2`, `T2: mutex2->mutex1`)

| Case | Policy | States / Trans | Global Deadlocks | `T1` `[BCRT, WCRT]` | `T2` `[BCRT, WCRT]` | Schedulability |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `e3_crossed_fixed` | `fixed` | 9 / 8 | **1** | [inf, inf] | [inf, inf] | `unschedulable` |
| `e3_crossed_pip` | `pip` | 9 / 8 | **1** | [inf, inf] | [inf, inf] | `unschedulable` |
| `e3_crossed_pcp` | `pcp` | 18 / 18 | **0** | [3, 3] | [4, 4] | `schedulable` |

## E4. Same-Workload Scheduling Policies (RM vs. EDF vs. FIFO) & EDF DAG with AND-Join

Same single-core periodic workload with offset+jitter (`T_mid`: P=12,D=8,C=4; `T_urgent`: P=12,off=1,jit=1,D=4,C=2; `T_long`: P=24,D=16,C=5; utilization U = 0.71):

| Case | Policy | States / Trans | `T_urgent` (D=4) | `T_mid` (D=8) | `T_long` (D=16) | Schedulability |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `e4_workload_fixed` | `fixed` | 17 / 18 | [2, 5] (misses) | [4, 4] (meets) | [11, 11] (meets) | **`unschedulable`** |
| `e4_workload_edf` | `edf` | 21 / 23 | [2, 2] (meets) | [6, 7] (meets) | [11, 11] (meets) | **`schedulable`** |
| `e4_workload_fifo` | `fifo` | 21 / 22 | [2, 10] (misses) | [4, 9] (misses) | [5, 9] (meets) | **`unschedulable`** |

**2-Core Lock-Free EDF DAG + AND-Join (`e4_edf_dag_and_join`)**: 10 states / 11 transitions, `schedulability=schedulable`, `D=[2, 2]`, `E=[4, 6]` (interference=2), end-to-end chain `e2e=[7, 7]` (`verdict=meets`, `exact=True`).

## E5. Exactness & Soundness Ablation (`Default Exact-LP` vs. `--no-exact-wcrt` Raw-DBM)

| Case | Task | Mode | States / Trans | WCRT | `wcrt_lb` | `completed_wcrt_lb` | `non_completion_certified` | `wcrt_exact` | Evidence / Reason | Verdict | ms |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `hw_jitter_cancel` | `L` | `exact_lp` | 25 / 29 | 11 | 11 | 11 | `False` | `True` | `exact_lp` | `meets` | 26.04 |
| `hw_jitter_cancel` | `L` | `raw_dbm` | 25 / 29 | 19 | 6 | 6 | `False` | `False` | `bounded_interval` (`dbm_overapproximation`) | `unknown` | 23.04 |
| `e5_starvation_positive` | `L` | `exact_lp` | 9 / 12 | inf | inf | inf | `True` | `False` | `non_completion_certificate` | `misses` | 35.47 |
| `e5_starvation_positive` | `L` | `raw_dbm` | 9 / 12 | inf | inf | inf | `False` | `False` | `undecided` (`unverified_cycle`) | `unknown` | 87.09 |
| `e5_separated_lb_vs_starvation` | `L` | `exact_lp` | 16 / 19 | inf | inf | 2 | `True` | `False` | `non_completion_certificate` | `misses` | 89.25 |
| `e5_separated_lb_vs_starvation` | `L` | `raw_dbm` | 16 / 19 | inf | inf | inf | `False` | `False` | `undecided` (`unverified_cycle`) | `unknown` | 92.7 |
| `s_bench_c` | `F` | `exact_lp` | 23 / 27 | 8 | 8 | 8 | `False` | `True` | `exact_lp` | `n/a` | 100.58 |
| `s_bench_c` | `F` | `raw_dbm` | 23 / 27 | 8 | 8 | 8 | `False` | `True` | `exact_dbm` | `n/a` | 89.23 |
| `l_bench_10t_2c` | `T09` | `exact_lp` | 20 / 22 | 2 | 2 | 2 | `False` | `True` | `exact_lp` | `n/a` | 99.84 |
| `l_bench_10t_2c` | `T09` | `raw_dbm` | 20 / 22 | 2 | 2 | 2 | `False` | `True` | `exact_dbm` | `n/a` | 93.66 |
| `l_bench_20t_4c` | `T19` | `exact_lp` | 99 / 131 | 2 | 2 | 2 | `False` | `True` | `exact_lp` | `n/a` | 114.18 |
| `l_bench_20t_4c` | `T19` | `raw_dbm` | 99 / 131 | 2 | 2 | 2 | `False` | `True` | `exact_dbm` | `n/a` | 86.28 |
| `l_bench_30t_6c` | `T29` | `exact_lp` | 410 / 613 | 2 | 0 | inf | `False` | `False` | `undecided` (`prefix_unverified`) | `n/a` | 662.66 |
| `l_bench_30t_6c` | `T29` | `raw_dbm` | 410 / 613 | 2 | 2 | 2 | `False` | `True` | `exact_dbm` | `n/a` | 86.69 |

All per-task and per-chain raw metrics are saved in `round2_results.json` and flattened in `round2_ablation.csv` (318 task-mode rows total across 29 models).
