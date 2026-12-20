# PrioritizedTPN (`ptpn`)

**PrioritizedTPN** is a C++20 design-stage real-time scheduling and timing verifier. It takes **Task Dependency Graph (TDG) JSON** specifications, lowers them into **Priority Time Petri Nets (P-TPN)**, and combines symbolic **DBM state-class reachability** with exact **continuous Path-LP certification (HiGHS)** to verify worst-case/best-case response times (WCRT/BCRT), deadline satisfaction, lock blocking/contention, starvation, deadlocks, and multi-core task allocation.

For formal lowering semantics, see [`doc/tdg-to-ptpn-lowering.md`](doc/tdg-to-ptpn-lowering.md). For benchmark suites, external tool setup, and pinned versions, see [`benchmarks/README.md`](benchmarks/README.md).

---

## Key Features

- **Scheduling & Resource Semantics**: Fixed-priority preemptive (resume/restart) and non-preemptible segments, RM/DM/EDF/FIFO/LLF, mutexes (PIP/PCP/SRP), and multicore RTOS spinlocks.
- **Exact Timing Certification**: SIMD-accelerated DBM state-class exploration paired with HiGHS Path-LP certification, plus cone projection, priority projection, symmetry reduction, and screening.
- **Design-Space Exploration**: Automated core allocation (`ptpn allocate`) combining MILP seeding with exact P-TPN verification.
- **Structured I/O**: TDG JSON input with JSON metrics/diagnostics, Mermaid (`.mmd`), and Graphviz (`.dot`) exports.

---

## Requirements

- **C++20 compiler**: MSVC v143+ / GCC 12+ / Clang 15+
- **CMake >= 3.27** and **Ninja** (or Visual Studio on Windows)
- **Python 3.9+** (for `run.py` and benchmark scripts)

All C++ dependencies (`nlohmann/json`, `CLI11`, `spdlog`, `fmt`, `unordered_dense`, `HiGHS`, `GoogleTest`) are bundled as Git submodules under `third_party/` for offline builds.

---

## Quick Start (`run.py`)

Clone with submodules and use the unified root script [`run.py`](run.py):

```bash
git clone --recurse-submodules <repo-url>
cd PrioritizedTPN

# One-click: build Release, run unit tests, CLI smoke checks, tool probe, and core TDG suites
python run.py
```

Common subcommands:

```bash
# Configure, build, and run unit tests
python run.py build --test

# Run unit tests only (optional CTest regex filter)
python run.py test
python run.py test -R PipelineGolden

# Run CLI smoke checks
python run.py smoke

# Probe ptpn and pinned external Petri net tools under benchmarks/tools/
python run.py probe

# Run core TDG benchmark suites (outputs written to out/suites/)
python run.py suites
python run.py suites --suites p-bench s-bench t-bench
python run.py suites --skip-suites --reviewer-case

# Run cross-tool benchmarks
python run.py hw --case hw_jitter_cancel
python run.py round3 --all --results-dir out/round3

# Clean generated outputs (add --build to also remove build directories)
python run.py clean
```

---

## Manual Build & Test

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 8
ctest --test-dir build --output-on-failure
```

*(Windows Ninja presets are also defined in [`CMakePresets.json`](CMakePresets.json).)*

---

## CLI Usage

```bash
# 1. Validate TDG JSON (allows pending WCET intervals)
./build/ptpn check -f benchmarks/fixtures/introduction/demo-pending.json --diagnostics json

# 2. Inspect resolved priorities, cores, lock segments, and fork/join semantics
./build/ptpn inspect -f benchmarks/fixtures/introduction/demo.json

# 3. Lower and analyze a TDG JSON model, exporting Mermaid, DOT, and metrics JSON
./build/ptpn analyze -f benchmarks/fixtures/motivating-examples/hw.json \
  --export-tdg hw.mmd \
  --export-ptpn hw.ptpn.dot \
  --export-scg hw.scg.dot \
  --export-metrics hw.metrics.json \
  --diagnostics json

# 4. Search multi-core allocations
./build/ptpn allocate -f benchmarks/fixtures/introduction/demo.json -o allocation.json --objective max-wcrt

# 5. Look up diagnostic codes (E-SYN-*, E-VAL-*, E-UNS-*, R-ANA-*, E-PERF-*)
./build/ptpn explain E-VAL-015
```

Common flags on `ptpn analyze` (alias `ptpn tdg`):

- `-m, --max-states N`: state-class exploration limit (default `10000`)
- `--reduction {none,upper-bound,cone,symmetry,screen}`: state-space reduction mode
- `--canonicalization {equality,max-lower,intersection}` / `--extrapolation` / `--horizon H` / `--stop-on-miss`
- `--priority-wcrt TASK` / `--response-dominance TASK`: focused single-task WCRT analysis
- `--policy POLICY` / `--tie {fifo,arbitrary}` / `--certify-periodic` / `--no-exact-wcrt`

---

## Docker Usage

Build the Linux container image offline from `third_party/`:

```bash
docker build -t prioritized-tpn:bench .
```

Local binaries under `benchmarks/tools/` are Windows builds and are excluded from the image. Mount **Linux** external tools and configure paths via environment variables or `PTPN_TOOLS_CONFIG`:

```bash
# Probe P-TPN and mounted Linux tools
docker run --rm \
  -v /path/to/linux-tools:/opt/tools:ro \
  -v "$(pwd)/out:/results" \
  -e BENCH_TOOLS_ROOT=/opt/tools \
  -e PTPN_RESULTS_DIR=/results \
  prioritized-tpn:bench --probe

# Run P-TPN CLI directly inside the container
docker run --rm --entrypoint ptpn prioritized-tpn:bench \
  analyze -f /workspace/benchmarks/fixtures/motivating-examples/hw.json --diagnostics json
```

See [`benchmarks/README.md`](benchmarks/README.md) for per-tool environment variables (`TINA_HOME`, `ROMEO_HOME`, `UPPAAL_HOME`, `ORIS_HOME`, `PTOPNER_BIN`, etc.) and official download URLs.

---

## License

See [LICENSE](LICENSE).
