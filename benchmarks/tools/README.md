# External Comparison Tools Directory

Third-party tool binaries, installers, and JAR bundles are **excluded from Git** (`.gitignore` and `.dockerignore` ignore everything inside `benchmarks/tools/*/` except `.gitkeep`). Place the pinned tool distributions into the corresponding folders below, or override any path via environment variables when running [`../../run.py`](../../run.py), [`../hw_comparison/run_benchmarks.ps1`](../hw_comparison/run_benchmarks.ps1), or [`../round3_evaluation/run_all.py`](../round3_evaluation/run_all.py).

> **Platform Note (Windows Local vs. Linux Docker):** Local installations placed here on Windows are **Windows x64** binaries (`verifyta.exe`, `romeo-cli.exe`, `tina.exe`, `ptopner.exe`), plus `tina-4.0.0-amd64-linux.tgz` for Docker TINA. They are **not** copied into the Linux Docker image; inside Docker, mount Linux tool builds and configure tool paths explicitly via environment variables or `PTPN_TOOLS_CONFIG`.

## Expected Folder Layout (Pinned Versions)

```text
benchmarks/tools/
├── uppaal/     # UPPAAL 5.0.0 (contains bin/verifyta.exe or bin/verifyta)
├── oris/       # Oris 2.x / Sirio 2.0.5 JAR bundle (contains sirio-2.0.5.jar)
├── romeo/      # Roméo 3.10.13 (contains bin/romeo-cli.exe or bin/romeo-cli)
├── tina/       # TINA 4.0.0 (contains bin/tina.exe / bin/tina and/or tina-4.0.0-amd64-linux.tgz)
└── ptopner/    # Vendored PToPNer C++17 source (built locally into build/ via run.py or CMake)
```

> **Note:** GUI-only `CPN Tools` is excluded from automated CLI benchmarks.

## Pinned Versions, Official Download URLs & Runtime Prerequisites

Benchmark parsers and command templates are validated against the **pinned versions** listed below. Official download URLs are preserved so users can obtain Linux/macOS builds or other versions:

| Tool | Folder | Pinned Version | Official Download / Source URL | Prerequisites & Notes |
| :--- | :--- | :--- | :--- | :--- |
| **UPPAAL** | `benchmarks/tools/uppaal/` | **5.0.0** | <https://uppaal.org/downloads/> | Free academic/non-commercial license key required from <https://uppaal.org/>; activate locally via `uppaal.jar` GUI or `bin/lease-update.ps1`. |
| **Oris / Sirio** | `benchmarks/tools/oris/` | **Sirio 2.0.5** (Oris 2.x) | Oris GUI + libs: <https://www.oris-tool.org/><br>Sirio library: <https://github.com/oris-tool/sirio><br>Maven Central: <https://central.sonatype.com/artifact/org.oristool/sirio> | Prebuilt JARs target **Java 24+** (`class version 68`). Install JDK 24+ from <https://adoptium.net/> or <https://bell-sw.com/pages/downloads/> and set `JDK24_HOME` (or `JAVA_HOME`). |
| **Roméo** | `benchmarks/tools/romeo/` | **3.10.13** (`3.10.x`) | <https://romeo.ls2n.fr/download.php><br>Project home: <https://romeo.ls2n.fr/> | Native CLI (`bin/romeo-cli.exe` / `bin/romeo-cli`) runs `.cts` scripts headlessly; `.xml` files are for the GUI (`romeo.exe`). |
| **TINA** | `benchmarks/tools/tina/` | **4.0.0** | <https://projects.laas.fr/tina/download.php><br>Project home: <https://projects.laas.fr/tina/> | Windows `tina.exe -W` crashes on polyhedral stopwatch mode; for full `-W`/`-S` benchmarks on Windows, place `tina-4.0.0-amd64-linux.tgz` here and deploy into Docker container `ubuntu-test` via `benchmarks/hw_comparison/tina/setup_ubuntu_test.ps1`. |
| **PToPNer** | `benchmarks/tools/ptopner/` | **Vendored local C++17 source** | <https://github.com/kevindadi/PToPNer> | Detached local source copy vendored in `benchmarks/tools/ptopner/`; built offline via `python run.py build` or `cmake -S benchmarks/tools/ptopner -B benchmarks/tools/ptopner/build -DPTOPNER_BUILD_TESTING=OFF && cmake --build benchmarks/tools/ptopner/build --config Release`. |

## Environment Variable Overrides

All runner scripts auto-discover tools under `benchmarks/tools/<tool>/` by default and also honor the following overrides:

- `BENCH_TOOLS_ROOT`: alternative root folder containing `uppaal/`, `oris/`, `romeo/`, `tina/`, `ptopner/`
- `PTPN_BIN`: path to `PrioritizedTPN` CLI (`ptpn.exe` / `ptpn`)
- `UPPAAL_VERIFYTA` / `UPPAAL_HOME`: path to `verifyta.exe` / `verifyta` or UPPAAL install directory
- `ORIS_HOME` / `ORIS_JAR`: directory containing `sirio-2.0.5.jar` and Oris dependencies, or direct JAR path
- `JDK24_HOME` / `JAVA_HOME`: root directory of JDK 24+ (for `Oris / Sirio 2.0.5`)
- `ROMEO_CLI` / `ROMEO_HOME`: path to `romeo-cli.exe` / `romeo-cli` or Roméo install directory
- `PTOPNER_BIN`: path to `ptopner.exe` / `ptopner`
- `TINA_TGZ`: path to `tina-4.0.0-amd64-linux.tgz` (used by `setup_ubuntu_test.ps1`)
- `TINA_BIN` / `TINA_HOME`: path to `tina` / `tina.exe` binary or TINA install directory
- `PTPN_TOOLS_CONFIG`: optional JSON file mapping tool keys (`ptpn`, `ptopner`, `tina`, `romeo`, `oris_home`, `uppaal`) to paths
- `TINA_CONTAINER`: Docker container name for Linux TINA on Windows hosts (default: `ubuntu-test`)

## Unified Docker Runner (Linux Tools Only)

From the repository root, build the container (which compiles `ptpn` in Release mode) and mount **Linux** comparison tools into `/opt/tools` (or pass per-tool environment variables):

```bash
docker build -t prioritized-tpn:bench .
docker run --rm \
  -v /path/to/linux-tools:/opt/tools:ro \
  -v "$(pwd)/out:/results" \
  -e BENCH_TOOLS_ROOT=/opt/tools \
  -e PTPN_RESULTS_DIR=/results \
  prioritized-tpn:bench --all
```

See [../README.md](../README.md) and [../round3_evaluation/README.md](../round3_evaluation/README.md) for full CLI flags and environment configuration.
