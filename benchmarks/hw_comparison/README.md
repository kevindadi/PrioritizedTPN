# Cross-Tool Benchmark Comparison (`hw.json`)

This directory contains apples-to-apples aligned models and reproduction instructions for comparing **PrioritizedTPN** against external verification/Petri-net tools on the canonical example [test/fixtures/motivating-examples/hw.json](../../test/fixtures/motivating-examples/hw.json) (including the off-CPU `A_to_B [1, 1]` communication delay).

## Third-Party Tool Policy (Why Binaries Are Not Committed)

Proprietary/academic installers and third-party JARs (`UPPAAL`, `Oris/Sirio`, `CPN Tools`, `Tina`, `Romeo`) are **not** stored in Git due to redistribution licenses and GitHub file-size limits. Instead:

- Model files, query files, and Java/script drivers are tracked under `benchmarks/hw_comparison/`.
- Local tool installations and build directories (`build*/`, `tools/`, `*.exe`, `*.jar`) remain outside Git.
- Open-source **PToPNer** (<https://github.com/kevindadi/PToPNer>) can be cloned and built locally via CMake (for example under `build-bench/PToPNer`).
- **Oris / Sirio 2.0.5** JARs target **Java 24** (`class version 68`), so compile/run with JDK 24+.
- **UPPAAL 5.0.0** requires a locally activated license (GUI wizard or `lease-update.ps1`) before `verifyta.exe` can run.

## Aligned Benchmark Semantics (`hw.json`)

Single CPU, 1 core, fixed-priority preemptive (`Resume` / stopwatch) scheduling:
- `A`: priority `97`, execution `[4, 6]`, period `20`, initial release, edge `A -> B` (`label: "1"` $\Rightarrow$ off-CPU `A_to_B [1, 1]`)
- `B`: priority `98` (highest), execution `[2, 3]`, triggered after `A_to_B [1, 1]`
- `F`: priority `96` (lowest), execution `[2, 10]`, one-shot initial release; runs 1 tick during the `A_to_B [1, 1]` gap, is preempted by `B`, and resumes afterwards
- Exact Ground Truth (`PrioritizedTPN`): `9` states / `9` transitions, `A:[4, 6]`, `B:[2, 3]`, `F:[bcrt=8, wcrt=19]`, interference `9`, max preemptions `1`, `0` deadlocks, schedulable.

## Tools, Models, and Aligned CLI Results

| Tool | Files | CLI Command / Execution Notes | Aligned Observed Result (`hw.json` + `A_to_B [1, 1]`) |
| :--- | :--- | :--- | :--- |
| **PrioritizedTPN** | `test/fixtures/motivating-examples/hw.json` | `ptpn.exe analyze -f test\fixtures\motivating-examples\hw.json --diagnostics json` | `9` states / `9` transitions, exact `A:[4,6]`, `B:[2,3]`, `F:[8, 19]`, `41.35 ms` |
| **UPPAAL 5.0.0** | `uppaal/hw.xml`, `uppaal/hw.q` | `verifyta.exe -s -u benchmarks\hw_comparison\uppaal\hw.xml benchmarks\hw_comparison\uppaal\hw.q` | `8` stored / `9` explored states, `A:[4,6]`, `B:[2,3]`, `F:[8,19]` (`MAY be satisfied` due to SWTA DBM over-approx), `74.44 ms` |
| **Oris / Sirio 2.0.5** | `oris/RunHwSirio.java`, `oris/hw.xpn` | Compile & run `RunHwSirio.java` with JDK 24 and `-cp "<ORIS_HOME>\*"` | `includeAge=false`: `9` states / `10` transitions (`20 ms`); `includeAge=true`: Restart semantics shifts `F` to `[9, 20]` and allows `A_fire` race (`181.75 ms` wall) |
| **Romeo 3.10.13** | `romeo/hw.cts` (CLI), `romeo/hw.xml` (GUI) | `romeo-cli.exe benchmarks\hw_comparison\romeo\hw.cts` | `9` states / `10` transitions (`33.08 ms`); CLI `.cts` Restart semantics shifts `BCRT` to `9` (`EF[0,8]=false, EF[0,9]=true`) and fails `AF[0,19]` / `AF[0,20]` |
| **PToPNer** | `ptopner/hw.ppn` | `ptopner.exe verify benchmarks\hw_comparison\ptopner\hw.ppn --json` | `17` states / `16` markings, single-point WCET (`6/3/10`) captures preemption (`B_preemptF`), `AF<=19` true, `AF<=18` false (`WCRT=19`), `616.43 ms` |
| **Tina 4.0.0** | `tina/hw.net`, `tina/hw_bounded.net`, `tina/hw_wcrt_check.net` | `tina.exe -S -s 0 -q benchmarks\hw_comparison\tina\hw_bounded.net` / `-S -sw` | `-S`: `11` classes / `13` transitions (`41.98 ms`, DBM over-approx; `hw.net` hits `-c 30` unbounded); `-S -sw`: `11` classes / `14` transitions (`38.79 ms`, drops stopwatches); `-W` crashes on Windows & drops `pr` |
| **CPN Tools 4.0.0** | `cpntools/hw.cpn` | Open `cpntools/hw.cpn` in `cpntools.exe` GUI | Skipped (GUI-only, no standalone CLI) |
