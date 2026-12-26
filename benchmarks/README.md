# PrioritizedTPN Benchmarks

All benchmark suites, cross-tool comparison suites, CLI examples, and external tool drop-in folders are organized under `benchmarks/` with **strict per-suite isolation**:

- Every benchmark owns its own `cases/` (or `inputs/`), `manifest.json`, standalone runner (`run.py` / `run_benchmarks.ps1` / `run_all.py`), and `README.md`.
- Suites never depend on another suite's input files or share mutable state.
- All generated artifacts are written exclusively to `out/benchmarks/<suite>/` (untracked by Git).

---

## Directory Layout

```text
benchmarks/
├── _common/                  # Shared lightweight runner library (no benchmark data)
├── examples/                 # Minimal CLI & smoke examples (demo, demo-pending, deadline-miss)
├── tools/                    # External Petri net tool drop-in folders (gitignored; Windows binaries locally)
│
├── tdg_to_ptpn/              # [Core] TDG -> P-TPN lowering compactness, feature coverage & latency (12 cases)
├── lock_protocols/           # [Core] Lock & resource protocols: mutex, PIP, PCP, SRP, spinlock, semaphore (10 cases)
├── scheduling_policies/      # [Core] Scheduling policies: Resume/Restart/Non-Preempt, RM, DM, EDF, LLF, FIFO, Hetero+ISR (13 cases)
├── scalability/              # [Core] Multi-dimensional scalability: pipelines (10T-100T), time_scale, symmetry, topology (29 cases)
├── hw_mutations/             # [Core] Systematic single-dimension mutations of hw.json (15 cases)
│
├── multi_tool_hw/            # [Multi-Tool] 6-case aligned cross-tool comparison vs UPPAAL / Oris / Romeo / PToPNer / TINA
└── multi_tool_eval/          # [Multi-Tool] Comprehensive E1–E4 multi-tool evaluation + Verification Gates 1–6
```

---

## Quick Start (`run.py` or Standalone Suite Runners)

Each suite can be run either through the root unified runner [`../run.py`](../run.py) or completely standalone:

```bash
# List all isolated benchmark suites
python run.py bench --list

# Run individual core P-TPN benchmark suites (outputs -> out/benchmarks/<suite>/)
python run.py bench tdg_to_ptpn
python run.py bench lock_protocols
python run.py bench scheduling_policies
python run.py bench scalability --group topology symmetry
python run.py bench hw_mutations

# Run all 5 core suites sequentially
python run.py bench all

# Or execute any suite standalone with full filtering
python benchmarks/tdg_to_ptpn/run.py --lower-only
python benchmarks/lock_protocols/run.py --group inversion deadlock
python benchmarks/scheduling_policies/run.py --group static_prio dynamic_prio
python benchmarks/scalability/run.py --group time_scale
python benchmarks/hw_mutations/run.py --case 01_hw_baseline 05_hw_multi_preempt 07_hw_jitter_cancel

# Run multi-tool comparison suites (existing suites, renamed & isolated)
python run.py bench multi_tool_hw --case hw_jitter_cancel
python run.py bench multi_tool_eval --probe
python run.py bench multi_tool_eval --all

# Clean generated outputs (add --build to also remove builds/)
python run.py clean
```

---

## External Petri Net Tools (Pinned Versions & Download URLs)

The multi-tool suites (`multi_tool_hw` and `multi_tool_eval`) are verified against the **pinned tool versions** below. Local folders under `benchmarks/tools/` are excluded from Git via `.gitignore`.

| Tool | Local Folder | Pinned Version | Bundled Local Platform | Official Download URL (Other OS / Versions) | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **UPPAAL** | `benchmarks/tools/uppaal/` | **5.0.0** | Windows x64 (`bin/verifyta.exe`) | <https://uppaal.org/downloads/> | Requires a free academic/non-commercial license key from <https://uppaal.org/>. |
| **Oris / Sirio** | `benchmarks/tools/oris/` | **Sirio 2.0.5** (Oris 2.x) | JVM JARs (`sirio-2.0.5.jar`) | Oris: <https://www.oris-tool.org/><br>Sirio: <https://github.com/oris-tool/sirio> | Targets **Java 24+**. Set `JDK24_HOME` (or `JAVA_HOME`). |
| **Roméo** | `benchmarks/tools/romeo/` | **3.10.13** (`3.10.x`) | Windows x64 (`bin/romeo-cli.exe`) | <https://romeo.ls2n.fr/download.php> | Headless `.cts` scripts use `romeo-cli`. |
| **TINA** | `benchmarks/tools/tina/` | **4.0.0** | Windows x64 + Linux archive (`tina-4.0.0-amd64-linux.tgz`) | <https://projects.laas.fr/tina/download.php> | Windows `tina.exe -W` crashes on polyhedral stopwatches; use Linux TINA (natively or via Docker). |
| **PToPNer** | `benchmarks/tools/ptopner/` | **Vendored C++17 source** | Bundled source | <https://github.com/kevindadi/PToPNer> | Built into `builds/ptopner/` via `python run.py build --with-ptopner`. |

Run `python run.py probe` to inspect detected tool versions and paths. See each suite's local `README.md` and [tools/README.md](./tools/README.md) for details.
