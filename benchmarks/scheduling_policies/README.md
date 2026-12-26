# Scheduling Policies Benchmark (`benchmarks/scheduling_policies`)

Isolated benchmark suite evaluating all real-time scheduling policies supported by **PrioritizedTPN** on matched, policy-valid workloads: **Fixed-Priority Resume**, **Fixed-Priority Restart**, **Non-Preemptible Fixed**, **Mixed Preemptible/Non-Preemptible Segments**, **RM**, **DM**, **EDF** (uniprocessor & multicore precedence), **LLF**, **FIFO**, **Tie-Breaking Modes (`fifo` vs `arbitrary`)**, and **Heterogeneous Per-Core Policies + Hardware ISR Overlay**.

## Cases (13 Cases)

| ID | Group | Policy | Highlight |
| :--- | :--- | :--- | :--- |
| `01_fixed_resume` | `preemption` | `fixed_prior_with_resume` | Preempted work freezes stopwatch and resumes |
| `02_fixed_restart` | `preemption` | `fixed_prior_with_restart` | Same workload under restart semantics (resets clock on preemption) |
| `03_fixed_non_preemptible` | `preemption` | `fixed` (`preemptible: false`) | Same workload with non-preemptible execution blocking |
| `04_fixed_mixed_segments` | `preemption` | `fixed` | Mixed preemptible + non-preemptible segments with segment priority boost |
| `05_rm_constrained_deadline` | `static_prio` | `rm` | Rate Monotonic baseline on constrained-deadline (`D < P`) task set |
| `06_dm_constrained_deadline` | `static_prio` | `dm` | Exact same task set under Deadline Monotonic (rescues constrained deadline) |
| `07_edf_high_utilization` | `dynamic_prio` | `edf` | High-utilization (`U = 0.971`) periodic set schedulable under EDF |
| `08_edf_multicore_precedence` | `dynamic_prio` | `edf` | 2-core EDF with dependency-driven precedence chain |
| `09_llf_laxity_preemption` | `dynamic_prio` | `llf` | Deterministic-segment dynamic Least-Laxity-First scheduling |
| `10_fifo_multicore_arrival` | `fifo` | `fifo` | 2-core non-preemptive FIFO arrival-order scheduling |
| `11_tie_mode_fifo` | `tie_mode` | `fixed` (`tie_mode: fifo`) | Equal-priority tasks ordered deterministically by arrival |
| `12_tie_mode_arbitrary` | `tie_mode` | `fixed` (`tie_mode: arbitrary`) | Identical tasks under arbitrary tie-breaking (explores both orders) |
| `13_hetero_mixed_policies_isr` | `hetero` | `edf` / `fixed` / `fifo` + ISR | 3-core heterogeneous speed scaling + mixed per-core policies + maskable ISR |

## Standalone Execution

```bash
python benchmarks/scheduling_policies/run.py
python benchmarks/scheduling_policies/run.py --group preemption static_prio dynamic_prio
python run.py bench scheduling_policies
```

All outputs are isolated in `out/benchmarks/scheduling_policies/`.
