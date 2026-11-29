#!/usr/bin/env python3
"""Configure and build PTPN offline using bundled third_party/ submodules.

Examples:
  ./test/fixtures/build.py
  ./test/fixtures/build.py --test
  ./test/fixtures/build.py --clean --build-type Debug
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_BUILD_DIR = ROOT / "build"
BUILD_DIR_MARKER = ROOT / ".ptpn-build-dir"


def log(msg: str) -> None:
    print(f"[*] {msg}", flush=True)


def run(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    check: bool = True,
) -> subprocess.CompletedProcess[str]:
    log(f"run: {' '.join(cmd)}")
    proc = subprocess.run(cmd, cwd=str(cwd) if cwd else None, text=True, check=False)
    if check and proc.returncode != 0:
        raise subprocess.CalledProcessError(proc.returncode, cmd)
    return proc


def require_tool(name: str) -> str:
    path = shutil.which(name)
    if not path:
        raise RuntimeError(
            f"required tool not found: {name}\n"
            f"  macOS: brew install {name}\n"
            f"  Debian/Ubuntu: sudo apt install {name}"
        )
    return path


def verify_submodules() -> None:
    required = ("json", "CLI11", "fmt", "spdlog", "unordered_dense", "googletest", "HiGHS")
    missing = [
        name for name in required if not (ROOT / "third_party" / name / "CMakeLists.txt").is_file()
    ]
    if missing:
        raise RuntimeError(
            f"missing third_party submodules ({', '.join(missing)}). "
            "Run: git submodule update --init --recursive"
        )


def configure(build_dir: Path, build_type: str, fresh: bool) -> None:
    require_tool("cmake")
    require_tool("ninja")
    verify_submodules()

    build_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        "cmake",
        "-S",
        str(ROOT),
        "-B",
        str(build_dir),
        "-G",
        "Ninja",
        f"-DCMAKE_BUILD_TYPE={build_type}",
    ]
    if fresh:
        cmd.append("--fresh")
    run(cmd, cwd=ROOT)


def build_project(build_dir: Path, jobs: int | None) -> None:
    cmd = ["cmake", "--build", str(build_dir)]
    if jobs is not None:
        cmd.extend(["-j", str(jobs)])
    run(cmd, cwd=ROOT)


def run_tests(build_dir: Path) -> None:
    run(["ctest", "--test-dir", str(build_dir), "--output-on-failure"], cwd=ROOT)


def write_build_dir_marker(build_dir: Path) -> None:
    build_dir = build_dir.expanduser().resolve()
    try:
        stored = str(build_dir.relative_to(ROOT))
    except ValueError:
        stored = str(build_dir)
    BUILD_DIR_MARKER.write_text(stored + "\n", encoding="utf-8")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=DEFAULT_BUILD_DIR,
        help=f"CMake build directory (default: {DEFAULT_BUILD_DIR})",
    )
    parser.add_argument(
        "--build-type",
        default="Release",
        choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"),
        help="CMake build type (default: Release)",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=None,
        help="parallel build jobs (default: cmake/ninja default)",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="remove build directory before configuring",
    )
    parser.add_argument(
        "--fresh",
        action="store_true",
        help="pass --fresh to cmake configure (ignore cache)",
    )
    parser.add_argument(
        "--configure-only",
        action="store_true",
        help="run cmake configure only, skip build",
    )
    parser.add_argument(
        "--test",
        action="store_true",
        help="run ctest after a successful build",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    build_dir = args.build_dir.expanduser().resolve()

    log(f"host: {platform.system()} {platform.machine()}")

    try:
        if args.clean and build_dir.exists():
            log(f"removing {build_dir}")
            shutil.rmtree(build_dir)

        configure(build_dir=build_dir, build_type=args.build_type, fresh=args.fresh)

        if args.configure_only:
            write_build_dir_marker(build_dir)
            log(f"recorded build directory in {BUILD_DIR_MARKER}")
            log("configure-only; done")
            return 0

        build_project(build_dir, args.jobs)
        write_build_dir_marker(build_dir)
        log(f"recorded build directory in {BUILD_DIR_MARKER}")

        ptpn_bin = build_dir / ("ptpn.exe" if os.name == "nt" else "ptpn")
        if ptpn_bin.is_file():
            log(f"built: {ptpn_bin}")
        else:
            log(f"warning: expected binary not found: {ptpn_bin}")

        if args.test:
            run_tests(build_dir)
            log("tests passed")

    except subprocess.CalledProcessError as exc:
        print(f"error: command failed with exit code {exc.returncode}", file=sys.stderr)
        return exc.returncode or 1
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
