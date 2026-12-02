# Cross-Tool Benchmark Comparison (`hw.json`)

This directory contains equivalent models and reproduction instructions for comparing **PrioritizedTPN** against 6 external verification/Petri-net tools on the canonical example [test/fixtures/motivating-examples/hw.json](../../test/fixtures/motivating-examples/hw.json).

## Third-Party Tool Policy (Why Binaries Are Not Committed)

Proprietary/academic installers and third-party JARs (`UPPAAL`, `Oris/Sirio`, `CPN Tools`, `Tina`, `Romeo`) are **not** stored in Git due to redistribution licenses and GitHub file-size limits. Instead:

- Model files, query files, and Java/script drivers are tracked under `benchmarks/hw_comparison/`.
- Local tool installations and build directories (`build*/`, `tools/`, `*.exe`, `*.jar`) remain outside Git.
- Open-source **PToPNer** (<https://github.com/kevindadi/PToPNer>) can be cloned and built locally via CMake (for example under `build-bench/PToPNer`).
- **Oris / Sirio 2.0.5** JARs target **Java 24** (`class version 68`), so compile/run with JDK 24+.
- **UPPAAL 5.0.0** requires a locally activated license (GUI wizard or `lease-update.ps1`) before `verifyta.exe` can run.
- **CPN Tools 4.0.0** relies on its interactive GUI (`cpntools.exe`) with no standalone headless CLI verifier.

## Benchmark Overview (`hw.json`)

Single CPU, 1 core, fixed-priority preemptive scheduling:
- `A`: priority `97`, WCET/BCET `[4, 6]`, period `20`, initial release, edge `A -> B`
- `B`: priority `98` (highest), WCET/BCET `[2, 3]`, triggered by `A`
- `F`: priority `96` (lowest), WCET/BCET `[2, 10]`, one-shot initial release
- Ground truth (`PrioritizedTPN`): `A` `[4, 6]`, `B` `[2, 3]`, `F` `[bcrt=8, wcrt=19]`, interference `9`, max preemptions `1`, `0` deadlocks, schedulable.

## Tools, Models, and CLI Commands

| Tool | Files | CLI Command / Execution Notes | Observed Result (`hw.json`) |
| :--- | :--- | :--- | :--- |
| **PrioritizedTPN** | `test/fixtures/motivating-examples/hw.json` | `ptpn.exe analyze -f test\fixtures\motivating-examples\hw.json --diagnostics json` | `9` states / `9` transitions, `F:[8, 19]`, `41.35 ms` |
| **Romeo 3.10.13** | `romeo/hw.cts` (CLI), `romeo/hw.xml` (GUI) | `romeo-cli.exe benchmarks\hw_comparison\romeo\hw.cts` | `7` states / `7` transitions, `AF[0,19]` true, `AF[0,18]` false (`WCRT=19`), `EF[0,8]` true, `EF[0,7]` false (`BCRT=8`), `33.59 ms` |
| **Oris / Sirio 2.0.5** | `oris/RunHwSirio.java`, `oris/hw.xpn` | Compile & run `RunHwSirio.java` with JDK 24 and `-cp "<ORIS_HOME>\*"` | `includeAge=false`: `7` states / `7` transitions (`20 ms`); `includeAge=true`: `F:[8, 19]` (`4 ms`; `174.07 ms` wall) |
| **PToPNer** | `ptopner/hw.ppn` | `ptopner.exe verify benchmarks\hw_comparison\ptopner\hw.ppn --json` | `14` states / `13` markings, single-point WCET (`6/3/10`), `AF<=19` true, `AF<=18` false (`WCRT=19`), `568.75 ms` |
| **Tina 4.0.0** | `tina/hw.net`, `tina/hw_bounded.net`, `tina/hw_wcrt_check.net` | `tina.exe -S -s 0 -q benchmarks\hw_comparison\tina\hw_bounded.net` / `-S -sw` | `-S`: `8` classes / `9` transitions (`41.11 ms`, DBM over-approx); `-S -sw`: `9` classes / `11` transitions (`49.45 ms`, drops stopwatches); `-W` crashes on Windows & drops `pr` |
| **UPPAAL 5.0.0** | `uppaal/hw.xml`, `uppaal/hw.q` | `verifyta.exe -s -u benchmarks\hw_comparison\uppaal\hw.xml benchmarks\hw_comparison\uppaal\hw.q` | Skipped pending local license activation |
| **CPN Tools 4.0.0** | `cpntools/hw.cpn` | Open `cpntools/hw.cpn` in `cpntools.exe` GUI | Skipped (GUI-only, no standalone CLI) |
