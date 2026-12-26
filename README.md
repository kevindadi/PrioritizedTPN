# PrioritizedTPN (`ptpn`)

**PrioritizedTPN** is a C++20 design-stage real-time scheduling and timing verifier. It takes **Task Dependency Graph (TDG) JSON** specifications, lowers them into **Priority Time Petri Nets (P-TPN)**, and combines symbolic **DBM state-class reachability** with exact **continuous Path-LP certification (HiGHS)** to verify worst-case/best-case response times (WCRT/BCRT), deadline satisfaction, lock blocking/contention, starvation, deadlocks, and multi-core task allocation.

For lowering semantics, see the header comments in [`src/lower/lower.cpp`](src/lower/lower.cpp). For benchmark suites, external tool setup, and pinned versions, see [`benchmarks/README.md`](benchmarks/README.md).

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

Clone with submodules and use the unified root script [`run.py`](run.py). All build variants are placed under `builds/` (e.g. `builds/release/bin/`, `builds/debug/bin/`, `builds/<variant>/bin/`):

```bash
git clone --recurse-submodules <repo-url>
cd PrioritizedTPN

# Default automated build: configure + build Release into builds/release/ and run core unit tests
python run.py

# Build Debug variant into builds/debug/ and run tests
python run.py --build-type Debug
```

Common subcommands:

```bash
# Configure, build into builds/<build-type>/ (or builds/<variant>/), and run unit tests
python run.py build --test
python run.py build --variant custom --build-type RelWithDebInfo --test

# Run core formal-semantics unit tests (optional CTest regex filter)
python run.py test
python run.py test -R Firing

# Full pipeline: build, unit tests, CLI smoke checks, tool probe, and core benchmarks
python run.py all

# Run CLI smoke checks
python run.py smoke

# Probe ptpn and pinned external Petri net tools under benchmarks/tools/
python run.py probe

# Run isolated benchmark suites (outputs written to out/benchmarks/<suite>/)
python run.py bench --list
python run.py bench tdg_to_ptpn
python run.py bench lock_protocols
python run.py bench scheduling_policies
python run.py bench scalability --group topology symmetry
python run.py bench hw_mutations
python run.py bench all

# Run multi-tool comparison benchmarks
python run.py bench multi_tool_hw --case hw_jitter_cancel
python run.py bench multi_tool_eval --all

# Clean generated outputs (add --build to also remove builds/)
python run.py clean
```

---

## Manual Build & Test

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release
```

*(Cross-platform Ninja presets targeting `builds/release` and `builds/debug` are defined in [`CMakePresets.json`](CMakePresets.json).)*

---

## CLI Usage

```bash
# 1. Validate TDG JSON (allows pending WCET intervals)
./builds/release/bin/ptpn check -f benchmarks/examples/demo-pending.json --diagnostics json

# 2. Inspect resolved priorities, cores, lock segments, and fork/join semantics
./builds/release/bin/ptpn inspect -f benchmarks/examples/demo.json

# 3. Lower and analyze a TDG JSON model, exporting Mermaid, DOT, and metrics JSON
./builds/release/bin/ptpn analyze -f benchmarks/hw_mutations/cases/01_hw_baseline.json \
  --export-tdg hw.mmd \
  --export-ptpn hw.ptpn.dot \
  --export-scg hw.scg.dot \
  --export-metrics hw.metrics.json \
  --diagnostics json

# 4. Search multi-core allocations
./builds/release/bin/ptpn allocate -f benchmarks/examples/demo.json -o allocation.json --objective max-wcrt

# 5. Look up diagnostic codes (E-SYN-*, E-VAL-*, E-UNS-*, R-ANA-*, E-PERF-*)
./builds/release/bin/ptpn explain E-VAL-015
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
  analyze -f /workspace/benchmarks/hw_mutations/cases/01_hw_baseline.json --diagnostics json
```

See [`benchmarks/README.md`](benchmarks/README.md) for per-tool environment variables (`TINA_HOME`, `ROMEO_HOME`, `UPPAAL_HOME`, `ORIS_HOME`, `PTOPNER_BIN`, etc.) and official download URLs.

---

## License

See [LICENSE](LICENSE).
