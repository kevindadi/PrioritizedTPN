# Lock Protocols Benchmark (`benchmarks/lock_protocols`)

Isolated benchmark suite comparing real-time resource-sharing and lock protocols on matched contention topologies: **plain mutex (`fixed`)**, **Priority Inheritance Protocol (`pip`)**, **Priority Ceiling Protocol (`pcp`)**, **Stack Resource Policy (`srp`)**, **RTOS spinlocks (`spin` / `disable_irq`)**, **counting semaphores (`semaphore`)**, and **explicit hand-over-hand locking**.

## Cases (10 Cases)

| ID | Group | Protocol / Mechanism | Focus Phenomenon |
| :--- | :--- | :--- | :--- |
| `01_mutex_plain_priority_inversion` | `inversion` | `fixed` (plain mutex) | 3-task single-core priority inversion baseline (`M` delays `H`) |
| `02_pip_direct_inheritance` | `inversion` | `pip` | Same topology under PIP (`L` inherits `H`'s priority, blocking `M`) |
| `03_pip_transitive_chain` | `pip` | `pip` | 4-task transitive inheritance chain (`H -> m1 -> M1 -> m2 -> L`) |
| `04_pip_low_segment_override` | `pip` | `pip` | Inheritance across a critical section whose segment priority is lowered |
| `05_fixed_crossed_locks_deadlock` | `deadlock` | `fixed` (plain mutex) | Crossed nested locks (`T1: m1→m2`, `T2: m2→m1`) triggering deadlock |
| `06_pcp_crossed_locks_deadlock_free` | `deadlock` | `pcp` | Identical crossed-lock topology prevented from deadlocking by PCP ceiling |
| `07_srp_single_core_ceiling` | `srp` | `srp` | Same 3-task topology under SRP admission-time ceiling blocking |
| `08_srp_multicore_isolation` | `srp` | `srp` | 2-core SRP verifying core-0 ceiling does not spuriously block core-1 |
| `09_spinlock_and_irq_spinlock` | `spinlock` | `fixed` + `spin` | Non-preemptible spinlock busy-occupancy + `disable_irq` ISR masking |
| `10_semaphore_and_hand_over_hand` | `resources` | `fixed` + `semaphore` | Capacity-2 counting semaphore + explicit-segment hand-over-hand lock coupling |

## Standalone Execution

```bash
python benchmarks/lock_protocols/run.py
python benchmarks/lock_protocols/run.py --group inversion deadlock
python run.py bench lock_protocols
```

All outputs are isolated in `out/benchmarks/lock_protocols/`.
