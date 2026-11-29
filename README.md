# PTPN

**PTPN** (Priority Timed Petri Net) is a design-stage real-time scheduling and
timing analyzer. It lowers **TDG JSON** task dependency graphs into timed Petri
nets with priorities, preemption, and locks (`mutex*` / `spin*`), then explores
their **state-class reachability graphs** (DBM clock zones) to verify
worst-case response times (WCRT), deadlines, and schedulability before code is
implemented.

This repository is the **CLI and MCP engine**. The desktop workbench lives in
[RT-PN](https://github.com/kevindadi/RT-PN).

## Formats

- **Inputs**
  - **TDG JSON** (`.json`): structured task-system specification (CPUs,
    scheduling policy, `start` / `end` / `periodic` bindings, tasks, locks,
    `allowed_cores`, `fork` / `join` nodes, and directed edges). Tasks whose
    execution intervals are not yet known can declare
    `"wcet_kind": "pending"` with `"time": []`; `ptpn check` and
    `ptpn describe` accept them and report `pending_measurements`, while
    `ptpn tdg` and `ptpn allocate` require complete intervals.
  - **PTPN source** (`.ptpn`): direct low-level Priority Timed Petri Net input.
- **Exports**
  - **TDG Mermaid flowchart** (`.mmd` via `--export-tdg`): deterministic
    `flowchart LR` diagram grouped by core subgraphs for architecture and
    design review.
  - **Graphviz DOT** (`.dot` via `--export-ptpn` and `--export-scg`): lowered
    Petri net and symbolic state-class reachability graph with DBM clock zones.
  - **JSON** (`--export-metrics`, `--export-wcet`, `allocate -o`,
    `--diagnostics json`): WCRT, deadline verdicts, interference/blocking
    metrics, core utilization, Pareto allocations, and structured diagnostics.

## Build

Requirements: C++17, CMake >= 3.27, Ninja, Boost (`graph`, `filesystem`,
`thread`, `date_time`). `nlohmann/json`, `CLI11`, `spdlog`, `fmt`, and
`GoogleTest` are fetched at configure time.

```bash
./test/fixtures/build.py                 # bootstrap vcpkg if missing, configure + build
./test/fixtures/build.py --test          # build + ctest
ctest --test-dir build --output-on-failure
```

CI-style Linux build with system Boost:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Windows: open the repository in CLion/Visual Studio (`CMakePresets.json`
configures Ninja + vcpkg), or pass the vcpkg toolchain explicitly, for example
`-DCMAKE_TOOLCHAIN_FILE=D:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows`.

Docker (build context = repository root): `docker build -f Dockerfile -t ptpn .`.

## Usage

```bash
./build/ptpn check    -f test/fixtures/introduction/demo-pending.json --diagnostics json
./build/ptpn describe -f test/fixtures/introduction/demo.json
./build/ptpn tdg      -f test/fixtures/introduction/demo.json --export-tdg demo.mmd --export-metrics metrics.json
./build/ptpn allocate -f test/fixtures/introduction/demo.json -o allocation.json
./build/ptpn tdg      -f test/fixtures/motivating-examples/hw.json --export-ptpn net.dot --export-scg scg.dot
./build/ptpn ptpn     -f model.ptpn --export-scg scg.dot
./build/ptpn explain  E-VAL-015
./build/ptpn mcp
```

`ptpn check` validates TDG JSON models without lowering or analysis and reports
pending timing declarations. `ptpn describe` restates the effective scheduling
semantics (`policy`, computed RM/DM priorities, core mapping, lock segments,
release bindings, and fork/join versus alternative wiring). `ptpn explain CODE`
serves the diagnostic code catalog.

## Layout

- `src/` — JSON/PTPN parsers, TDG & Petri net models, lowering, DBM & state-class analysis, metrics, allocation, Mermaid/DOT/JSON exports, CLI, and MCP server
- `test/` — GoogleTest suites and fixtures (`test/fixtures/`, `test/golden/`)

## License

See [LICENSE](LICENSE).
