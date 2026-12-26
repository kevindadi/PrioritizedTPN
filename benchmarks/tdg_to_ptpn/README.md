# TDG to P-TPN Lowering Benchmark (`benchmarks/tdg_to_ptpn`)

Isolated benchmark suite evaluating **Task Dependency Graph (TDG) → Priority Time Petri Net (P-TPN)** isomorphic lowering (`L_min`): structural compactness (`places`, `transitions`, `arcs`, `T1`/`T2` split, active clock dimensions), pure lowering latency (`--no-analysis --export-ptpn`), and downstream SCG explorability across every supported TDG language construct.

## Covered Constructs (12 Cases)

| ID | Case File | Construct Evaluated |
| :--- | :--- | :--- |
| `01_single_task_baseline` | `cases/01_single_task_baseline.json` | Minimal 1-task periodic `L_min` baseline (exact `2P / 2T`) |
| `02_serial_chain_zero_vs_delay` | `cases/02_serial_chain_zero_vs_delay.json` | Zero-delay `[0,0]` arc fusion vs. delayed `[2,4]` buffer+transition |
| `03_and_fork_join_collapse` | `cases/03_and_fork_join_collapse.json` | Lossless collapse of pure `[0,0]` control fork/join vs. delayed sync nodes |
| `04_xor_branch_choice` | `cases/04_xor_branch_choice.json` | Competing XOR `branch` edges + OR-join (`join_policy: "or"`) |
| `05_periodic_offset_jitter_sporadic` | `cases/05_periodic_offset_jitter_sporadic.json` | Periodic, phase-locked `offset+jitter`, and `sporadic` (`min_inter_arrival`) |
| `06_mutex_2k1_nested_locks` | `cases/06_mutex_2k1_nested_locks.json` | 1-lock (`3`-segment) and 2-lock LIFO nested (`5`-segment) chains |
| `07_explicit_segments_self_suspend` | `cases/07_explicit_segments_self_suspend.json` | Explicit `segments`: off-CPU `suspend` + hand-over-hand non-nested locking |
| `08_dataflow_register_and_chains` | `cases/08_dataflow_register_and_chains.json` | Non-blocking `dataflow` edges (0-delay & delayed commit) + DataAge/Reaction chains |
| `09_bounded_fifo_channels` | `cases/09_bounded_fifo_channels.json` | Bounded FIFO `channel` edges (`buffer_size`, `initial_tokens`, `drop` vs `queue`) |
| `10_hetero_cores_speed_profiles` | `cases/10_hetero_cores_speed_profiles.json` | Heterogeneous `cores` speed scaling + `time_by_core_type` |
| `11_isr_maskable_nmi_overlay` | `cases/11_isr_maskable_nmi_overlay.json` | Maskable/nested ISR, NMI, `disable_irq` critical section, and `triggers` |
| `12_crpd_preemption_recovery` | `cases/12_crpd_preemption_recovery.json` | Per-core CRPD `preemption_cost` recovery transition attachment |

## Standalone Execution

```bash
# Run pure lowering (3x median latency + DOT P/T/A counts) + SCG validation
python benchmarks/tdg_to_ptpn/run.py

# Pure lowering only (skip SCG exploration)
python benchmarks/tdg_to_ptpn/run.py --lower-only

# Run selected cases or via root runner
python benchmarks/tdg_to_ptpn/run.py --case 06_mutex 07_explicit
python run.py bench tdg_to_ptpn
```

All outputs are isolated in `out/benchmarks/tdg_to_ptpn/` (`artifacts/`, `summary.json`, `summary.csv`).
