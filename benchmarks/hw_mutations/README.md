# HW Motivating-Example Mutation Benchmark (`benchmarks/hw_mutations`)

Isolated benchmark suite built by systematically mutating the canonical motivating example `hw.json` (`A(p97,[4,6],P=20) --1--> B(p98,[2,3])`, `F(p96,[2,10])` on 1 CPU) along **one formal semantic dimension at a time** — communication delay, preemption count, priority ordering, polyhedral jitter cancellation, release jitter, restart vs. resume, non-preemptibility, CRPD recovery cost, periodic starvation, sporadic inter-arrival, shared mutex with PIP, and dual-core offload.

## Mutation Matrix (15 Cases)

| ID | Group | Mutation Applied to `hw` | Focus Task |
| :--- | :--- | :--- | :--- |
| `01_hw_baseline` | `baseline` | Canonical `hw.json` (`A--1-->B`, `F=[2,10]`, `P=20`) | `F` |
| `02_hw_zero_comm` | `comm` | Communication delay `1 -> 0` (direct arc fusion) | `F` |
| `03_hw_comm2` | `comm` | Communication delay `1 -> 2` | `F` |
| `04_hw_comm_interval` | `comm` | Non-deterministic communication delay `[1, 3]` | `F` |
| `05_hw_multi_preempt` | `preemption` | Longer `F=[12,14]` spanning multiple `A/B` preemptions (DBM 35 vs LP 32) | `F` |
| `06_hw_prio_swap` | `priority` | Swap `A` and `F` priorities (`F=97 > A=96`, `B=98`) | `F` |
| `07_hw_jitter_cancel` | `polyhedral` | Polyhedral jitter-cancellation stopwatch variant (`[11,11]` vs DBM `19`) | `L` |
| `08_hw_release_jitter` | `release` | Add periodic release jitter `jitter=2` to `A` | `F` |
| `09_hw_restart_policy` | `policy` | Switch preemption policy to `fixed_prior_with_restart` | `F` |
| `10_hw_non_preemptible_f` | `policy` | Mark `F` non-preemptible (`preemptible: false`) | `B` |
| `11_hw_crpd_recovery` | `crpd` | Enable CRPD `preemption_cost: 1` | `F` |
| `12_hw_starvation_tight_period` | `starvation` | Tighten `A` period to `6` (`A=[4,4], B=[2,2], comm=0`) starving `F` | `F` |
| `13_hw_sporadic_release` | `release` | Change `A` from periodic to sporadic (`min_inter_arrival=20`) | `F` |
| `14_hw_shared_mutex_pip` | `resource` | Add shared `mutex1` between `A` and `F` under `policy: pip` | `F` |
| `15_hw_dual_core_offload` | `platform` | Offload `F` to core 1 (`num_cpus=2`, zero interference) | `F` |

## Standalone Execution

```bash
python benchmarks/hw_mutations/run.py
python benchmarks/hw_mutations/run.py --group baseline comm preemption polyhedral
python run.py bench hw_mutations
```

All outputs are isolated in `out/benchmarks/hw_mutations/`.
