# Cross-Tool Benchmark Comparison (`hw.json` Suite)

This directory contains apples-to-apples aligned models, five targeted perturbation cases (including the polyhedral stopwatch counterexample `hw_jitter_cancel`), portable hybrid Windows/Docker runner scripts, and formal model comparisons for **PrioritizedTPN** against **UPPAAL 5.0.0**, **Oris / Sirio 2.0.5**, **Roméo 3.10.13 (CLI)**, **PToPNer**, and **TINA 4.0.0** (GUI-only CPN Tools is excluded).

- **Formal Model & 6-Case Evaluation Report**: [COMPARISON.md](./COMPARISON.md)
- **External Tools Setup & Official Download URLs**: [../tools/README.md](../tools/README.md)
- **Canonical Baseline Model**: [test/fixtures/motivating-examples/hw.json](../../test/fixtures/motivating-examples/hw.json)
- **Perturbation Cases**: [cases/](./cases) (`hw_zero_comm.json`, `hw_comm2.json`, `hw_multi_preempt.json`, `hw_prio_swap.json`, `hw_jitter_cancel.json`)

## Quick Reproduction (Portable Paths)

Place extracted tool binaries under `benchmarks/tools/<tool>/` as documented in [../tools/README.md](../tools/README.md), or pass overrides via environment variables (`PTPN_BIN`, `UPPAAL_VERIFYTA`, `ORIS_HOME`, `JDK24_HOME`, `ROMEO_CLI`, `PTOPNER_BIN`, `TINA_TGZ`, `TINA_CONTAINER`).

```powershell
# 1. One-time deployment of Linux TINA 4.0.0 into Docker container `ubuntu-test`:
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\tina\setup_ubuntu_test.ps1

# 2. Run all 6 cases across all 6 tools:
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\run_benchmarks.ps1

# Or run a single case (e.g., the DBM vs. Path-LP counterexample):
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\run_benchmarks.ps1 -Case hw_jitter_cancel
```

See [COMPARISON.md](./COMPARISON.md) for the complete analysis of Reset vs. Freeze-and-Resume semantics, Stage 1 DBM vs. Stage 2 Continuous Path-LP exactness (`[11, 11]` vs. UPPAAL's `[6, 13]`), and all observed metrics.
