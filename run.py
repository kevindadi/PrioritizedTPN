#!/usr/bin/env python3
"""Unified one-click runner for PrioritizedTPN: build, test, smoke, probe, and isolated benchmarks.

All build variants live under `builds/` (e.g. `builds/release/bin/`, `builds/debug/bin/`,
`builds/<variant>/bin/`). Every benchmark suite under `benchmarks/<suite>/` is self-contained
and writes outputs strictly into `out/benchmarks/<suite>/`.

Examples:
  python run.py                                  # Default: build Release into builds/release/ and run core unit tests
  python run.py --build-type Debug               # Build Debug into builds/debug/ and run core unit tests
  python run.py build --variant custom --test    # Build custom variant into builds/custom/ and run CTest
  python run.py test -R Firing                   # Run matching core unit tests
  python run.py smoke                            # Run CLI smoke checks on benchmarks/examples/
  python run.py probe                            # Probe ptpn and pinned external Petri net tools
  python run.py bench --list                     # List all isolated benchmark suites
  python run.py bench tdg_to_ptpn                # Run TDG -> P-TPN lowering benchmark
  python run.py bench lock_protocols             # Run lock protocols benchmark
  python run.py bench scheduling_policies        # Run scheduling policies benchmark
  python run.py bench scalability --group topology symmetry
  python run.py bench hw_mutations               # Run hw.json mutation benchmark
  python run.py bench all                        # Run all 5 core P-TPN benchmark suites
  python run.py bench multi_tool_hw --case hw_jitter_cancel
  python run.py bench multi_tool_eval --all      # Run E1-E4 multi-tool evaluation + verification gates
  python run.py clean                            # Remove generated outputs (add --build to also remove builds/)
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent
BUILDS_DIR = ROOT / "builds"
DEFAULT_BUILD_DIR = BUILDS_DIR / "release"
BUILD_DIR_MARKER = ROOT / ".ptpn-build-dir"
DEFAULT_OUT_DIR = ROOT / "out"
BENCHMARKS_DIR = ROOT / "benchmarks"
EXAMPLES_DIR = BENCHMARKS_DIR / "examples"
TOOLS_DIR = BENCHMARKS_DIR / "tools"
MULTI_TOOL_HW_DIR = BENCHMARKS_DIR / "multi_tool_hw"
MULTI_TOOL_EVAL_DIR = BENCHMARKS_DIR / "multi_tool_eval"
PTPN_EXE = "ptpn.exe" if os.name == "nt" else "ptpn"

CORE_BENCH_SUITES: tuple[tuple[str, str], ...] = (
    ("tdg_to_ptpn", "TDG -> P-TPN isomorphic lowering compactness, feature coverage & latency"),
    ("lock_protocols", "Lock & resource protocols (plain mutex, PIP, PCP, SRP, spinlock, semaphore, hand-over-hand)"),
    ("scheduling_policies", "Scheduling policies (Fixed-Resume/Restart/Non-Preempt, RM, DM, EDF, LLF, FIFO, Hetero+ISR)"),
    ("scalability", "Multi-dimensional scalability (pipelines 10T-100T, time_scale, symmetry, topology)"),
    ("hw_mutations", "Systematic single-dimension mutations of the canonical hw.json motivating example"),
)
CORE_BENCH_NAMES = tuple(name for name, _ in CORE_BENCH_SUITES)

MULTI_TOOL_HW_CASES: tuple[str, ...] = (
    "hw_zero_comm",
    "hw",
    "hw_comm2",
    "hw_multi_preempt",
    "hw_prio_swap",
    "hw_jitter_cancel",
)

REQUIRED_SUBMODULES = ("json", "CLI11", "fmt", "spdlog", "unordered_dense", "googletest", "HiGHS")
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
            raise RuntimeError(f"failed to download third_party/{name} ({archive_url}): {download_err}")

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


def resolve_variant_build_dir(
    build_dir: Path | None = None,
    build_type: str = "Release",
    variant: str | None = None,
) -> Path:
    if build_dir is not None:
        p = build_dir.expanduser()
        return (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
    if variant:
        return (BUILDS_DIR / variant).resolve()
    return (BUILDS_DIR / build_type.lower()).resolve()


def read_build_dir() -> Path:
    env_dir = os.environ.get("PTPN_BUILD_DIR", "").strip()
    if env_dir:
        p = Path(env_dir).expanduser()
        return (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
    if BUILD_DIR_MARKER.is_file():
        raw = BUILD_DIR_MARKER.read_text(encoding="utf-8", errors="ignore").strip()
        if raw:
            p = Path(raw).expanduser()
            resolved = (ROOT / p).resolve() if not p.is_absolute() else p.resolve()
            if resolved.exists():
                return resolved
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
    for cand in (
        bdir / "bin" / PTPN_EXE,
        bdir / PTPN_EXE,
        bdir / "Release" / PTPN_EXE,
        bdir / "Debug" / PTPN_EXE,
    ):
        if cand.is_file():
            return cand.resolve()
    return (bdir / "bin" / PTPN_EXE).resolve()


def ensure_ptpn_bin(ptpn_bin: Path) -> Path:
    if ptpn_bin.is_file():
        return ptpn_bin
    raise RuntimeError(
        f"ptpn executable not found: {ptpn_bin}\n"
        "Build first with: python run.py"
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
    ptopner_build = BUILDS_DIR / "ptopner" / build_type.lower()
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
            str(BENCHMARKS_DIR / "hw_mutations" / "cases" / "01_hw_baseline.json"),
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
            str(EXAMPLES_DIR / "demo-pending.json"),
            "--diagnostics",
            "json",
        ],
        [
            str(ptpn_bin),
            "inspect",
            "-f",
            str(EXAMPLES_DIR / "demo.json"),
        ],
        [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(EXAMPLES_DIR / "demo.json"),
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
# Isolated Benchmark Dispatch & Tool Probe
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
    scripts_dir = str(MULTI_TOOL_EVAL_DIR / "scripts")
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
        [sys.executable, str(MULTI_TOOL_EVAL_DIR / "scripts" / "stage0_probe.py")],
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


def run_core_bench(
    suite_name: str,
    *,
    ptpn_bin: Path | None,
    out_root: Path | None = None,
    extra_args: list[str] | None = None,
) -> int:
    runner_script = BENCHMARKS_DIR / suite_name / "run.py"
    if not runner_script.is_file():
        raise RuntimeError(f"benchmark runner not found: {runner_script}")
    cmd = [sys.executable, str(runner_script)]
    if ptpn_bin is not None:
        cmd.extend(["--ptpn", str(ptpn_bin.resolve())])
    if out_root is not None:
        cmd.extend(["--out-dir", str((out_root / suite_name).resolve())])
    if extra_args:
        cmd.extend(extra_args)
    proc = run_cmd(cmd, cwd=ROOT, check=False)
    return proc.returncode


def do_multi_tool_hw(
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
            log("non-Windows host detected: running PrioritizedTPN across multi_tool_hw cases (use `run.py bench multi_tool_eval --batches E1` for full 6-tool Linux comparison)")
        selected = list(MULTI_TOOL_HW_CASES) if case == "all" else [c for c in MULTI_TOOL_HW_CASES if c == case]
        if not selected:
            raise RuntimeError(f"unknown multi_tool_hw case: {case}")
        for cname in selected:
            tdg = MULTI_TOOL_HW_DIR / "cases" / f"{cname}.json"
            log(f"multi_tool_hw [{cname}]")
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
            [ps, "-ExecutionPolicy", "Bypass", "-File", str(MULTI_TOOL_HW_DIR / "tina" / "setup_ubuntu_test.ps1")],
            cwd=ROOT,
            env=env,
        )

    cmd = [
        ps,
        "-ExecutionPolicy",
        "Bypass",
        "-File",
        str(MULTI_TOOL_HW_DIR / "run_benchmarks.ps1"),
        "-Case",
        case,
    ]
    run_cmd(cmd, cwd=ROOT, env=env)
    return 0


def do_multi_tool_eval(
    *,
    ptpn_bin: Path | None,
    extra_args: list[str],
    results_dir: Path | None = None,
    tools_root: Path | None = None,
    tools_config: Path | None = None,
) -> int:
    effective_results = (results_dir or (DEFAULT_OUT_DIR / "benchmarks" / "multi_tool_eval")).expanduser().resolve()
    cmd = [sys.executable, str(MULTI_TOOL_EVAL_DIR / "run_all.py"), "--results-dir", str(effective_results)]
    cmd.extend(extra_args)
    env = _build_bench_env(
        ptpn_bin=ptpn_bin,
        results_dir=effective_results,
        tools_root=tools_root,
        tools_config=tools_config,
    )
    proc = run_cmd(cmd, cwd=ROOT, env=env, check=False)
    return proc.returncode


def do_clean(*, include_build: bool = False) -> int:
    targets: list[Path] = [
        DEFAULT_OUT_DIR,
        BUILD_DIR_MARKER,
        MULTI_TOOL_EVAL_DIR / "csv",
        MULTI_TOOL_EVAL_DIR / "json",
        MULTI_TOOL_EVAL_DIR / "models",
        MULTI_TOOL_EVAL_DIR / "raw_logs",
        MULTI_TOOL_EVAL_DIR / ".cache",
        MULTI_TOOL_EVAL_DIR / "manifest.json",
        MULTI_TOOL_EVAL_DIR / "SUMMARY_REPORT.md",
        MULTI_TOOL_EVAL_DIR / "PAPER_TABLES_READY.md",
    ]
    if include_build:
        if BUILDS_DIR.is_dir():
            targets.append(BUILDS_DIR)
        for p in ROOT.glob("build*"):
            if p.is_dir() and p not in targets:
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


def print_bench_catalog() -> None:
    print("Core isolated P-TPN benchmark suites (output -> out/benchmarks/<suite>/):")
    for name, desc in CORE_BENCH_SUITES:
        print(f"  {name:<22} {desc}")
    print("\nMulti-tool comparison benchmarks (existing suites, renamed & isolated):")
    print(f"  {'multi_tool_hw':<22} 6-case aligned comparison vs UPPAAL / Oris / Romeo / PToPNer / TINA")
    print(f"  {'multi_tool_eval':<22} Comprehensive E1-E4 multi-tool evaluation & Gates 1-6 verification")
    print("\nUsage:")
    print("  python run.py bench <suite> [suite flags...]")
    print("  python run.py bench all                     # Run all 5 core suites")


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

    # build (default automated entrypoint)
    p_build = sub.add_parser("build", help="Configure and build PrioritizedTPN into builds/<variant>/")
    p_build.add_argument("--build-dir", type=Path, default=None, help="Explicit build directory (default: builds/<build-type>)")
    p_build.add_argument("--variant", default=None, help="Build variant name under builds/ (e.g. release, debug, asan)")
    p_build.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_build.add_argument("-j", "--jobs", type=int, default=None)
    p_build.add_argument("--clean", action="store_true", help="Remove build directory before configuring")
    p_build.add_argument("--fresh", action="store_true", help="Pass --fresh to CMake configure")
    p_build.add_argument("--configure-only", action="store_true")
    p_build.add_argument("--no-tests", action="store_true", help="Configure with -DBUILD_TESTING=OFF")
    p_build.add_argument("--target", default=None, help="Build only a specific CMake target (e.g. ptpn)")
    p_build.add_argument("--test", action="store_true", help="Run CTest after a successful build")
    p_build.add_argument("--with-ptopner", action="store_true", help="Also build vendored PToPNer into builds/ptopner/")
    p_build.add_argument("--no-init-submodules", action="store_true", help="Do not auto-initialize or download missing third_party dependencies")

    # test
    p_test = sub.add_parser("test", help="Build (unless --no-build) and run core unit tests via CTest")
    p_test.add_argument("--build-dir", type=Path, default=None, help="Explicit build directory (default: builds/<build-type> or last built)")
    p_test.add_argument("--variant", default=None, help="Build variant name under builds/")
    p_test.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_test.add_argument("-j", "--jobs", type=int, default=None)
    p_test.add_argument("--no-build", action="store_true")
    p_test.add_argument("-R", "--filter", default=None, help="CTest regex filter (-R)")

    # smoke
    p_smoke = sub.add_parser("smoke", help="Run CLI smoke checks on benchmarks/examples/")
    p_smoke.add_argument("--ptpn", type=Path, default=None)
    p_smoke.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR / "smoke")

    # probe
    p_probe = sub.add_parser("probe", help="Probe ptpn and pinned external Petri net tools")
    p_probe.add_argument("--ptpn", type=Path, default=None)
    p_probe.add_argument("--tools-root", type=Path, default=None)
    p_probe.add_argument("--tools-config", type=Path, default=None)
    p_probe.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR / "probe")

    # bench (unified dispatcher to isolated benchmark suites)
    p_bench = sub.add_parser("bench", help="Run one or all isolated benchmark suites under benchmarks/")
    p_bench.add_argument(
        "suite",
        nargs="?",
        default=None,
        choices=(*CORE_BENCH_NAMES, "all", "multi_tool_hw", "multi_tool_eval"),
        help="Isolated benchmark suite name (or 'all' for all 5 core suites)",
    )
    p_bench.add_argument("--list", action="store_true", help="List available isolated benchmark suites")
    p_bench.add_argument("--ptpn", type=Path, default=None, help="Explicit path to ptpn binary")
    p_bench.add_argument("--out-dir", type=Path, default=None, help="Override isolated output directory root")
    p_bench.add_argument("--tools-root", type=Path, default=None, help="External tools root (multi-tool suites)")
    p_bench.add_argument("--tools-config", type=Path, default=None, help="JSON tool map (multi_tool_eval)")
    p_bench.add_argument("--tina-container", default=os.environ.get("TINA_CONTAINER", "ubuntu-test"))
    p_bench.add_argument("--setup-tina", action="store_true", help="Deploy Linux TINA container (multi_tool_hw)")
    p_bench.add_argument("--ptpn-only", action="store_true", help="Run only PrioritizedTPN (multi_tool_hw)")

    # all (full pipeline: build + test + smoke + probe + core benches)
    p_all = sub.add_parser("all", help="Build Release, run core tests, smoke checks, tool probe, and core benchmarks")
    p_all.add_argument("--build-dir", type=Path, default=None)
    p_all.add_argument("--variant", default=None)
    p_all.add_argument("--build-type", default="Release", choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"))
    p_all.add_argument("-j", "--jobs", type=int, default=None)
    p_all.add_argument("--clean-build", action="store_true")
    p_all.add_argument("--skip-build", action="store_true")
    p_all.add_argument("--skip-tests", action="store_true")
    p_all.add_argument("--skip-smoke", action="store_true")
    p_all.add_argument("--skip-probe", action="store_true")
    p_all.add_argument("--skip-benchmarks", action="store_true")
    p_all.add_argument("--with-ptopner", action="store_true")
    p_all.add_argument("--with-multi-tool-hw", action="store_true")
    p_all.add_argument("--with-multi-tool-eval", action="store_true")
    p_all.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)

    # clean
    p_clean = sub.add_parser("clean", help="Clean generated outputs and temporary caches")
    p_clean.add_argument("--build", action="store_true", help="Also remove builds/ and legacy build* directories")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    if not raw_argv or (raw_argv[0].startswith("-") and raw_argv[0] not in ("-h", "--help")):
        raw_argv = ["build", "--test"] + raw_argv

    if raw_argv and raw_argv[0] == "bench":
        args, passthrough = parser.parse_known_args(raw_argv)
    else:
        args = parser.parse_args(raw_argv)
        passthrough = []

    try:
        if args.command == "build":
            bdir = resolve_variant_build_dir(args.build_dir, args.build_type, args.variant)
            do_build(
                build_dir=bdir,
                build_type=args.build_type,
                jobs=args.jobs,
                clean=args.clean,
                fresh=args.fresh,
                configure_only=args.configure_only,
                build_testing=not args.no_tests,
                target=args.target,
                init_submodules=not args.no_init_submodules,
            )
            if not args.configure_only and args.with_ptopner and args.target is None:
                do_build_ptopner(build_type=args.build_type, jobs=args.jobs, clean=args.clean)
            if args.test and not args.no_tests and not args.configure_only:
                do_test(bdir, build_type=args.build_type)
            return 0

        if args.command == "test":
            if args.build_dir is not None or args.variant is not None or args.build_type != "Release":
                bdir = resolve_variant_build_dir(args.build_dir, args.build_type, args.variant)
            else:
                bdir = read_build_dir()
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

        if args.command == "bench":
            if args.list or args.suite is None:
                print_bench_catalog()
                return 0
            ptpn_bin = resolve_ptpn_bin(args.ptpn)
            clean_extra = [x for x in passthrough if x != "--"]
            if args.suite == "all":
                rc = 0
                for name in CORE_BENCH_NAMES:
                    rc |= run_core_bench(
                        name,
                        ptpn_bin=ptpn_bin,
                        out_root=args.out_dir,
                        extra_args=clean_extra,
                    )
                return rc
            if args.suite in CORE_BENCH_NAMES:
                out_args = list(clean_extra)
                if args.out_dir is not None and "--out-dir" not in out_args:
                    out_args.extend(["--out-dir", str(args.out_dir.resolve())])
                return run_core_bench(args.suite, ptpn_bin=ptpn_bin, extra_args=out_args)
            if args.suite == "multi_tool_hw":
                hw_case = "all"
                if "--case" in clean_extra:
                    idx = clean_extra.index("--case")
                    if idx + 1 < len(clean_extra):
                        hw_case = clean_extra[idx + 1]
                return do_multi_tool_hw(
                    ptpn_bin=ptpn_bin,
                    case=hw_case,
                    tools_root=args.tools_root,
                    tina_container=args.tina_container,
                    setup_tina=args.setup_tina,
                    ptpn_only=args.ptpn_only,
                )
            if args.suite == "multi_tool_eval":
                return do_multi_tool_eval(
                    ptpn_bin=ptpn_bin,
                    extra_args=clean_extra,
                    results_dir=args.out_dir,
                    tools_root=args.tools_root,
                    tools_config=args.tools_config,
                )
            return 0

        if args.command == "clean":
            return do_clean(include_build=args.build)

        if args.command == "all":
            bdir = resolve_variant_build_dir(args.build_dir, args.build_type, args.variant)
            ptpn_bin = resolve_ptpn_bin(build_dir=bdir)
            if not args.skip_build:
                ptpn_bin = do_build(
                    build_dir=bdir,
                    build_type=args.build_type,
                    jobs=args.jobs,
                    clean=args.clean_build,
                    build_testing=not args.skip_tests,
                )
                if args.with_ptopner:
                    do_build_ptopner(build_type=args.build_type, jobs=args.jobs, clean=args.clean_build)
            if not args.skip_tests:
                do_test(bdir, build_type=args.build_type)
            if not args.skip_smoke:
                do_smoke(ptpn_bin, args.out_dir / "smoke")
            if not args.skip_probe:
                do_probe(ptpn_bin=ptpn_bin, out_dir=args.out_dir / "probe")
            rc = 0
            if not args.skip_benchmarks:
                for name in CORE_BENCH_NAMES:
                    rc |= run_core_bench(name, ptpn_bin=ptpn_bin, out_root=args.out_dir / "benchmarks")
            if args.with_multi_tool_hw:
                rc |= do_multi_tool_hw(ptpn_bin=ptpn_bin)
            if args.with_multi_tool_eval:
                rc |= do_multi_tool_eval(
                    ptpn_bin=ptpn_bin,
                    extra_args=["--all"],
                    results_dir=args.out_dir / "benchmarks" / "multi_tool_eval",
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
