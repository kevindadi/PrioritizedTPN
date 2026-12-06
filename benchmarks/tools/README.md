# External Comparison Tools Directory

Third-party tool binaries, installers, and JAR bundles are **excluded from Git** (`.gitignore` ignores everything inside `benchmarks/tools/*/` except `.gitkeep`). Place extracted tool distributions into the corresponding folders below, or override any path via environment variables when running [../hw_comparison/run_benchmarks.ps1](../hw_comparison/run_benchmarks.ps1).

## Expected Folder Layout

```text
benchmarks/tools/
├── uppaal/     # Extracted UPPAAL 5.0.0 distribution (contains bin/verifyta.exe)
├── oris/       # Extracted Oris 2.x / Sirio 2.0.5 libraries (contains sirio-2.0.5.jar)
├── romeo/      # Extracted Romeo 3.10.x distribution (contains bin/romeo-cli.exe)
├── tina/       # Linux TINA archive tina-4.0.0-amd64-linux.tgz for Docker setup
└── ptopner/    # Built PToPNer binary (contains ptopner.exe)
```

> **Note:** GUI-only `CPN Tools` is excluded from automated CLI benchmarks.

## Official Download URLs & Runtime Prerequisites

| Tool | Folder | Official Download / Source URL | Prerequisites & Notes |
| :--- | :--- | :--- | :--- |
| **UPPAAL 5.0.0** | `benchmarks/tools/uppaal/` | <https://uppaal.org/downloads/> | Free academic/non-commercial license key required from <https://uppaal.org/>; activate locally via `uppaal.jar` GUI or `bin/lease-update.ps1`. |
| **Oris / Sirio 2.0.5** | `benchmarks/tools/oris/` | Oris GUI + libs: <https://www.oris-tool.org/><br>Sirio library: <https://github.com/oris-tool/sirio><br>Maven Central: <https://central.sonatype.com/artifact/org.oristool/sirio> | Prebuilt JARs target **Java 24** (`class version 68`). Install JDK 24+ from <https://adoptium.net/> or <https://bell-sw.com/pages/downloads/> and set `JDK24_HOME` (or `JAVA_HOME`). |
| **Roméo 3.10.13** | `benchmarks/tools/romeo/` | <https://romeo.ls2n.fr/download.php><br>Project home: <https://romeo.ls2n.fr/> | Native CLI (`bin/romeo-cli.exe` / `romeo-cli`) runs `.cts` scripts headlessly; `.xml` files are for the GUI (`romeo.exe`). |
| **TINA 4.0.0** | `benchmarks/tools/tina/` | <https://projects.laas.fr/tina/download.php><br>Project home: <https://projects.laas.fr/tina/> | Download `tina-4.0.0-amd64-linux.tgz` into `benchmarks/tools/tina/` and deploy into Docker container `ubuntu-test` via `benchmarks/hw_comparison/tina/setup_ubuntu_test.ps1` (avoids the Windows `tina.exe -W` polyhedral crash). |
| **PToPNer** | `benchmarks/tools/ptopner/` | <https://github.com/kevindadi/PToPNer> | Open-source C++ repository; clone and build with CMake (`cmake -S . -B build && cmake --build build --config Release`) and copy or point `PTOPNER_BIN` to `ptopner.exe`. |

## Environment Variable Overrides

All runner scripts auto-discover tools under `benchmarks/tools/<tool>/` by default and also honor the following overrides:

- `BENCH_TOOLS_ROOT`: alternative root folder containing `uppaal/`, `oris/`, `romeo/`, `tina/`, `ptopner/`
- `PTPN_BIN`: path to `PrioritizedTPN` CLI (`ptpn.exe`)
- `UPPAAL_VERIFYTA`: path to `verifyta.exe`
- `ORIS_HOME`: directory containing `sirio-*.jar` and Oris dependencies
- `JDK24_HOME`: root directory of JDK 24+ (for `Oris / Sirio 2.0.5`)
- `ROMEO_CLI`: path to `romeo-cli.exe`
- `PTOPNER_BIN`: path to `ptopner.exe` / `ptopner`
- `TINA_TGZ`: path to `tina-*-amd64-linux.tgz` (used by `setup_ubuntu_test.ps1`)
- `TINA_BIN` / `TINA_HOME`: path to `tina` binary or TINA install directory (Round-3 runner & Docker)
- `ROMEO_HOME` / `UPPAAL_HOME`: alternative root directories for Roméo and UPPAAL
- `PTPN_TOOLS_CONFIG`: optional JSON file mapping tool keys (`ptpn`, `ptopner`, `tina`, `romeo`, `oris_home`, `uppaal`) to paths for `benchmarks/round3_evaluation/run_all.py`
- `TINA_CONTAINER`: Docker container name for Linux TINA (default: `ubuntu-test`)

## Unified Docker Runner (Round-3 Suite)

From repository root, build the container (which compiles `ptpn` in Release mode) and mount host-installed comparison tools into `/opt/tools`:

```bash
docker build -t prioritized-tpn:bench .
docker run --rm -v /path/to/tools:/opt/tools:ro -v "$(pwd)/out:/results" -e PTPN_RESULTS_DIR=/results prioritized-tpn:bench --all
```

See [../round3_evaluation/README.md](../round3_evaluation/README.md) for full CLI flags and environment configuration.
