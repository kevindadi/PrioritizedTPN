#!/usr/bin/env python3
"""Unified one-click runner for PrioritizedTPN: build, test, probe, and benchmarks.

Examples:
  python run.py                         # Build Release, run unit tests, smoke checks, probe tools & core TDG suites
  python run.py build --test            # Configure, build, and run CTest
  python run.py test                    # Build (if needed) and run CTest
  python run.py smoke                   # Run CLI smoke checks
  python run.py probe                   # Probe ptpn and pinned external Petri net tools
  python run.py suites                  # Run p-bench, s-bench, t-bench, and l-bench into out/suites/
  python run.py suites --reviewer-case  # Run only the reviewer l-bench case (pipeline-40t-8c-5l)
  python run.py hw                      # Run 6-case hw_comparison cross-tool suite (Windows / --ptpn-only)
  python run.py round3 --all            # Run full Round-3 E1-E4 evaluation + verification gates into out/round3/
  python run.py clean                   # Remove generated outputs (add --build to also remove build/)
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent
DEFAULT_BUILD_DIR = ROOT / "build"
BUILD_DIR_MARKER = ROOT / ".ptpn-build-dir"
DEFAULT_OUT_DIR = ROOT / "out"
FIXTURES_DIR = ROOT / "benchmarks" / "fixtures"
TOOLS_DIR = ROOT / "benchmarks" / "tools"
HW_DIR = ROOT / "benchmarks" / "hw_comparison"
ROUND3_DIR = ROOT / "benchmarks" / "round3_evaluation"
PTPN_EXE = "ptpn.exe" if os.name == "nt" else "ptpn"

BENCH_SUITES = ("p-bench", "s-bench", "t-bench")
REQUIRED_SUBMODULES = ("json", "CLI11", "fmt", "spdlog", "unordered_dense", "googletest", "HiGHS")
# Pinned upstream sources used when running from a source archive without .git.
PINNED_THIRD_PARTY: dict[str, tuple[str, str]] = {
    "json": (
        "https://github.com/ArthurSonzogni/nlohmann_json_cmake_fetchcontent",
        "67e6070f9d9a44b4dec79ebe6b591f39d2285593",
    ),
    "CLI11": (
        "https://github.com/CLIUtils/CLI11",
        "37bb6edc5317e99af72ef48405e65d9ca5218861",
    ),
    "fmt": (
        "https://github.com/fmtlib/fmt",
        "40626af88bd7df9a5fb80be7b25ac85b122d6c21",
    ),
    "spdlog": (
        "https://github.com/gabime/spdlog",
        "6fa36017cfd5731d617e1a934f0e5ea9c4445b13",
    ),
    "unordered_dense": (
        "https://github.com/martinus/unordered_dense",
        "73f3cbb237e84d483afafc743f1f14ec53e12314",
    ),
    "googletest": (
        "https://github.com/google/googletest",
        "b514bdc898e2951020cbdca1304b75f5950d1f59",
    ),
    "HiGHS": (
        "https://github.com/ERGO-Code/HiGHS",
        "66f735e60ce4d4835edaa05a35f2bd4048969c54",
    ),
}

HW_CASES: list[tuple[str, Path]] = [
    ("hw_zero_comm", HW_DIR / "cases" / "hw_zero_comm.json"),
    ("hw", FIXTURES_DIR / "motivating-examples" / "hw.json"),
    ("hw_comm2", HW_DIR / "cases" / "hw_comm2.json"),
    ("hw_multi_preempt", HW_DIR / "cases" / "hw_multi_preempt.json"),
    ("hw_prio_swap", HW_DIR / "cases" / "hw_prio_swap.json"),
    ("hw_jitter_cancel", HW_DIR / "cases" / "hw_jitter_cancel.json"),
]


def log(msg: str) -> None:
    print(f"[run.py] {msg}", flush=True)


def run_cmd(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    check: bool = True,
) -> subprocess.CompletedProcess[str]:
    log("exec: " + " ".join(cmd))
    proc = subprocess.run(cmd, cwd=str(cwd or ROOT), env=env, text=True, check=False)
    if check and proc.returncode != 0:
        raise subprocess.CalledProcessError(proc.returncode, cmd)
    return proc


# ---------------------------------------------------------------------------
# Build environment & CMake helpers
# ---------------------------------------------------------------------------


def _find_vs_vcvars64() -> Path | None:
    if os.name != "nt":
        return None
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.is_file():
        return None
    proc = subprocess.run(
        [
            str(vswhere),
            "-latest",
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property",
            "installationPath",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    inst = proc.stdout.strip()
    if not inst:
        return None
    vcvars = Path(inst) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    return vcvars if vcvars.is_file() else None


def _load_msvc_env() -> dict[str, str]:
    env = os.environ.copy()
    if os.name != "nt" or shutil.which("cl"):
        return env
    vcvars = _find_vs_vcvars64()
    if not vcvars:
        return env
    log(f"loading MSVC x64 environment from {vcvars}")
    proc = subprocess.run(
        ["cmd", "/d", "/s", "/c", f'"{vcvars}" >nul && set'],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    if proc.returncode != 0:
        return env
    loaded: dict[str, str] = {}
    for line in proc.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k:
                loaded[k] = v
    return loaded or env


def _env_path(env: dict[str, str] | None) -> str | None:
    if not env:
        return None
    for k, v in env.items():
        if k.upper() == "PATH":
            return v
    return None


def _require_tool(name: str, env: dict[str, str] | None = None) -> str:
    found = shutil.which(name, path=_env_path(env))
    if not found:
        raise RuntimeError(
            f"required tool not found: {name}\n"
            f"  Windows: install via winget / Visual Studio Build Tools\n"
            f"  macOS:   brew install {name}\n"
            f"  Linux:   sudo apt-get install {name}"
        )
    return found


def _safe_extract_tar(tf: tarfile.TarFile, dest: Path) -> None:
    if hasattr(tarfile, "data_filter"):
        tf.extractall(path=dest, filter="data")
        return
    base = dest.resolve()
    for member in tf.getmembers():
        target = (base / member.name).resolve()
        try:
            target.relative_to(base)
        except ValueError as exc:
            raise RuntimeError(f"unsafe path in downloaded archive: {member.name}") from exc
    tf.extractall(path=dest)


def _fetch_third_party_archive(name: str, repo_url: str, commit: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix=f".tmp-{name}-", dir=str(dest.parent)))
    try:
        src_root: Path | None = None
        archive_url = f"{repo_url.rstrip('/')}/archive/{commit}.tar.gz"
        tar_path = tmp_dir / f"{name}.tar.gz"
        download_err: Exception | None = None
        try:
            log(f"downloading third_party/{name} from {archive_url}")
            req = urllib.request.Request(archive_url, headers={"User-Agent": "PrioritizedTPN-run.py"})
            with urllib.request.urlopen(req, timeout=120) as resp, tar_path.open("wb") as out:
                shutil.copyfileobj(resp, out)
            extract_dir = tmp_dir / "extract"
            extract_dir.mkdir(parents=True, exist_ok=True)
            with tarfile.open(tar_path, "r:gz") as tf:
                _safe_extract_tar(tf, extract_dir)
            if (extract_dir / "CMakeLists.txt").is_file():
                src_root = extract_dir
            else:
                subdirs = [p for p in extract_dir.iterdir() if p.is_dir()]
                if len(subdirs) == 1 and (subdirs[0] / "CMakeLists.txt").is_file():
                    src_root = subdirs[0]
                else:
                    raise RuntimeError(f"unexpected archive layout for third_party/{name}")
        except (urllib.error.URLError, TimeoutError, OSError, tarfile.TarError, RuntimeError) as exc:
            download_err = exc
            log(f"archive download failed for third_party/{name}: {exc}")

        if src_root is None and shutil.which("git"):
            git_dir = tmp_dir / "git_checkout"
            git_dir.mkdir(parents=True, exist_ok=True)
            git_url = repo_url if repo_url.endswith(".git") else f"{repo_url}.git"
            log(f"falling back to shallow git fetch for third_party/{name} ({commit[:12]})")
            run_cmd(["git", "init", "-q"], cwd=git_dir)
            run_cmd(["git", "fetch", "--depth", "1", git_url, commit], cwd=git_dir)
            run_cmd(["git", "checkout", "-q", "FETCH_HEAD"], cwd=git_dir)
            dot_git = git_dir / ".git"
            if dot_git.is_dir():
                shutil.rmtree(dot_git)
            elif dot_git.exists():
                dot_git.unlink()
            if (git_dir / "CMakeLists.txt").is_file():
                src_root = git_dir

        if src_root is None:
            raise RuntimeError(
                f"failed to download third_party/{name} ({archive_url}): {download_err}"
            )

        if dest.is_dir():
            shutil.rmtree(dest)
        elif dest.exists():
            dest.unlink()
        shutil.move(str(src_root), str(dest))
    finally:
        if tmp_dir.exists():
            shutil.rmtree(tmp_dir, ignore_errors=True)


def _missing_third_party() -> list[str]:
    return [
        name
        for name in REQUIRED_SUBMODULES
        if not (ROOT / "third_party" / name / "CMakeLists.txt").is_file()
    ]


def ensure_submodules(auto_init: bool = True) -> None:
    missing = _missing_third_party()
    if not missing:
        return
    if auto_init:
        if (ROOT / ".git").exists() and shutil.which("git"):
            log(f"missing third_party submodules ({', '.join(missing)}); initializing via git submodule update...")
            proc = run_cmd(["git", "submodule", "update", "--init", "--recursive"], cwd=ROOT, check=False)
            missing = _missing_third_party()
            if not missing:
                return
            if proc.returncode != 0:
                log("git submodule update did not populate all dependencies; falling back to source archive download...")

        if missing:
            log(
                f"missing third_party dependencies ({', '.join(missing)}); "
                "fetching pinned source archives (non-git archive mode)..."
            )
            fetch_errors: list[str] = []
            for name in missing:
                spec = PINNED_THIRD_PARTY.get(name)
                if spec is None:
                    fetch_errors.append(f"{name}: no pinned archive URL")
                    continue
                repo_url, commit = spec
                try:
                    _fetch_third_party_archive(name, repo_url, commit, ROOT / "third_party" / name)
                except Exception as exc:
                    fetch_errors.append(f"{name}: {exc}")
            missing = _missing_third_party()
            if not missing:
                return
            if fetch_errors:
                log("third_party fetch errors:\n  " + "\n  ".join(fetch_errors))

    raise RuntimeError(
        f"missing third_party dependencies ({', '.join(missing)}). "
        "Bundle third_party/ in the source archive for offline builds, ensure network access so run.py can "
        "download pinned archives automatically, or run `git submodule update --init --recursive` in a Git clone."
    )


def read_build_dir() -> Path:
    env_dir = os.environ.get("PTPN_BUILD_DIR", "").strip()
    if env_dir:
        p = Path(env_dir).expanduser()
        return (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
    if BUILD_DIR_MARKER.is_file():
        raw = BUILD_DIR_MARKER.read_text(encoding="utf-8", errors="ignore").strip()
        if raw:
            p = Path(raw).expanduser()
            return (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
    return DEFAULT_BUILD_DIR.resolve()


def write_build_dir_marker(build_dir: Path) -> None:
    build_dir = build_dir.expanduser().resolve()
    try:
        stored = str(build_dir.relative_to(ROOT))
    except ValueError:
        stored = str(build_dir)
    BUILD_DIR_MARKER.write_text(stored + "\n", encoding="utf-8")


def resolve_ptpn_bin(explicit: Path | None = None, build_dir: Path | None = None) -> Path:
    if explicit is not None:
        p = explicit.expanduser()
        return (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
    env_bin = os.environ.get("PTPN_BIN", "").strip()
    if env_bin:
        p = Path(env_bin).expanduser()
        if p.is_file():
            return p.resolve()
    bdir = (build_dir or read_build_dir()).resolve()
    for cand in (bdir / PTPN_EXE, bdir / "Release" / PTPN_EXE, bdir / "Debug" / PTPN_EXE):
        if cand.is_file():
            return cand.resolve()
    return (bdir / PTPN_EXE).resolve()


def ensure_ptpn_bin(ptpn_bin: Path) -> Path:
    if ptpn_bin.is_file():
        return ptpn_bin
    raise RuntimeError(
        f"ptpn executable not found: {ptpn_bin}\n"
        "Build first with: python run.py build"
    )


def do_build(
    *,
    build_dir: Path,
    build_type: str = "Release",
    jobs: int | None = None,
    clean: bool = False,
    fresh: bool = False,
    configure_only: bool = False,
    build_testing: bool = True,
    target: str | None = None,
    init_submodules: bool = True,
) -> Path:
    build_dir = build_dir.expanduser().resolve()
    log(f"host: {platform.system()} {platform.machine()} ({build_type})")

    if clean and build_dir.exists():
        log(f"removing {build_dir}")
        shutil.rmtree(build_dir)

    ensure_submodules(auto_init=init_submodules)
    env = _load_msvc_env()
    _require_tool("cmake", env)

    env_path = _env_path(env)
    has_ninja = bool(shutil.which("ninja", path=env_path))
    has_compiler = bool(
        shutil.which("cl", path=env_path)
        or shutil.which("g++", path=env_path)
        or shutil.which("clang++", path=env_path)
    )

    build_dir.mkdir(parents=True, exist_ok=True)
    cfg_cmd = [
        "cmake",
        "-S",
        str(ROOT),
        "-B",
        str(build_dir),
        f"-DBUILD_TESTING={'ON' if build_testing else 'OFF'}",
    ]
    if has_ninja and has_compiler:
        cfg_cmd.extend(["-G", "Ninja", f"-DCMAKE_BUILD_TYPE={build_type}"])
    elif os.name == "nt":
        log("Ninja+MSVC compiler not directly in PATH; letting CMake pick the default Visual Studio generator")
    else:
        _require_tool("ninja", env)
        cfg_cmd.extend(["-G", "Ninja", f"-DCMAKE_BUILD_TYPE={build_type}"])

    if fresh:
        cfg_cmd.append("--fresh")
    run_cmd(cfg_cmd, cwd=ROOT, env=env)
    write_build_dir_marker(build_dir)

    if configure_only:
        log("configure-only complete")
        return resolve_ptpn_bin(build_dir=build_dir)

    build_cmd = ["cmake", "--build", str(build_dir), "--config", build_type]
    if target:
        build_cmd.extend(["--target", target])
    if jobs is not None:
        build_cmd.extend(["-j", str(jobs)])
    run_cmd(build_cmd, cwd=ROOT, env=env)

    ptpn_bin = resolve_ptpn_bin(build_dir=build_dir)
    if ptpn_bin.is_file():
        log(f"built binary: {ptpn_bin}")
    else:
        log(f"warning: expected binary not found at {ptpn_bin}")
    return ptpn_bin


def do_build_ptopner(
    *,
    build_type: str = "Release",
    jobs: int | None = None,
    clean: bool = False,
) -> Path | None:
    ptopner_src = TOOLS_DIR / "ptopner"
    if not (ptopner_src / "CMakeLists.txt").is_file():
        return None
    ptopner_build = ptopner_src / "build"
    if clean and ptopner_build.exists():
        log(f"removing {ptopner_build}")
        shutil.rmtree(ptopner_build)

    env = _load_msvc_env()
    _require_tool("cmake", env)
    env_path = _env_path(env)
    has_ninja = bool(shutil.which("ninja", path=env_path))
    has_compiler = bool(
        shutil.which("cl", path=env_path)
        or shutil.which("g++", path=env_path)
        or shutil.which("clang++", path=env_path)
    )

    ptopner_build.mkdir(parents=True, exist_ok=True)
    cfg_cmd = [
        "cmake",
        "-S",
        str(ptopner_src),
        "-B",
        str(ptopner_build),
        "-DPTOPNER_BUILD_TESTING=OFF",
    ]
    if has_ninja and has_compiler:
        cfg_cmd.extend(["-G", "Ninja", f"-DCMAKE_BUILD_TYPE={build_type}"])
    elif os.name != "nt":
        _require_tool("ninja", env)
        cfg_cmd.extend(["-G", "Ninja", f"-DCMAKE_BUILD_TYPE={build_type}"])
    run_cmd(cfg_cmd, cwd=ROOT, env=env)

    build_cmd = ["cmake", "--build", str(ptopner_build), "--config", build_type, "--target", "ptopner"]
    if jobs is not None:
        build_cmd.extend(["-j", str(jobs)])
    run_cmd(build_cmd, cwd=ROOT, env=env)

    exe_name = "ptopner.exe" if os.name == "nt" else "ptopner"
    for cand in (ptopner_build / exe_name, ptopner_build / build_type / exe_name, ptopner_build / "Release" / exe_name):
        if cand.is_file():
            log(f"built PToPNer: {cand}")
            return cand.resolve()
    return None


def do_test(build_dir: Path, build_type: str = "Release", test_filter: str | None = None) -> None:
    cmd = ["ctest", "--test-dir", str(build_dir.resolve()), "-C", build_type, "--output-on-failure"]
    if test_filter:
        cmd.extend(["-R", test_filter])
    run_cmd(cmd, cwd=ROOT)
    log("all unit tests passed")


def do_smoke(ptpn_bin: Path, out_dir: Path) -> None:
    ptpn_bin = ensure_ptpn_bin(ptpn_bin)
    smoke_dir = out_dir.resolve()
    smoke_dir.mkdir(parents=True, exist_ok=True)
    checks = [
        [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(FIXTURES_DIR / "motivating-examples" / "hw.json"),
            "--no-analysis",
            "--export-tdg",
            str(smoke_dir / "hw.tdg.mmd"),
            "--export-ptpn",
            str(smoke_dir / "hw.ptpn.dot"),
            "--export-wcet",
            str(smoke_dir / "hw.wcet.json"),
        ],
        [
            str(ptpn_bin),
            "check",
            "-f",
            str(FIXTURES_DIR / "introduction" / "demo-pending.json"),
            "--diagnostics",
            "json",
        ],
        [
            str(ptpn_bin),
            "inspect",
            "-f",
            str(FIXTURES_DIR / "introduction" / "demo.json"),
        ],
        [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(FIXTURES_DIR / "introduction" / "demo.json"),
            "--no-analysis",
            "--export-tdg",
            str(smoke_dir / "demo.tdg.mmd"),
        ],
        [str(ptpn_bin), "explain", "E-VAL-015"],
    ]
    for cmd in checks:
        run_cmd(cmd, cwd=ROOT)
    log(f"CLI smoke checks passed (outputs in {smoke_dir})")


# ---------------------------------------------------------------------------
# Core TDG Benchmark Suites (p-bench / s-bench / t-bench + l-bench)
# ---------------------------------------------------------------------------


@dataclass
class SuiteRunRow:
    suite: str
    case: str
    ok: bool
    error: str = ""
    places: int | None = None
    transitions: int | None = None
    scg_states: int | None = None
    scg_edges: int | None = None
    scg_truncated: bool = False
    scg_table_bytes: int | None = None
    ms_scg_build: float | None = None
    ms_path_lp: float | None = None
    ms_wall: float | None = None
    outputs: list[str] = field(default_factory=list)


@dataclass
class LBenchRow:
    case: str
    file: str
    tasks: int
    cpus: int
    locks: int
    lanes: int = 0
    periodic_tasks: int = 0
    reviewer_case: bool = False
    max_states: int = 0
    canonicalization: str = "equality"
    extrapolation: bool = False
    ok: bool = False
    error: str = ""
    places: int | None = None
    transitions: int | None = None
    scg_states: int | None = None
    scg_edges: int | None = None
    scg_truncated: bool = False
    scg_table_bytes: int | None = None
    ms_scg_build: float | None = None
    ms_wall: float | None = None
    validate_tdg_only: bool = False
    outputs: list[str] = field(default_factory=list)


def _run_ptpn_capture(cmd: list[str]) -> tuple[int, str, float]:
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False, cwd=str(ROOT))
    wall_ms = round((time.perf_counter() - t0) * 1000.0, 2)
    return proc.returncode, proc.stdout + proc.stderr, wall_ms


def _load_telemetry(path: Path) -> dict[str, Any]:
    if not path.is_file():
        return {}
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
        return {}


def run_pst_suites(
    ptpn_bin: Path,
    suites: list[str],
    out_dir: Path,
    max_states: int,
    *,
    exact_wcrt: bool = False,
    export_dots: bool = False,
    dry_run: bool = False,
) -> int:
    cases: list[tuple[str, Path]] = []
    for suite in suites:
        suite_dir = FIXTURES_DIR / suite
        if not suite_dir.is_dir():
            log(f"warning: missing suite directory {suite_dir}")
            continue
        for p in sorted(suite_dir.glob("*.json")):
            cases.append((suite, p))
    if not cases:
        log("error: no benchmark JSON files found")
        return 1

    if dry_run:
        for suite, path in cases:
            print(f"[dry-run] suite {suite}/{path.stem}")
        return 0

    rows: list[SuiteRunRow] = []
    for suite, input_path in cases:
        case = input_path.stem
        case_out = out_dir / "pst" / suite
        case_out.mkdir(parents=True, exist_ok=True)
        tel_path = case_out / f"{case}.telemetry.json"
        cmd = [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(input_path),
            "-m",
            str(max_states),
            "--export-telemetry",
            str(tel_path),
        ]
        if not exact_wcrt:
            cmd.append("--no-exact-wcrt")
        outputs = [str(tel_path)]
        if export_dots:
            ptpn_dot = case_out / f"{case}.ptpn.dot"
            scg_dot = case_out / f"{case}.scg.dot"
            cmd.extend(["--export-ptpn", str(ptpn_dot), "--export-scg", str(scg_dot)])
            outputs.extend([str(ptpn_dot), str(scg_dot)])

        print(f"[*] {suite}/{case} ...", flush=True)
        row = SuiteRunRow(suite=suite, case=case, ok=False, outputs=outputs)
        try:
            rc, text, wall_ms = _run_ptpn_capture(cmd)
        except OSError as exc:
            row.error = str(exc)
            rows.append(row)
            print(f"    FAILED: {row.error}")
            continue

        row.ms_wall = wall_ms
        tel = _load_telemetry(tel_path)
        if tel:
            row.places = tel.get("net_places")
            row.transitions = tel.get("net_transitions")
            row.scg_states = tel.get("scg_classes")
            row.scg_edges = tel.get("scg_edges")
            row.scg_truncated = bool(tel.get("truncated", False))
            row.scg_table_bytes = tel.get("scg_table_bytes")
            timing = tel.get("timing_ms", {})
            row.ms_scg_build = timing.get("scg_build_ms")
            row.ms_path_lp = timing.get("path_lp_ms")

        if rc != 0:
            row.error = text.strip()[:400]
        elif not tel_path.is_file():
            row.error = f"missing telemetry output: {tel_path}"
        else:
            row.ok = True

        rows.append(row)
        print(f"    {'ok' if row.ok else 'FAILED: ' + row.error}")

    out_dir.mkdir(parents=True, exist_ok=True)
    summary_json = out_dir / "pst-summary.json"
    summary_csv = out_dir / "pst-summary.csv"
    summary_json.write_text(
        json.dumps({"suites": suites, "runs": [asdict(r) for r in rows]}, indent=2) + "\n",
        encoding="utf-8",
    )
    fieldnames = [
        "suite",
        "case",
        "ok",
        "places",
        "transitions",
        "scg_states",
        "scg_edges",
        "scg_truncated",
        "scg_table_bytes",
        "ms_scg_build",
        "ms_path_lp",
        "ms_wall",
        "error",
    ]
    with summary_csv.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            d = asdict(r)
            w.writerow({k: d.get(k) for k in fieldnames})

    header = f"{'suite':<9} {'case':<28} {'ok':<4} {'P/T':<10} {'SCG s/e':<15} {'scg_ms':<9} {'wall_ms':<9}"
    print("\n" + header)
    print("-" * len(header))
    for r in rows:
        pt = f"{r.places}/{r.transitions}" if r.places is not None else "-"
        scg = f"{r.scg_states}/{r.scg_edges}" if r.scg_states is not None else "-"
        sms = f"{r.ms_scg_build:.2f}" if isinstance(r.ms_scg_build, (int, float)) else "-"
        wms = f"{r.ms_wall:.2f}" if isinstance(r.ms_wall, (int, float)) else "-"
        print(f"{r.suite:<9} {r.case:<28} {'yes' if r.ok else 'no':<4} {pt:<10} {scg:<15} {sms:<9} {wms:<9}")
    print(f"\nsummary: {summary_json}\nsummary: {summary_csv}")
    return 1 if any(not r.ok for r in rows) else 0


def _recommended_lbench_max_states(tasks: int, periodic_tasks: int) -> int:
    base = 10_000
    if tasks >= 100:
        base = 1_000_000
    elif tasks >= 80:
        base = 300_000
    elif tasks >= 60:
        base = 50_000
    elif tasks >= 40:
        base = 20_000
    return int(base * 1.5) if periodic_tasks >= 2 else base


def run_lbench_suite(
    ptpn_bin: Path,
    out_dir: Path,
    max_states: int,
    *,
    case_filter: list[str] | None = None,
    reviewer_case: bool = False,
    canonicalization: str = "equality",
    extrapolation: bool = False,
    validate_tdg_only: bool = False,
    export_dots: bool = False,
    dry_run: bool = False,
) -> int:
    lbench_dir = FIXTURES_DIR / "l-bench"
    manifest_path = lbench_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.is_file() else {}
    case_meta = {c["filename"]: c for c in manifest.get("cases", [])}
    all_paths = {p.name: p for p in lbench_dir.glob("pipeline-*.json")}

    if case_meta:
        ordered = [all_paths[name] for name in case_meta if name in all_paths]
    else:
        ordered = sorted(all_paths.values())

    if reviewer_case:
        wanted = {name for name, meta in case_meta.items() if meta.get("reviewer_case")}
        cases = [p for p in ordered if p.name in wanted]
    elif case_filter:
        wanted = set(case_filter)
        cases = [
            p
            for p in ordered
            if p.stem in wanted or p.stem.removeprefix("pipeline-") in wanted or p.name in wanted
        ]
    else:
        cases = ordered

    if not cases:
        log("error: no l-bench pipeline JSON files matched")
        return 1

    if dry_run:
        for p in cases:
            meta = case_meta.get(p.name, {})
            print(f"[dry-run] l-bench {p.name} tasks={meta.get('num_tasks', '?')} lanes={meta.get('num_lanes', '?')}")
        return 0

    rows: list[LBenchRow] = []
    lb_out = out_dir / "l-bench"
    lb_out.mkdir(parents=True, exist_ok=True)

    for path in cases:
        doc = json.loads(path.read_text(encoding="utf-8"))
        cfg = doc.get("configuration", {})
        nodes = doc.get("nodes", [])
        meta = case_meta.get(path.name, {})
        tasks = sum(1 for n in nodes if n.get("type") == "task")
        periodic = len(cfg.get("periodic", []))
        eff_max = max(max_states, _recommended_lbench_max_states(tasks, periodic)) if max_states <= 0 else max_states

        row = LBenchRow(
            case=path.stem,
            file=path.name,
            tasks=tasks,
            cpus=cfg.get("num_cpus", 0),
            locks=len(cfg.get("shared_locks", [])) + len(cfg.get("resources", [])),
            lanes=int(meta.get("num_lanes", 0)),
            periodic_tasks=periodic,
            reviewer_case=bool(meta.get("reviewer_case", False)),
            max_states=eff_max,
            canonicalization=canonicalization,
            extrapolation=extrapolation,
            validate_tdg_only=validate_tdg_only,
        )

        if validate_tdg_only:
            mmd_path = lb_out / f"{path.stem}.tdg.mmd"
            cmd = [str(ptpn_bin), "analyze", "-f", str(path), "--no-analysis", "--export-tdg", str(mmd_path)]
            row.outputs = [str(mmd_path)]
            tel_path = None
        else:
            tel_path = lb_out / f"{path.stem}.telemetry.json"
            cmd = [
                str(ptpn_bin),
                "analyze",
                "-f",
                str(path),
                "-m",
                str(eff_max),
                "--canonicalization",
                canonicalization,
                "--no-exact-wcrt",
                "--export-telemetry",
                str(tel_path),
            ]
            if extrapolation:
                cmd.append("--extrapolation")
            row.outputs = [str(tel_path)]
            if export_dots:
                ptpn_dot = lb_out / f"{path.stem}.ptpn.dot"
                scg_dot = lb_out / f"{path.stem}.scg.dot"
                cmd.extend(["--export-ptpn", str(ptpn_dot), "--export-scg", str(scg_dot)])
                row.outputs.extend([str(ptpn_dot), str(scg_dot)])

        print(f"[*] l-bench/{path.name} (max_states={eff_max}) ...", flush=True)
        try:
            rc, text, wall_ms = _run_ptpn_capture(cmd)
        except OSError as exc:
            row.error = str(exc)
            rows.append(row)
            print(f"    FAILED: {row.error}")
            continue

        row.ms_wall = wall_ms
        if tel_path is not None:
            tel = _load_telemetry(tel_path)
            if tel:
                row.places = tel.get("net_places")
                row.transitions = tel.get("net_transitions")
                row.scg_states = tel.get("scg_classes")
                row.scg_edges = tel.get("scg_edges")
                row.scg_truncated = bool(tel.get("truncated", False))
                row.scg_table_bytes = tel.get("scg_table_bytes")
                row.ms_scg_build = tel.get("timing_ms", {}).get("scg_build_ms")

        if rc != 0:
            row.error = text.strip()[:400]
        elif any(not Path(p).is_file() for p in row.outputs):
            row.error = "missing expected output file"
        else:
            row.ok = True

        rows.append(row)
        print(f"    {'ok' if row.ok else 'FAILED: ' + row.error}")

    summary_json = out_dir / "lbench-summary.json"
    summary_csv = out_dir / "lbench-summary.csv"
    summary_json.write_text(
        json.dumps(
            {
                "suite": "l-bench",
                "topology": manifest.get("topology"),
                "runs": [asdict(r) for r in rows],
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    fieldnames = [
        "case",
        "file",
        "tasks",
        "cpus",
        "locks",
        "lanes",
        "periodic_tasks",
        "reviewer_case",
        "max_states",
        "canonicalization",
        "extrapolation",
        "ok",
        "places",
        "transitions",
        "scg_states",
        "scg_edges",
        "scg_truncated",
        "scg_table_bytes",
        "ms_scg_build",
        "ms_wall",
        "validate_tdg_only",
        "error",
    ]
    with summary_csv.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            d = asdict(r)
            w.writerow({k: d.get(k) for k in fieldnames})

    header = f"{'case':<24} {'ok':<4} {'T/C/L':<10} {'P/T':<10} {'SCG s/e':<18} {'scg_ms':<9} {'wall_ms':<9}"
    print("\n" + header)
    print("-" * len(header))
    for r in rows:
        tcl = f"{r.tasks}/{r.cpus}/{r.locks}"
        pt = f"{r.places}/{r.transitions}" if r.places is not None else "-"
        scg = f"{r.scg_states}/{r.scg_edges}" if r.scg_states is not None else "-"
        sms = f"{r.ms_scg_build:.2f}" if isinstance(r.ms_scg_build, (int, float)) else "-"
        wms = f"{r.ms_wall:.2f}" if isinstance(r.ms_wall, (int, float)) else "-"
        print(f"{r.case:<24} {'yes' if r.ok else 'no':<4} {tcl:<10} {pt:<10} {scg:<18} {sms:<9} {wms:<9}")
    print(f"\nsummary: {summary_json}\nsummary: {summary_csv}")
    return 1 if any(not r.ok for r in rows) else 0


# ---------------------------------------------------------------------------
# Probe, hw_comparison, Round-3, and Clean
# ---------------------------------------------------------------------------


def _build_bench_env(
    *,
    ptpn_bin: Path | None = None,
    results_dir: Path | None = None,
    tools_root: Path | None = None,
    tools_config: Path | None = None,
) -> dict[str, str]:
    env = os.environ.copy()
    env["PTPN_ROOT"] = str(ROOT)
    if ptpn_bin and ptpn_bin.is_file():
        env["PTPN_BIN"] = str(ptpn_bin.resolve())
    if results_dir is not None:
        env["PTPN_RESULTS_DIR"] = str(results_dir.expanduser().resolve())
    if tools_root is not None:
        env["BENCH_TOOLS_ROOT"] = str(tools_root.expanduser().resolve())
    if tools_config is not None:
        env["PTPN_TOOLS_CONFIG"] = str(tools_config.expanduser().resolve())
    scripts_dir = str(ROUND3_DIR / "scripts")
    env["PYTHONPATH"] = f"{scripts_dir}{os.pathsep}{env['PYTHONPATH']}" if env.get("PYTHONPATH") else scripts_dir
    return env


def do_probe(
    *,
    ptpn_bin: Path | None,
    out_dir: Path,
    tools_root: Path | None = None,
    tools_config: Path | None = None,
) -> int:
    probe_dir = out_dir.resolve()
    probe_dir.mkdir(parents=True, exist_ok=True)
    env = _build_bench_env(
        ptpn_bin=ptpn_bin,
        results_dir=probe_dir,
        tools_root=tools_root,
        tools_config=tools_config,
    )
    proc = subprocess.run(
        [sys.executable, str(ROUND3_DIR / "scripts" / "stage0_probe.py")],
        cwd=str(ROOT),
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        print(proc.stdout)
        print(proc.stderr, file=sys.stderr)
        return proc.returncode

    manifest_path = probe_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    tools = manifest.get("tools", {})

    header = f"{'tool':<10} {'status':<15} {'pinned':<24} {'match':<7} {'path'}"
    print("\n" + header)
    print("-" * len(header))
    for name, info in tools.items():
        pinned = info.get("pinned_version", "-")
        match = "-" if "version_match" not in info else ("yes" if info["version_match"] else "WARN")
        print(f"{name:<10} {info.get('status', '?'):<15} {pinned:<24} {match:<7} {info.get('path', '')}")
    print(f"\nmanifest: {manifest_path}")
    print("note: see benchmarks/README.md for pinned tool versions, download URLs, and Linux/Docker paths.")
    return 0


def do_hw(
    *,
    ptpn_bin: Path | None,
    case: str = "all",
    tools_root: Path | None = None,
    tina_container: str = "ubuntu-test",
    setup_tina: bool = False,
    ptpn_only: bool = False,
) -> int:
    if ptpn_only or os.name != "nt":
        resolved = ensure_ptpn_bin(resolve_ptpn_bin(ptpn_bin))
        if not ptpn_only and os.name != "nt":
            log("non-Windows host detected: running PrioritizedTPN across hw_comparison cases (use 'run.py round3 --batches E1' for full 6-tool Linux comparison)")
        selected = HW_CASES if case == "all" else [c for c in HW_CASES if c[0] == case]
        if not selected:
            raise RuntimeError(f"unknown hw_comparison case: {case}")
        for cname, tdg in selected:
            log(f"hw_comparison [{cname}]")
            run_cmd([str(resolved), "analyze", "-f", str(tdg), "--diagnostics", "json"], cwd=ROOT)
        return 0

    ps = shutil.which("powershell") or shutil.which("pwsh")
    if not ps:
        raise RuntimeError("PowerShell not found; pass --ptpn-only or install PowerShell")

    env = os.environ.copy()
    if ptpn_bin and ptpn_bin.is_file():
        env["PTPN_BIN"] = str(ptpn_bin.resolve())
    if tools_root:
        env["BENCH_TOOLS_ROOT"] = str(tools_root.expanduser().resolve())
    env["TINA_CONTAINER"] = tina_container

    if setup_tina:
        run_cmd(
            [ps, "-ExecutionPolicy", "Bypass", "-File", str(HW_DIR / "tina" / "setup_ubuntu_test.ps1")],
            cwd=ROOT,
            env=env,
        )

    cmd = [
        ps,
        "-ExecutionPolicy",
        "Bypass",
        "-File",
        str(HW_DIR / "run_benchmarks.ps1"),
        "-Case",
        case,
    ]
    run_cmd(cmd, cwd=ROOT, env=env)
    return 0


def do_round3(
    *,
    ptpn_bin: Path | None,
    probe: bool,
    batches: str,
    run_all: bool,
    verify_only: bool,
    results_dir: Path,
    tools_root: Path | None,
    tools_config: Path | None,
) -> int:
    cmd = [sys.executable, str(ROUND3_DIR / "run_all.py")]
    if probe:
        cmd.append("--probe")
    if batches:
        cmd.extend(["--batches", batches])
    if run_all:
        cmd.append("--all")
    if verify_only:
        cmd.append("--verify-only")
    cmd.extend(["--results-dir", str(results_dir.expanduser().resolve())])
    if tools_root:
        cmd.extend(["--tools-root", str(tools_root.expanduser().resolve())])
    if tools_config:
        cmd.extend(["--tools-config", str(tools_config.expanduser().resolve())])

    env = _build_bench_env(
        ptpn_bin=ptpn_bin,
        results_dir=results_dir,
        tools_root=tools_root,
        tools_config=tools_config,
    )
    proc = run_cmd(cmd, cwd=ROOT, env=env, check=False)
    return proc.returncode


def do_clean(*, include_build: bool = False) -> int:
    targets: list[Path] = [
        DEFAULT_OUT_DIR,
        BUILD_DIR_MARKER,
        ROUND3_DIR / "csv",
        ROUND3_DIR / "json",
        ROUND3_DIR / "models",
        ROUND3_DIR / "raw_logs",
        ROUND3_DIR / ".cache",
        ROUND3_DIR / "manifest.json",
        ROUND3_DIR / "SUMMARY_REPORT.md",
        ROUND3_DIR / "PAPER_TABLES_READY.md",
    ]
    if include_build:
        for p in ROOT.glob("build*"):
            if p.is_dir():
                targets.append(p)
        for p in ROOT.glob("cmake-build-*"):
            if p.is_dir():
                targets.append(p)
        for p in (TOOLS_DIR / "ptopner").glob("build*"):
            if p.is_dir():
                targets.append(p)

    removed = 0
    for t in targets:
        if t.is_dir():
            log(f"removing directory: {t}")
            shutil.rmtree(t)
            removed += 1
        elif t.is_file():
            log(f"removing file: {t}")
            t.unlink()
            removed += 1
    log(f"clean complete ({removed} path(s) removed)")
    return 0


# ---------------------------------------------------------------------------
# CLI Argument Parser
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="run.py",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = parser.add_subparsers(dest="command")

    # all (default when no subcommand is given)
    p_all = sub.add_parser("all", help="Build Release, run tests, smoke checks, tool probe, and core TDG suites")
    p_all.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR)
    p_all.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_all.add_argument("-j", "--jobs", type=int, default=None)
    p_all.add_argument("--clean-build", action="store_true", help="Clean build directory before building")
    p_all.add_argument("--skip-build", action="store_true")
    p_all.add_argument("--skip-tests", action="store_true")
    p_all.add_argument("--skip-smoke", action="store_true")
    p_all.add_argument("--skip-probe", action="store_true")
    p_all.add_argument("--skip-suites", action="store_true")
    p_all.add_argument("--with-hw", action="store_true", help="Also run benchmarks/hw_comparison")
    p_all.add_argument("--with-round3", action="store_true", help="Also run full benchmarks/round3_evaluation (--all)")
    p_all.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)

    # build
    p_build = sub.add_parser("build", help="Configure and build PrioritizedTPN offline from third_party/")
    p_build.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR)
    p_build.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_build.add_argument("-j", "--jobs", type=int, default=None)
    p_build.add_argument("--clean", action="store_true", help="Remove build directory before configuring")
    p_build.add_argument("--fresh", action="store_true", help="Pass --fresh to CMake configure")
    p_build.add_argument("--configure-only", action="store_true")
    p_build.add_argument("--no-tests", action="store_true", help="Configure with -DBUILD_TESTING=OFF")
    p_build.add_argument("--target", default=None, help="Build only a specific CMake target (e.g. ptpn)")
    p_build.add_argument("--test", action="store_true", help="Run CTest after a successful build")
    p_build.add_argument("--no-ptopner", action="store_true", help="Skip building vendored PToPNer under benchmarks/tools/ptopner/")
    p_build.add_argument("--no-init-submodules", action="store_true", help="Do not auto-initialize or download missing third_party dependencies")

    # test
    p_test = sub.add_parser("test", help="Build (unless --no-build) and run unit tests via CTest")
    p_test.add_argument("--build-dir", type=Path, default=None)
    p_test.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_test.add_argument("-j", "--jobs", type=int, default=None)
    p_test.add_argument("--no-build", action="store_true")
    p_test.add_argument("-R", "--filter", default=None, help="CTest regex filter (-R)")

    # smoke
    p_smoke = sub.add_parser("smoke", help="Run CLI smoke checks on fixture models")
    p_smoke.add_argument("--ptpn", type=Path, default=None)
    p_smoke.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR / "smoke")

    # probe
    p_probe = sub.add_parser("probe", help="Probe ptpn and pinned external Petri net tools")
    p_probe.add_argument("--ptpn", type=Path, default=None)
    p_probe.add_argument("--tools-root", type=Path, default=None)
    p_probe.add_argument("--tools-config", type=Path, default=None)
    p_probe.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR / "probe")

    # suites
    p_suites = sub.add_parser("suites", help="Run core TDG benchmark suites (p/s/t-bench + l-bench)")
    p_suites.add_argument("--ptpn", type=Path, default=None)
    p_suites.add_argument("-m", "--max-states", type=int, default=0, help="State-class cap (0 = auto per case; 10000 for p/s/t)")
    p_suites.add_argument("--suites", nargs="+", choices=BENCH_SUITES, default=list(BENCH_SUITES))
    p_suites.add_argument("--skip-suites", action="store_true", help="Skip p/s/t-bench")
    p_suites.add_argument("--skip-lbench", action="store_true", help="Skip l-bench")
    p_suites.add_argument("--lbench-cases", nargs="+", default=None, help="Specific l-bench cases (e.g. pipeline-40t-8c-5l)")
    p_suites.add_argument("--reviewer-case", action="store_true", help="Run only the reviewer l-bench case")
    p_suites.add_argument("--canonicalization", choices=("equality", "max-lower", "intersection"), default="equality")
    p_suites.add_argument("--extrapolation", action="store_true")
    p_suites.add_argument("--validate-tdg-only", action="store_true")
    p_suites.add_argument("--exact-wcrt", action="store_true", help="Enable full Path-LP exact WCRT on p/s/t suites")
    p_suites.add_argument("--export-dots", action="store_true", help="Also export .ptpn.dot and .scg.dot files")
    p_suites.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR / "suites")
    p_suites.add_argument("--dry-run", action="store_true")

    # hw
    p_hw = sub.add_parser("hw", help="Run 6-case cross-tool hw_comparison benchmark")
    p_hw.add_argument("--ptpn", type=Path, default=None)
    p_hw.add_argument("--case", default="all", choices=("all", *(c[0] for c in HW_CASES)))
    p_hw.add_argument("--tools-root", type=Path, default=None)
    p_hw.add_argument("--tina-container", default=os.environ.get("TINA_CONTAINER", "ubuntu-test"))
    p_hw.add_argument("--setup-tina", action="store_true", help="Run setup_ubuntu_test.ps1 before benchmarking")
    p_hw.add_argument("--ptpn-only", action="store_true", help="Run only PrioritizedTPN across the 6 cases")

    # round3
    p_r3 = sub.add_parser("round3", help="Run Round-3 comprehensive evaluation (E1-E4 + verification gates)")
    p_r3.add_argument("--ptpn", type=Path, default=None)
    p_r3.add_argument("--probe", action="store_true")
    p_r3.add_argument("--batches", default="", help="Comma-separated batches (e.g. E1,E2,E3,E4)")
    p_r3.add_argument("--all", action="store_true", dest="run_all")
    p_r3.add_argument("--verify-only", action="store_true")
    p_r3.add_argument("--results-dir", type=Path, default=DEFAULT_OUT_DIR / "round3")
    p_r3.add_argument("--tools-root", type=Path, default=None)
    p_r3.add_argument("--tools-config", type=Path, default=None)

    # clean
    p_clean = sub.add_parser("clean", help="Clean generated benchmark outputs and temporary caches")
    p_clean.add_argument("--build", action="store_true", help="Also remove CMake build* directories")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    if not raw_argv or raw_argv[0].startswith("-") and raw_argv[0] not in ("-h", "--help"):
        raw_argv = ["all"] + raw_argv
    args = parser.parse_args(raw_argv)

    try:
        if args.command == "build":
            do_build(
                build_dir=args.build_dir,
                build_type=args.build_type,
                jobs=args.jobs,
                clean=args.clean,
                fresh=args.fresh,
                configure_only=args.configure_only,
                build_testing=not args.no_tests,
                target=args.target,
                init_submodules=not args.no_init_submodules,
            )
            if not args.configure_only and not args.no_ptopner and args.target is None:
                do_build_ptopner(build_type=args.build_type, jobs=args.jobs, clean=args.clean)
            if args.test and not args.configure_only:
                do_test(args.build_dir, build_type=args.build_type)
            return 0

        if args.command == "test":
            bdir = args.build_dir or read_build_dir()
            if not args.no_build:
                do_build(build_dir=bdir, build_type=args.build_type, jobs=args.jobs, build_testing=True)
            do_test(bdir, build_type=args.build_type, test_filter=args.filter)
            return 0

        if args.command == "smoke":
            do_smoke(resolve_ptpn_bin(args.ptpn), args.out_dir)
            return 0

        if args.command == "probe":
            return do_probe(
                ptpn_bin=resolve_ptpn_bin(args.ptpn),
                out_dir=args.out_dir,
                tools_root=args.tools_root,
                tools_config=args.tools_config,
            )

        if args.command == "suites":
            ptpn_bin = resolve_ptpn_bin(args.ptpn)
            if not args.dry_run:
                ensure_ptpn_bin(ptpn_bin)
            rc = 0
            if not args.skip_suites:
                pst_max = args.max_states if args.max_states > 0 else 10_000
                rc |= run_pst_suites(
                    ptpn_bin,
                    args.suites,
                    args.out_dir,
                    pst_max,
                    exact_wcrt=args.exact_wcrt,
                    export_dots=args.export_dots,
                    dry_run=args.dry_run,
                )
            if not args.skip_lbench:
                rc |= run_lbench_suite(
                    ptpn_bin,
                    args.out_dir,
                    args.max_states,
                    case_filter=args.lbench_cases,
                    reviewer_case=args.reviewer_case,
                    canonicalization=args.canonicalization,
                    extrapolation=args.extrapolation,
                    validate_tdg_only=args.validate_tdg_only,
                    export_dots=args.export_dots,
                    dry_run=args.dry_run,
                )
            return rc

        if args.command == "hw":
            return do_hw(
                ptpn_bin=resolve_ptpn_bin(args.ptpn) if args.ptpn else resolve_ptpn_bin(),
                case=args.case,
                tools_root=args.tools_root,
                tina_container=args.tina_container,
                setup_tina=args.setup_tina,
                ptpn_only=args.ptpn_only,
            )

        if args.command == "round3":
            return do_round3(
                ptpn_bin=resolve_ptpn_bin(args.ptpn) if args.ptpn else resolve_ptpn_bin(),
                probe=args.probe,
                batches=args.batches,
                run_all=args.run_all,
                verify_only=args.verify_only,
                results_dir=args.results_dir,
                tools_root=args.tools_root,
                tools_config=args.tools_config,
            )

        if args.command == "clean":
            return do_clean(include_build=args.build)

        if args.command == "all":
            ptpn_bin = resolve_ptpn_bin(build_dir=args.build_dir)
            if not args.skip_build:
                ptpn_bin = do_build(
                    build_dir=args.build_dir,
                    build_type=args.build_type,
                    jobs=args.jobs,
                    clean=args.clean_build,
                    build_testing=not args.skip_tests,
                )
                do_build_ptopner(build_type=args.build_type, jobs=args.jobs, clean=args.clean_build)
            if not args.skip_tests:
                do_test(args.build_dir, build_type=args.build_type)
            if not args.skip_smoke:
                do_smoke(ptpn_bin, args.out_dir / "smoke")
            if not args.skip_probe:
                do_probe(ptpn_bin=ptpn_bin, out_dir=args.out_dir / "probe")
            rc = 0
            if not args.skip_suites:
                rc |= run_pst_suites(ptpn_bin, list(BENCH_SUITES), args.out_dir / "suites", 10_000)
                rc |= run_lbench_suite(ptpn_bin, args.out_dir / "suites", 0, reviewer_case=False)
            if args.with_hw:
                rc |= do_hw(ptpn_bin=ptpn_bin)
            if args.with_round3:
                rc |= do_round3(
                    ptpn_bin=ptpn_bin,
                    probe=True,
                    batches="",
                    run_all=True,
                    verify_only=False,
                    results_dir=args.out_dir / "round3",
                    tools_root=None,
                    tools_config=None,
                )
            return rc

    except subprocess.CalledProcessError as exc:
        print(f"error: command failed with exit code {exc.returncode}", file=sys.stderr)
        return exc.returncode or 1
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
