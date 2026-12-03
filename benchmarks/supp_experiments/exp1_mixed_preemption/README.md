# Experiment 1: Mixed Preemption Semantics, Blocking, and Model Edit Effort

This directory implements and executes Order 1 of the PrioritizedTPN supplementary experimental evaluation.

## Reproduction (from Repository Root)

```powershell
# 1. Build ptpn CLI and C++ test suite
cmake --build build-vs --config Release --target ptpn ptpn_test --parallel

# 2. Run C++ unit and acceptance tests
ctest --test-dir build-vs -C Release --output-on-failure

# 3. Run full Experiment 1 suite (minimal traces, S-Bench/L-Bench paired sweep, split boundaries, edit effort)
python benchmarks/supp_experiments/exp1_mixed_preemption/run_exp1.py
```

## Outputs (`results/`)

- `exp1_minimal_traces.json` & `exp1_minimal_summary.csv`: hand-calculated acceptance cases (Cases 1-4, Arbitrary tie & zero-duration ordering, self-re-enabling protected segment).
- `exp1_paired_sweep_system.csv` & `exp1_paired_sweep_tasks.csv`: paired sweep over S-Bench (`a..f`) and L-Bench (`10t, 20t, 30t`), protecting shortest `0%`, `25%`, `50%` (`floor`) plus 3 fixed seeds (`1, 2, 3`).
- `exp1_split_boundary_pairs.csv`: added segment-boundary experiments separated from existing-boundary edits.
- `exp1_edit_effort.csv` & `exp1_edit_effort_trajectories.json`: trajectory-validated edit-effort comparison across P-TPN, literature pTPN, C-TPN (static UPPAAL template construction), and stopwatch-inhibitor nets (SwTPN) for `N in {4, 8, 16}`.
- `exp1_run_metadata.json` & `REPORT.md`: provenance metadata (git commit, model SHA-256 hashes, CLI flags, timing settings) and formatted report.
