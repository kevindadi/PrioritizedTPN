# Multi-Tool Comprehensive Evaluation (`benchmarks/multi_tool_eval`)

Portable benchmark suite, automated model generators, verification gates (`verify_results.py`), and report/table generator for **PrioritizedTPN**.

## Directory Layout

- [run_all.py](./run_all.py): Unified CLI entrypoint (`--probe`, `--batches E1,E2,E3,E4`, `--all`, `--verify-only`).
- [verify_results.py](./verify_results.py): Automated verification Gates 1–6 and report generator (produces `SUMMARY_REPORT.md` and `PAPER_TABLES_READY.md` after a full run).
- `scripts/`: `harness.py`, `stage0_probe.py`, `model_gen.py`, `RunR3Sirio.java`, `run_e1.py`..`run_e4.py`.
- `inputs/`: Self-contained pinned JSON input snapshot (`hw/`, `p-bench/`, `s-bench/`, `t-bench/`, `l-bench/`), isolated from other benchmarks.
- Generated outputs (untracked by Git, created under `PTPN_RESULTS_DIR`, default `out/benchmarks/multi_tool_eval/`): `manifest.json`, `csv/`, `json/`, `models/`, `raw_logs/`, `SUMMARY_REPORT.md`, `PAPER_TABLES_READY.md`.

## Tool Path Configuration

All scripts discover `ptpn` and optional external comparison tools automatically in this precedence order:

1. **Per-tool environment variables**:
   - `PTPN_BIN`: path to `ptpn` binary
   - `PTOPNER_BIN`: path to `ptopner` binary
   - `TINA_BIN` or `TINA_HOME`: path to `tina` binary or TINA install root (auto-configures `LD_LIBRARY_PATH` for `lib/`)
   - `ROMEO_CLI` / `ROMEO_BIN` / `ROMEO_HOME`: path to `romeo-cli` binary or install root
   - `ORIS_JAR` / `ORIS_HOME`: path to `sirio-*.jar` or directory containing Sirio JARs (`JDK24_HOME` / `JAVA_HOME` used for Java 24+ if set)
   - `UPPAAL_VERIFYTA` / `VERIFYTA_BIN` / `UPPAAL_HOME`: path to `verifyta` / `verifyta.exe` or UPPAAL root
2. **Optional JSON config (`PTPN_TOOLS_CONFIG=/path/to/tools.json`)**:
   ```json
   {
     "ptpn": "/usr/local/bin/ptpn",
     "ptopner": "/opt/tools/ptopner/ptopner",
     "tina": "/opt/tools/tina/tina-4.0.0",
     "romeo": "/opt/tools/romeo/bin/romeo-cli",
     "oris_home": "/opt/tools/oris",
     "uppaal": "/opt/tools/uppaal/bin/verifyta"
   }
   ```
3. **`PATH` lookup**, then `BENCH_TOOLS_ROOT/<tool>/` (`/opt/tools` inside Docker if non-empty, otherwise `benchmarks/tools`), and standard CMake build folders (`build/`, `build-r3-linux/`).

Missing external tools never abort execution: scripts still archive generated models and record `"status": "missing_binary"`.

Additional runner environment variables:
- `PTPN_RESULTS_DIR`: output directory (default: `out/benchmarks/multi_tool_eval`)
- `PTPN_MEMLIMIT_GB`: per-run virtual memory cap in GiB (default: `12`)
- `PTPN_TIMEOUT_SEC` / `PTPN_E4_EXT_TIMEOUT_SEC`: per-run timeouts in seconds (defaults: `600` / `300`)
- `PTPN_REPEAT_UNDER_MS`: threshold below which runs repeat 3x for median (default: `2000`)

## Running Locally

```bash
python3 benchmarks/multi_tool_eval/run_all.py --probe
python3 benchmarks/multi_tool_eval/run_all.py --batches E1,E2 --verify-only
python3 benchmarks/multi_tool_eval/run_all.py --verify-only
```

## Running in Docker

Build the image from repository root (`ptpn` is compiled in stage 1 with `-DCMAKE_BUILD_TYPE=Release` and bundled `third_party/` submodules):

```bash
docker build -t prioritized-tpn:bench .
```

Probe available tools or run benchmarks with host-mounted external tools and a results volume:

```bash
# 1. P-TPN only (probe)
docker run --rm prioritized-tpn:bench --probe

# 2. Mount Linux external tools under /opt/tools and persist results under /results
#    (Note: local benchmarks/tools/ binaries on Windows are Windows executables and are not copied into the Linux image.)
docker run --rm \
  -v /path/to/linux-tools:/opt/tools:ro \
  -v $(pwd)/my_results:/results \
  -e PTPN_RESULTS_DIR=/results \
  prioritized-tpn:bench --all

# 3. Or point individual tools to custom container paths via env vars
docker run --rm \
  -v /host/tina-linux:/opt/tina:ro \
  -v /host/uppaal-linux:/opt/uppaal:ro \
  -e TINA_HOME=/opt/tina \
  -e UPPAAL_HOME=/opt/uppaal \
  prioritized-tpn:bench --probe
```
