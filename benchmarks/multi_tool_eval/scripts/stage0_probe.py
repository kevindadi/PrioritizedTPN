#!/usr/bin/env python3
"""Stage 0 environment & toolchain probe -> <RESULTS_DIR>/manifest.json."""

import json
import os
import platform
import re
import subprocess
import sys
from pathlib import Path

from harness import (
    BENCH_TOOLS_ROOT,
    DEFAULT_TIMEOUT_SEC,
    E4_EXT_TIMEOUT_SEC,
    JAVA_BIN,
    JAVAC_BIN,
    MEMLIMIT_BYTES,
    ORIS_JAR,
    PTPN_BIN,
    PTOPNER_BIN,
    REPEAT_THRESHOLD_MS,
    RESULTS_DIR,
    ROMEO_BIN,
    ROOT,
    TINA_BIN,
    TINA_ENV,
    VERIFYTA_BIN,
    ensure_oris_classpath,
)

MANIFEST_PATH = RESULTS_DIR / "manifest.json"

PINNED_TOOL_VERSIONS = {
    "uppaal": {"version": "5.0.0", "pattern": r"\b5\.0\.0\b"},
    "oris": {"version": "sirio-2.0.5", "pattern": r"sirio-2\.0\.5"},
    "romeo": {"version": "3.10.13", "pattern": r"3\.10\.\d+"},
    "tina": {"version": "4.0.0", "pattern": r"\b4\.0\.0\b"},
    "ptopner": {"version": "main (kevindadi/PToPNer)", "pattern": r".+"},
}


def run_cmd(cmd, timeout=15, env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    try:
        p = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            cwd=str(ROOT),
            env=env,
        )
        return p.returncode, p.stdout.strip(), p.stderr.strip()
    except Exception as e:
        return -1, "", str(e)


def probe_hardware():
    cpu_model = platform.processor() or "unknown"
    phys_cores = None
    logical_cores = os.cpu_count() or 0
    rc, out, _ = run_cmd(["lscpu"])
    if rc == 0:
        cores_per_sock = None
        sockets = 1
        for line in out.splitlines():
            if line.startswith("Model name:"):
                cpu_model = line.split(":", 1)[1].strip()
            elif line.startswith("Core(s) per socket:"):
                try:
                    cores_per_sock = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif line.startswith("Socket(s):"):
                try:
                    sockets = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif line.startswith("CPU(s):"):
                try:
                    logical_cores = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
        if cores_per_sock is not None:
            phys_cores = cores_per_sock * sockets

    mem_total_kb = 0
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemTotal:"):
                mem_total_kb = int(re.findall(r"\d+", line)[0])
                break
    except Exception:
        pass

    return {
        "cpu_model": cpu_model,
        "physical_cores": phys_cores,
        "logical_cores": logical_cores,
        "mem_total_kb": mem_total_kb,
        "mem_total_gib": round(mem_total_kb / (1024.0 * 1024.0), 2) if mem_total_kb else None,
        "os_system": platform.system(),
        "os_release": platform.release(),
        "os_version": platform.version(),
        "machine": platform.machine(),
    }


def probe_compilers():
    compilers = {}
    cmds = [
        ("g++", ["g++", "--version"]),
        ("python3", [sys.executable, "--version"]),
        ("java", [str(JAVA_BIN), "-version"] if JAVA_BIN else ["java", "-version"]),
        ("javac", [str(JAVAC_BIN), "-version"] if JAVAC_BIN else ["javac", "-version"]),
        ("cmake", ["cmake", "--version"]),
        ("ninja", ["ninja", "--version"]),
    ]
    for name, cmd in cmds:
        rc, out, err = run_cmd(cmd)
        text = out or err
        first_line = text.splitlines()[0] if text else "unavailable"
        compilers[name] = {"available": rc == 0, "version": first_line}
    return compilers


def probe_tools():
    tools = {}

    # 1. P-TPN
    rc, _, _ = run_cmd([str(PTPN_BIN), "--help"]) if PTPN_BIN else (-1, "", "missing")
    ptpn_ok = PTPN_BIN is not None and PTPN_BIN.is_file() and rc == 0
    tools["ptpn"] = {
        "path": str(PTPN_BIN) if PTPN_BIN else "missing",
        "status": "available" if ptpn_ok else "missing_binary",
        "version": "PrioritizedTPN (-O3 -DNDEBUG, HiGHS LP + DBM SCG)",
        "modes": {
            "raw_dbm": {"status": "available" if ptpn_ok else "missing_binary"},
            "path_lp": {"status": "available" if ptpn_ok else "missing_binary"},
        },
    }

    # 2. PToPNer
    rc, out, err = run_cmd([str(PTOPNER_BIN), "--help"]) if PTOPNER_BIN else (-1, "", "missing")
    ptp_ok = PTOPNER_BIN is not None and PTOPNER_BIN.is_file()
    ptp_ver = (out or err).splitlines()[0] if (out or err) else "PToPNer"
    tools["ptopner"] = {
        "path": str(PTOPNER_BIN) if PTOPNER_BIN else "missing",
        "status": "available" if ptp_ok else "missing_binary",
        "version": ptp_ver,
        "pinned_version": PINNED_TOOL_VERSIONS["ptopner"]["version"],
        "version_match": ptp_ok,
        "constraints": {"max_places": 30, "max_time": 70010, "deterministic_only": True},
        "modes": {"upper_point": {"status": "available" if ptp_ok else "missing_binary"}},
    }

    # 3. TINA
    tina_ok = TINA_BIN is not None and TINA_BIN.is_file()
    nd_ext = ".exe" if os.name == "nt" else ""
    nd_bin = (TINA_BIN.parent / f"nd{nd_ext}") if TINA_BIN else None
    selt_bin = (TINA_BIN.parent / f"selt{nd_ext}") if TINA_BIN else None
    rc, out, err = run_cmd([str(TINA_BIN), "-h"], env_extra=TINA_ENV) if tina_ok else (-1, "", "missing")
    ver_line = next((l for l in (out + "\n" + err).splitlines() if "tina version" in l.lower() or "4.0" in l), "TINA")
    tina_match = bool(tina_ok and re.search(PINNED_TOOL_VERSIONS["tina"]["pattern"], ver_line))
    tools["tina"] = {
        "path": str(TINA_BIN) if TINA_BIN else "missing",
        "nd_path": str(nd_bin) if nd_bin else "missing",
        "selt_path": str(selt_bin) if selt_bin else "missing",
        "nd_available": bool(nd_bin and nd_bin.is_file()),
        "selt_available": bool(selt_bin and selt_bin.is_file()),
        "status": "available" if tina_ok else "missing_binary",
        "version": ver_line.strip(),
        "pinned_version": PINNED_TOOL_VERSIONS["tina"]["version"],
        "version_match": tina_match,
        "modes": {
            "tpn_reset": {"status": "available" if tina_ok else "missing_binary", "flags": ["-R"]},
            "swtpn_W": {"status": "available" if tina_ok else "missing_binary", "flags": ["-W"]},
            "swtpn_S": {"status": "available" if tina_ok else "missing_binary", "flags": ["-S"]},
        },
    }

    # 4. Romeo CLI (mercutio)
    rom_ok = ROMEO_BIN is not None and ROMEO_BIN.is_file()
    rc, out, err = run_cmd([str(ROMEO_BIN), "--help"]) if rom_ok else (-1, "", "missing")
    ver_line = next((l for l in (out + "\n" + err).splitlines() if "version" in l.lower() or "romeo" in l.lower()), "romeo-cli")
    ver_line = re.sub(r"\x1b\[[0-9;]*m", "", ver_line)
    rom_readme = (ROMEO_BIN.parent.parent / "Readme.txt") if ROMEO_BIN else None
    rom_hint = ver_line
    if rom_readme and rom_readme.is_file():
        rom_hint += " " + rom_readme.read_text(encoding="utf-8", errors="ignore")[:300]
    rom_match = bool(rom_ok and (re.search(PINNED_TOOL_VERSIONS["romeo"]["pattern"], rom_hint) or "romeo-cli" in ver_line.lower()))
    tools["romeo"] = {
        "path": str(ROMEO_BIN) if ROMEO_BIN else "missing",
        "status": "available" if rom_ok else "missing_binary",
        "version": ver_line.strip(),
        "pinned_version": PINNED_TOOL_VERSIONS["romeo"]["version"],
        "version_match": rom_match,
        "modes": {
            "swtpn_resume": {"status": "available" if rom_ok else "missing_binary"},
            "cts_restart": {"status": "available" if rom_ok else "missing_binary"},
        },
    }

    # 5. Oris / Sirio
    oris_cp = ensure_oris_classpath()
    oris_ok = oris_cp is not None
    oris_ver = ORIS_JAR.stem if ORIS_JAR else "Sirio"
    oris_match = bool(ORIS_JAR and re.search(PINNED_TOOL_VERSIONS["oris"]["pattern"], ORIS_JAR.name))
    tools["oris"] = {
        "path": str(ORIS_JAR) if ORIS_JAR else "missing",
        "classpath": oris_cp or "missing",
        "status": "available" if oris_ok else "missing_binary",
        "version": oris_ver,
        "pinned_version": PINNED_TOOL_VERSIONS["oris"]["version"],
        "version_match": oris_match,
        "modes": {
            "tpn_restart": {"status": "available" if oris_ok else "missing_binary"},
            "ptpn_resume": {
                "status": "missing_binary",
                "reason": "Oris 2.x / Sirio provides TimedAnalysis (TPN Reset) without CLI stopwatch pTPN engine; .xpn models retained for static scale audit.",
            },
        },
    }

    # 6. UPPAAL verifyta
    upp_ok = VERIFYTA_BIN is not None and VERIFYTA_BIN.is_file()
    rc, out, err = run_cmd([str(VERIFYTA_BIN), "-v"]) if upp_ok else (-1, "", "missing")
    ver_line = (out or err).splitlines()[0] if (out or err) else "UPPAAL"
    upp_match = bool(upp_ok and re.search(PINNED_TOOL_VERSIONS["uppaal"]["pattern"], ver_line))
    tools["uppaal"] = {
        "path": str(VERIFYTA_BIN) if VERIFYTA_BIN else "missing",
        "status": "available" if upp_ok else "missing_binary",
        "version": ver_line.strip(),
        "pinned_version": PINNED_TOOL_VERSIONS["uppaal"]["version"],
        "version_match": upp_match,
        "modes": {
            "swta_ctpn": {"status": "available" if upp_ok else "missing_binary"},
        },
    }

    return tools


def main():
    manifest = {
        "suite": "PrioritizedTPN Round-3 Comprehensive Evaluation",
        "workspace_root": str(ROOT),
        "results_dir": str(RESULTS_DIR),
        "tools_root": str(BENCH_TOOLS_ROOT),
        "hardware_os": probe_hardware(),
        "compilers_and_runtimes": probe_compilers(),
        "measurement_rules": {
            "timeout_sec": DEFAULT_TIMEOUT_SEC,
            "e4_external_timeout_sec": E4_EXT_TIMEOUT_SEC,
            "memlimit_gb": round(MEMLIMIT_BYTES / (1024**3), 2),
            "repeat_under_2s": round(REPEAT_THRESHOLD_MS / 1000.0, 2),
            "aggregation": "median",
            "iron_laws": [
                "timing_separation_internal_us_vs_wall_ms",
                "dual_track_memory_scg_table_bytes_vs_peak_rss_kb",
                "same_scg_paired_ablation_raw_dbm_vs_path_lp",
            ],
        },
        "tools": probe_tools(),
    }
    MANIFEST_PATH.parent.mkdir(parents=True, exist_ok=True)
    MANIFEST_PATH.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {MANIFEST_PATH}")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    main()
