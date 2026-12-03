# Round-2 Experimental Evaluation Suite (`E1–E5`)

This directory provides a self-contained, reproducible evaluation suite covering all five experimental groups requested for the IEEE TSMC Systems Round-2 revision of **PrioritizedTPN**:

- **E1 — Formal Cross-Tool & C-TPN Comparison**: Unified 3-point observation timing ($t_{\text{rel}}, t_{\text{disp}}, t_{\text{comp}}$), Nigro & Cicirelli (2024) Constraint-TPN UPPAAL SWTA encodings ([uppaal/ctpn_hw.xml](./uppaal/ctpn_hw.xml), [uppaal/ctpn_hw_jitter_cancel.xml](./uppaal/ctpn_hw_jitter_cancel.xml)), and the 6-case comparison matrix alongside [../hw_comparison/COMPARISON.md](../hw_comparison/COMPARISON.md).
- **E2 — Multicore Spinlock vs. Suspending Mutex**: Direct comparison of `kind: "spin"` vs. `kind: "mutex"` under identical 2-core workloads (`e2_spin_lock.json` vs. `e2_mutex_lock.json`), measuring `worst_spin_wait` and local core interference.
- **E3 — Resource-Sharing Protocols (`Fixed` vs. `PIP` vs. `PCP`)**: 3-task priority inversion (`e3_prio_inv_*.json`) and 2-lock crossed nested acquisition deadlock avoidance (`e3_crossed_*.json`).
- **E4 — Scheduling Policies (`Fixed/RM` vs. `EDF` vs. `FIFO`) & Multi-Core EDF DAG**: Identical offset+jitter constrained-deadline periodic workload (`e4_workload_*.json`, utilization $U = 0.71$) plus a 2-core lock-free single-in-flight EDF DAG with `Fork` and `AND-Join` (`e4_edf_dag_and_join.json`).
- **E5 — Exactness & Soundness Ablation (`Default Exact-LP` vs. `--no-exact-wcrt`)**: Non-completion starvation certification via periodic fixed-point LP + 3-unroll concrete replay (`e5_starvation_positive.json`), separated `completed_wcrt_lb` vs. starvation (`e5_separated_lb_vs_starvation.json`), non-DBM jitter cancellation (`hw_jitter_cancel.json`), and scaling ablation across `s-bench` and `l-bench`.

## Unified Response-Time Observation Convention

All cross-tool numbers follow a single three-event definition for any job:

1. **Release ($t_{\text{rel}}$)**: arrival at the task's ready/entry place(s) (past periodic offset and release jitter).
2. **First Dispatch ($t_{\text{disp}}$)**: first time an execution segment receives CPU service (measured as initial wait $t_{\text{disp}} - t_{\text{rel}}$).
3. **Completion ($t_{\text{comp}}$)**: completion of the task's final execution segment.

`PrioritizedTPN` reports release-to-completion bounds $[t_{\text{comp}} - t_{\text{rel}}]$ by default (`[bcrt, wcrt]`). In [uppaal/ctpn_hw.xml](./uppaal/ctpn_hw.xml), both `TaskF.respF` ($[8, 19]$ from release) and `TaskF.dispRespF` ($[4, 13]$ from first dispatch) are queried side by side.

## Quick Reproduction

```powershell
# Run all E1-E5 models (auto-discovers build-vs/Release/ptpn.exe or PTPN_BIN)
python benchmarks/round2_evaluation/run_round2_suite.py

# Fast single-repeat run or custom binary override
python benchmarks/round2_evaluation/run_round2_suite.py --ptpn build-vs/Release/ptpn.exe --repeats 1
```

Outputs generated under `results/`:

- [results/REPORT.md](./results/REPORT.md) — formatted Markdown tables for E1–E5
- [results/round2_ablation.csv](./results/round2_ablation.csv) — flattened per-task CSV comparing Default Exact-LP vs. `--no-exact-wcrt`
- [results/round2_results.json](./results/round2_results.json) — complete raw diagnostics and metrics JSON

If UPPAAL `verifyta` is available via `UPPAAL_VERIFYTA`, `--verifyta`, or `benchmarks/tools/uppaal/`, the script also runs the C-TPN encodings in `uppaal/` automatically; otherwise it records `status: skipped` cleanly without failing.
