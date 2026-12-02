# Cross-Tool Benchmark Comparison (`hw.json` Suite)

This directory contains apples-to-apples aligned models, 4 perturbation cases, hybrid Windows/Docker automation scripts, and formal model comparisons for **PrioritizedTPN** against external verification/Petri-net tools (excluding GUI-only CPN Tools).

- **Detailed Chinese Model & Experimental Comparison Report**: [COMPARISON.md](./COMPARISON.md)
- **Canonical Baseline Model**: [test/fixtures/motivating-examples/hw.json](../../test/fixtures/motivating-examples/hw.json)
- **Correctness Variant Cases**: [cases/](./cases) (`hw_zero_comm.json`, `hw_comm2.json`, `hw_multi_preempt.json`, `hw_prio_swap.json`)

## Third-Party Tool Policy

Proprietary/academic installers and third-party JARs (`UPPAAL`, `Oris/Sirio`, `Tina`, `Romeo`, `CPN Tools`) are **not** committed to Git due to licenses and binary size limits:

- Model files, query files, Java/PowerShell runners, and Docker definitions are tracked under `benchmarks/hw_comparison/`.
- **Tina 4.0.0 Linux via Docker (`ubuntu-test`)**: Windows `tina.exe -W` crashes on polyhedral analysis, so Linux `tina-4.0.0-amd64-linux.tgz` is deployed into container `ubuntu-test` via [tina/setup_ubuntu_test.ps1](./tina/setup_ubuntu_test.ps1) and [tina/Dockerfile](./tina/Dockerfile).
- **Oris / Sirio 2.0.5**: JARs target **Java 24** (`class version 68`), so compile/run with JDK 24+.
- **UPPAAL 5.0.0**: requires an activated local license before invoking `verifyta.exe`.
- **PToPNer**: build from source (<https://github.com/kevindadi/PToPNer>) via CMake into e.g. `build-bench/PToPNer`.

## Quick Reproduction (Hybrid Windows + Docker `ubuntu-test`)

Run all 5 cases across all 6 tools:

```powershell
# One-time setup for Linux Tina in Docker container `ubuntu-test`:
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\tina\setup_ubuntu_test.ps1

# Run all 5 cases (hw_zero_comm, hw, hw_comm2, hw_multi_preempt, hw_prio_swap):
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\run_benchmarks.ps1

# Or run a single case:
powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\run_benchmarks.ps1 -Case hw_multi_preempt
```

See [COMPARISON.md](./COMPARISON.md) for the complete semantic matrix (Reset vs. Stopwatch Freeze-and-Resume) and all observed numbers across the 5 cases.
