# PrioritizedTPN Benchmarks

All TDG benchmark suites, cross-tool comparison models, evaluation scripts, and external Petri net tool directories are unified under `benchmarks/`.

## Directory Layout

```text
benchmarks/
├── fixtures/           # TDG JSON benchmark suites & examples (moved from test/fixtures/)
│   ├── diagnostics/    # Diagnostic & deadline-miss examples
│   ├── introduction/   # Quick-start TDG demos
│   ├── motivating-examples/  # Canonical hw.json motivating example
│   ├── p-bench/        # Priority / preemption / core-binding variants (P1–P6)
│   ├── s-bench/        # Scheduling / structural variants (a–f)
│   ├── t-bench/        # Time-scale horizon variants (d-100 .. d-70000)
│   ├── l-bench/        # Multi-lane pipeline scalability suite (10T/2C .. 100T/20C) + manifest.json
│   └── symmetry/       # Symmetric multi-core task graphs
├── hw_comparison/      # 6-case aligned models & comparison report against 5 external tools
├── round3_evaluation/  # Comprehensive E1–E4 evaluation runner, model generators & verification gates
└── tools/              # External Petri net tool drop-in folders (gitignored; Windows binaries locally)
```

> **Note on Generated Results:** Experiment outputs (`out/`, `benchmarks/round3_evaluation/{csv,json,models,raw_logs,manifest.json,SUMMARY_REPORT.md,PAPER_TABLES_READY.md}`) are generated on demand and are not tracked in Git.

## Quick Start (One-Click `run.py`)

Run everything from the repository root via [`../run.py`](../run.py):

```bash
# Default: build Release, run unit tests, probe tools, and run core TDG suites (p/s/t/l-bench)
python run.py

# Individual workflows
python run.py build --test
python run.py probe
python run.py suites --suites p-bench s-bench t-bench
python run.py suites --skip-suites --lbench-cases pipeline-40t-8c-5l
python run.py hw --case hw_jitter_cancel
python run.py round3 --all --results-dir out/round3
python run.py clean
```

## External Petri Net Tools (Pinned Versions & Download URLs)

The benchmark scripts are verified against the **pinned tool versions** below. Local folders under `benchmarks/tools/` are populated with **Windows x64** binaries (plus `tina-4.0.0-amd64-linux.tgz` for Linux Docker TINA) and are excluded from Git via `.gitignore`.

If you are on **Linux/macOS**, running inside **Docker**, or wish to test **other tool versions**, download the matching platform distribution from the official URLs below:

| Tool | Local Folder | Pinned Version | Bundled Local Platform | Official Download URL (Other OS / Versions) | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **UPPAAL** | `benchmarks/tools/uppaal/` | **5.0.0** | Windows x64 (`bin/verifyta.exe`) | <https://uppaal.org/downloads/> | Requires a free academic/non-commercial license key from <https://uppaal.org/>. Activate via `uppaal.jar` or `bin/lease-update.ps1`. |
| **Oris / Sirio** | `benchmarks/tools/oris/` | **Sirio 2.0.5** (Oris 2.x) | JVM JARs (`sirio-2.0.5.jar`, cross-platform) | Oris: <https://www.oris-tool.org/><br>Sirio GitHub: <https://github.com/oris-tool/sirio><br>Maven Central: <https://central.sonatype.com/artifact/org.oristool/sirio> | Prebuilt JARs target **Java 24+** (`class version 68`). Install JDK 24+ from <https://adoptium.net/> or <https://bell-sw.com/pages/downloads/> and set `JDK24_HOME` (or `JAVA_HOME`). |
| **Roméo** | `benchmarks/tools/romeo/` | **3.10.13** (`3.10.x`) | Windows x64 (`bin/romeo-cli.exe`) | <https://romeo.ls2n.fr/download.php><br>Home: <https://romeo.ls2n.fr/> | Headless `.cts` scripts use `romeo-cli.exe` / `romeo-cli`. |
| **TINA** | `benchmarks/tools/tina/` | **4.0.0** | Windows x64 (`bin/tina.exe`) + Linux archive (`tina-4.0.0-amd64-linux.tgz`) | <https://projects.laas.fr/tina/download.php><br>Home: <https://projects.laas.fr/tina/> | Windows `tina.exe -W` crashes on polyhedral stopwatch analysis; use the Linux build (natively or via Docker container `ubuntu-test`). |
| **PToPNer** | `benchmarks/tools/ptopner/` | **Vendored local C++17 source** | Bundled source (auto-built by `run.py` / `Dockerfile`) | <https://github.com/kevindadi/PToPNer> | Detached local copy of PToPNer under `benchmarks/tools/ptopner/`; built offline via `python run.py build` or CMake (`-DPTOPNER_BUILD_TESTING=OFF`). |

> **Version Compatibility Warning:** Using versions other than the pinned versions above may change CLI flags, output formats, or state-space parsing in `benchmarks/round3_evaluation/` and `benchmarks/hw_comparison/`. Run `python run.py probe` to inspect detected tool versions and compatibility status.

## Docker Usage (Linux Tool Paths Required)

Because the local pre-populated executables in `benchmarks/tools/` are **Windows** builds, `.dockerignore` excludes `benchmarks/tools/*/*` from the Docker build context. When running the Linux container built from [`../Dockerfile`](../Dockerfile), mount your own **Linux** tool binaries and configure their paths via environment variables or a JSON config file:

```bash
# Build image (compiles PrioritizedTPN in Release mode offline from third_party/)
docker build -t prioritized-tpn:bench .

# Option 1: Mount a Linux tools root containing uppaal/, oris/, romeo/, tina/, ptopner/
docker run --rm \
  -v /path/to/linux-tools:/opt/tools:ro \
  -v "$(pwd)/out:/results" \
  -e BENCH_TOOLS_ROOT=/opt/tools \
  -e PTPN_RESULTS_DIR=/results \
  prioritized-tpn:bench --all

# Option 2: Override individual tool paths explicitly
docker run --rm \
  -v /host/tina-4.0.0:/opt/tina:ro \
  -v /host/romeo:/opt/romeo:ro \
  -v /host/uppaal:/opt/uppaal:ro \
  -v /host/oris:/opt/oris:ro \
  -v /host/ptopner:/opt/ptopner:ro \
  -v "$(pwd)/out:/results" \
  -e TINA_HOME=/opt/tina \
  -e ROMEO_HOME=/opt/romeo \
  -e UPPAAL_HOME=/opt/uppaal \
  -e ORIS_HOME=/opt/oris \
  -e PTOPNER_BIN=/opt/ptopner/ptopner \
  -e PTPN_RESULTS_DIR=/results \
  prioritized-tpn:bench --probe
```

See [tools/README.md](./tools/README.md), [hw_comparison/README.md](./hw_comparison/README.md), and [round3_evaluation/README.md](./round3_evaluation/README.md) for detailed configuration variables and suite documentation.
