# Experiment 3: Costless Witness Decomposition and Fixed Recovery-Cost Sensitivity

This directory implements and executes Order 3 of the PrioritizedTPN supplementary experimental evaluation.

## Reproduction (from Repository Root)

```powershell
# 1. Build ptpn CLI and C++ test suite
cmake --build build-vs --config Release --target ptpn ptpn_test --parallel

# 2. Run C++ unit and acceptance tests
ctest --test-dir build-vs -C Release --output-on-failure

# 3. Run full Experiment 3 suite (costless decomposition + recovery sensitivity & rescheduling)
python benchmarks/supp_experiments/exp3_decomposition_recovery/run_exp3.py
```

## Recovery Cost Semantics Disclosure

- Recovery cost `delta` represents a fixed uniform penalty per true continuous post-service resumption (`Response Time under Fixed Recovery Cost`), NOT platform-measured hardware CRPD.
- Each recovery interval `[delta, delta]` runs as **preemptible** processor service at the target segment's priority on its assigned core.
- Fractional sensitivity levels `{0.0, 0.5, 1.0}` are evaluated via exact integer scaling (`x2`, i.e., `--recovery-cost {0, 1, 2}`).

## Outputs (`results/`)

- `exp3_costless_decomposition.csv` & `exp3_costless_traces.json`: Costless `R = Q + C + S (+ extra)` decomposition, resumption counts, and witness event breakdowns for ABF (`hw.json`), all 4 canonical trajectories, uncompleted starvation, and S-Bench (`a..f`).
- `exp3_recovery_sensitivity.csv`: Per-`delta` rescheduled WCRT compared against zero-cost baseline, conservative fixed-point RTA upper bound, independent discrete-event reference simulation, and post-hoc diagnostic `R(0) + N_0 * delta`.
- `exp3_run_metadata.json` & `REPORT.md`: Provenance metadata and formatted report.
