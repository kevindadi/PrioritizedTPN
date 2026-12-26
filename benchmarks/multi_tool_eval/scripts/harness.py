#!/usr/bin/env python3
"""Shared sequential benchmark harness with portable tool discovery & Round-3 Measurement Iron Laws."""

import json
import os
import platform
import re
import shutil
import signal
import statistics
import subprocess
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

EVAL_DIR = Path(__file__).resolve().parents[1]
INPUTS_DIR = EVAL_DIR / "inputs"
ROOT = Path(os.environ.get("PTPN_ROOT", Path(__file__).resolve().parents[3])).resolve()
RESULTS_DIR = Path(
    os.environ.get("PTPN_RESULTS_DIR", ROOT / "out" / "benchmarks" / "multi_tool_eval")
).resolve()
RAW_LOGS_DIR = RESULTS_DIR / "raw_logs"
JSON_DIR = RESULTS_DIR / "json"
CSV_DIR = RESULTS_DIR / "csv"
MODELS_DIR = RESULTS_DIR / "models"


def _load_tools_config() -> Dict[str, str]:
    cfg_raw = os.environ.get("PTPN_TOOLS_CONFIG", "").strip()
    if not cfg_raw:
        return {}
    cfg_path = Path(cfg_raw).expanduser()
    if not cfg_path.is_file():
        return {}
    try:
        data = json.loads(cfg_path.read_text(encoding="utf-8"))
        return {str(k): str(v) for k, v in data.items() if isinstance(v, str)}
    except Exception:
        return {}


_TOOLS_CFG = _load_tools_config()


def _default_tools_root() -> Path:
    env_root = os.environ.get("BENCH_TOOLS_ROOT", "").strip()
    if env_root:
        return Path(env_root).expanduser()
    opt_tools = Path("/opt/tools")
    try:
        if opt_tools.is_dir() and any(opt_tools.iterdir()):
            return opt_tools
    except OSError:
        pass
    return ROOT / "benchmarks" / "tools"


BENCH_TOOLS_ROOT = _default_tools_root()


def _pick_match(base: Path, patterns: List[str]) -> Optional[Path]:
    for pat in patterns:
        if "*" in pat or "**" in pat:
            matches = sorted(p for p in base.glob(pat) if p.is_file())
            if matches:
                return matches[0]
        else:
            cand = base / pat
            if cand.is_file():
                return cand
    return None


def _resolve_tool(
    env_keys: List[str],
    cfg_key: str,
    which_names: List[str],
    search_roots: List[Path],
    patterns: List[str],
) -> Optional[Path]:
    # 1. Explicit environment override (honored strictly: nonexistent path disables fallback)
    for k in env_keys:
        raw = os.environ.get(k, "").strip()
        if raw:
            p = Path(raw).expanduser()
            if p.is_file():
                return p.resolve()
            if p.is_dir():
                found = _pick_match(p, patterns)
                return found.resolve() if found else None
            return None

    # 2. Optional JSON config file override
    if cfg_key in _TOOLS_CFG and _TOOLS_CFG[cfg_key].strip():
        p = Path(_TOOLS_CFG[cfg_key].strip()).expanduser()
        if p.is_file():
            return p.resolve()
        if p.is_dir():
            found = _pick_match(p, patterns)
            return found.resolve() if found else None
        return None

    # 3. System PATH lookup
    for name in which_names:
        w = shutil.which(name)
        if w:
            return Path(w).resolve()

    # 4. Standard workspace / Docker tool directories
    for root_dir in search_roots:
        if root_dir.is_dir():
            found = _pick_match(root_dir, patterns)
            if found:
                return found.resolve()
    return None


def _resolve_java_tool(tool_name: str) -> Optional[Path]:
    for env_k in ("JDK24_HOME", "JAVA_HOME"):
        raw = os.environ.get(env_k, "").strip()
        if raw:
            base = Path(raw).expanduser() / "bin"
            for cand_name in (tool_name, f"{tool_name}.exe"):
                cand = base / cand_name
                if cand.is_file():
                    return cand.resolve()
    w = shutil.which(tool_name)
    return Path(w).resolve() if w else None


def _is_wsl() -> bool:
    if platform.system() != "Linux":
        return False
    try:
        return "microsoft" in Path("/proc/version").read_text(encoding="utf-8", errors="ignore").lower()
    except OSError:
        return False


_IS_WIN = os.name == "nt"
_IS_WSL = _is_wsl()


def _read_build_dir_candidates() -> List[Path]:
    cands: List[Path] = []
    env_b = os.environ.get("PTPN_BUILD_DIR", "").strip()
    if env_b:
        p = Path(env_b).expanduser()
        cands.append((ROOT / p).resolve() if not p.is_absolute() else p.resolve())
    marker = ROOT / ".ptpn-build-dir"
    if marker.is_file():
        raw = marker.read_text(encoding="utf-8", errors="ignore").strip()
        if raw:
            p = Path(raw).expanduser()
            cands.append((ROOT / p).resolve() if not p.is_absolute() else p.resolve())
    cands.extend([
        ROOT / "builds" / "release" / "bin",
        ROOT / "builds" / "release",
        ROOT / "builds" / "debug" / "bin",
        ROOT / "builds" / "debug",
        ROOT / "builds" / "r3-linux" / "bin",
        ROOT / "builds" / "r3-linux",
        ROOT / "build",
        ROOT / "build-vs",
        ROOT / "build-r3-linux",
        ROOT / "build-debug",
    ])
    if not _IS_WIN:
        cands.append(Path("/usr/local/bin"))
    return cands


def _plat_patterns(unix_pats: List[str], win_pats: List[str], allow_wsl_win: bool = False) -> List[str]:
    if _IS_WIN:
        return win_pats
    if allow_wsl_win and _IS_WSL:
        return unix_pats + win_pats
    return unix_pats


def _plat_which(unix_names: List[str], win_names: List[str], allow_wsl_win: bool = False) -> List[str]:
    if _IS_WIN:
        return win_names
    if allow_wsl_win and _IS_WSL:
        return unix_names + win_names
    return unix_names


PTPN_BIN = _resolve_tool(
    ["PTPN_BIN"],
    "ptpn",
    _plat_which(["ptpn"], ["ptpn.exe"]),
    _read_build_dir_candidates(),
    _plat_patterns(
        ["bin/ptpn", "ptpn", "Release/ptpn", "**/ptpn"],
        ["bin/ptpn.exe", "ptpn.exe", "Release/ptpn.exe", "Debug/ptpn.exe", "**/ptpn.exe"],
    ),
)
PTOPNER_BIN = _resolve_tool(
    ["PTOPNER_BIN"],
    "ptopner",
    _plat_which(["ptopner"], ["ptopner.exe"]),
    [
        BENCH_TOOLS_ROOT / "ptopner",
        ROOT / "builds" / "ptopner",
        ROOT / "builds" / "r3-linux" / "ptopner",
        ROOT / "build-r3-linux" / "ptopner",
        Path("/opt/ptopner"),
    ],
    _plat_patterns(
        ["ptopner", "bin/ptopner", "**/ptopner"],
        ["ptopner.exe", "bin/ptopner.exe", "**/ptopner.exe"],
    ),
)
TINA_BIN = _resolve_tool(
    ["TINA_BIN", "TINA_HOME"],
    "tina",
    _plat_which(["tina"], ["tina.exe"]),
    [BENCH_TOOLS_ROOT / "tina", Path("/opt/tina")],
    _plat_patterns(
        ["bin/tina", "**/bin/tina", "tina", "**/tina"],
        ["bin/tina.exe", "**/bin/tina.exe", "tina.exe", "**/tina.exe"],
    ),
)
if TINA_BIN and not _IS_WIN and (TINA_BIN.parent.parent / "lib").is_dir():
    _tina_lib = str(TINA_BIN.parent.parent / "lib")
    _prev_ld = os.environ.get("LD_LIBRARY_PATH", "")
    TINA_ENV: Dict[str, str] = {"LD_LIBRARY_PATH": f"{_tina_lib}:{_prev_ld}".rstrip(":")}
else:
    TINA_ENV = {}

ROMEO_BIN = _resolve_tool(
    ["ROMEO_CLI", "ROMEO_BIN", "ROMEO_HOME"],
    "romeo",
    _plat_which(["romeo-cli"], ["romeo-cli.exe"]),
    [
        BENCH_TOOLS_ROOT / "romeo",
        ROOT / "builds" / "r3-linux" / "romeo-src",
        ROOT / "build-r3-linux" / "romeo-src",
        Path("/opt/romeo"),
    ],
    _plat_patterns(
        ["romeo-cli", "bin/romeo-cli", "**/romeo-cli"],
        ["bin/romeo-cli.exe", "romeo-cli.exe", "**/romeo-cli.exe"],
    ),
)
VERIFYTA_BIN = _resolve_tool(
    ["UPPAAL_VERIFYTA", "VERIFYTA_BIN", "UPPAAL_HOME"],
    "uppaal",
    _plat_which(["verifyta"], ["verifyta.exe"], allow_wsl_win=True),
    [BENCH_TOOLS_ROOT / "uppaal", Path("/opt/uppaal")],
    _plat_patterns(
        ["verifyta", "bin/verifyta", "**/verifyta"],
        ["bin/verifyta.exe", "verifyta.exe", "**/verifyta.exe"],
        allow_wsl_win=True,
    ),
)
JAVA_BIN = _resolve_java_tool("java")
JAVAC_BIN = _resolve_java_tool("javac")
ORIS_JAR = _resolve_tool(
    ["ORIS_JAR", "ORIS_HOME"],
    "oris_home",
    [],
    [BENCH_TOOLS_ROOT / "oris", Path("/opt/oris")],
    ["sirio-*.jar", "**/sirio-*.jar", "*.jar", "**/*.jar"],
)

_ORIS_CP_CACHE: Optional[str] = None
_ORIS_CP_CHECKED = False


def ensure_oris_classpath() -> Optional[str]:
    global _ORIS_CP_CACHE, _ORIS_CP_CHECKED
    if _ORIS_CP_CHECKED:
        return _ORIS_CP_CACHE
    _ORIS_CP_CHECKED = True
    if not ORIS_JAR or not ORIS_JAR.is_file() or not JAVA_BIN:
        return None
    jar_glob = f"{ORIS_JAR.parent}/*"
    for precompiled in (ROOT / "builds" / "r3-linux" / "oris_classes", ROOT / "build-r3-linux" / "oris_classes"):
        if (precompiled / "RunR3Sirio.class").is_file():
            _ORIS_CP_CACHE = f"{precompiled}{os.pathsep}{jar_glob}"
            return _ORIS_CP_CACHE
    java_src = Path(__file__).resolve().parent / "RunR3Sirio.java"
    cache_classes = RESULTS_DIR / ".cache" / "oris_classes"
    cls_file = cache_classes / "RunR3Sirio.class"
    if cls_file.is_file() and java_src.is_file() and cls_file.stat().st_mtime >= java_src.stat().st_mtime:
        _ORIS_CP_CACHE = f"{cache_classes}{os.pathsep}{jar_glob}"
        return _ORIS_CP_CACHE
    if JAVAC_BIN and java_src.is_file():
        cache_classes.mkdir(parents=True, exist_ok=True)
        cp_compile = _tools_win_or_native_cp(jar_glob)
        res = subprocess.run(
            [str(JAVAC_BIN), "-cp", cp_compile, "-d", str(cache_classes), str(java_src)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if res.returncode == 0 and cls_file.is_file():
            _ORIS_CP_CACHE = f"{cache_classes}{os.pathsep}{jar_glob}"
            return _ORIS_CP_CACHE
    return None


def _tools_win_or_native_cp(cp: str) -> str:
    if JAVA_BIN and JAVA_BIN.suffix.lower() == ".exe" and platform.system() == "Linux":
        parts = []
        for item in cp.split(os.pathsep):
            if item.endswith("/*"):
                parts.append(wsl_to_win_mixed(Path(item[:-2])) + "/*")
            else:
                parts.append(wsl_to_win_mixed(Path(item)))
        return ";".join(parts)
    return cp


def oris_java_cmd(extra_args: List[str]) -> Optional[List[str]]:
    cp = ensure_oris_classpath()
    if not cp or not JAVA_BIN:
        return None
    return [
        str(JAVA_BIN),
        "-Xms64m",
        "-Xmx10g",
        "-XX:MaxMetaspaceSize=512m",
        "-cp",
        _tools_win_or_native_cp(cp),
        "RunR3Sirio",
    ] + extra_args


def tool_available(name: str) -> bool:
    if name == "ptpn":
        return PTPN_BIN is not None and PTPN_BIN.is_file()
    if name == "ptopner":
        return PTOPNER_BIN is not None and PTOPNER_BIN.is_file()
    if name == "tina":
        return TINA_BIN is not None and TINA_BIN.is_file()
    if name == "romeo":
        return ROMEO_BIN is not None and ROMEO_BIN.is_file()
    if name == "uppaal":
        return VERIFYTA_BIN is not None and VERIFYTA_BIN.is_file()
    if name == "oris":
        return ensure_oris_classpath() is not None
    return False


MEMLIMIT_BYTES = int(float(os.environ.get("PTPN_MEMLIMIT_GB", "12")) * 1024 * 1024 * 1024)
DEFAULT_TIMEOUT_SEC = int(os.environ.get("PTPN_TIMEOUT_SEC", "600"))
E4_EXT_TIMEOUT_SEC = int(os.environ.get("PTPN_E4_EXT_TIMEOUT_SEC", "300"))
REPEAT_THRESHOLD_MS = float(os.environ.get("PTPN_REPEAT_UNDER_MS", "2000.0"))


def wsl_to_win_mixed(path: Path) -> str:
    s = str(path)
    if s.startswith("/mnt/") and len(s) > 6 and s[6] == "/":
        drive = s[5].upper()
        return f"{drive}:{s[6:]}"
    return s


def uppaal_arg_path(path: Path) -> str:
    if VERIFYTA_BIN and VERIFYTA_BIN.suffix.lower() == ".exe" and platform.system() == "Linux":
        return wsl_to_win_mixed(path)
    return str(path)


def parse_time_v(text: str) -> Dict[str, Any]:
    out: Dict[str, Any] = {}
    m = re.search(r"Elapsed \(wall clock\) time.*?:\s*(?:(\d+):)?(\d+):(\d+(?:\.\d+)?)", text)
    if m:
        h = int(m.group(1) or 0)
        mins = int(m.group(2))
        secs = float(m.group(3))
        out["time_v_wall_ms"] = round((h * 3600 + mins * 60 + secs) * 1000.0, 2)
    m = re.search(r"User time \(seconds\):\s*([\d.]+)", text)
    if m:
        out["user_ms"] = round(float(m.group(1)) * 1000.0, 2)
    m = re.search(r"System time \(seconds\):\s*([\d.]+)", text)
    if m:
        out["sys_ms"] = round(float(m.group(1)) * 1000.0, 2)
    if "user_ms" in out or "sys_ms" in out:
        out["cpu_ms"] = round(out.get("user_ms", 0.0) + out.get("sys_ms", 0.0), 2)
    m = re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", text)
    if m:
        out["peak_rss_kb"] = int(m.group(1))
    m = re.search(r"Major \(requiring I/O\) page faults:\s*(\d+)", text)
    if m:
        out["major_page_faults"] = int(m.group(1))
    return out


def parse_uppaal_rss_kb(stdout_text: str) -> Optional[int]:
    vals = [int(m.group(1)) for m in re.finditer(r"Resident memory used\s*:\s*(\d+)\s*KiB", stdout_text)]
    return max(vals) if vals else None


def parse_uppaal_cpu_ms(stdout_text: str) -> Optional[float]:
    vals = [int(m.group(1)) for m in re.finditer(r"CPU user time used\s*:\s*(\d+)\s*ms", stdout_text)]
    return round(float(sum(vals)), 2) if vals else None


def run_once(
    cmd: List[str],
    log_prefix: Path,
    timeout_sec: int = DEFAULT_TIMEOUT_SEC,
    env_extra: Optional[Dict[str, str]] = None,
    use_prlimit: bool = True,
    input_text: Optional[str] = None,
    parse_uppaal_rss: bool = False,
) -> Dict[str, Any]:
    log_prefix.parent.mkdir(parents=True, exist_ok=True)

    inner_cmd = list(cmd)
    if use_prlimit and shutil.which("prlimit"):
        inner_cmd = ["prlimit", f"--as={MEMLIMIT_BYTES}"] + inner_cmd

    if Path("/usr/bin/time").is_file():
        wrapped = ["/usr/bin/time", "-v"] + inner_cmd
    else:
        wrapped = inner_cmd

    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)

    timed_out = False
    t0 = time.perf_counter()
    try:
        proc = subprocess.Popen(
            wrapped,
            stdin=subprocess.PIPE if input_text is not None else subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            cwd=str(ROOT),
            start_new_session=(os.name != "nt"),
        )
    except FileNotFoundError as exc:
        return {
            "cmd": cmd,
            "rc": 127,
            "status": "missing_binary",
            "wall_ms": 0.0,
            "cpu_ms": 0.0,
            "time_v_wall_ms": 0.0,
            "peak_rss_kb": 0,
            "major_page_faults": 0,
            "stdout": "",
            "stderr": str(exc),
        }

    try:
        stdout_text, stderr_text = proc.communicate(input=input_text, timeout=timeout_sec)
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        timed_out = True
        if os.name != "nt":
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        else:
            proc.kill()
        if cmd and str(cmd[0]).lower().endswith("verifyta.exe") and shutil.which("taskkill.exe"):
            try:
                subprocess.run(
                    ["taskkill.exe", "/F", "/IM", "verifyta.exe"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=10,
                )
            except Exception:
                pass
        try:
            stdout_text, stderr_text = proc.communicate(timeout=5)
        except Exception:
            stdout_text, stderr_text = "", ""
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        rc = 124

    parsed_tv = parse_time_v(stderr_text)

    log_prefix.with_suffix(".stdout.log").write_text(stdout_text, encoding="utf-8")
    log_prefix.with_suffix(".stderr.log").write_text(stderr_text, encoding="utf-8")

    combined = f"{stdout_text}\n{stderr_text}"
    status = "ok"
    if timed_out or rc == 124 or "Command terminated by signal 9" in stderr_text or "Command exited with non-zero status 124" in stderr_text:
        status = "timeout"
    elif rc == 127 or "No such file or directory" in stderr_text:
        status = "missing_binary"
    elif (
        rc in (137, 134, 139)
        or "bad_alloc" in combined
        or "OutOfMemoryError" in combined
        or "Cannot allocate memory" in combined
        or "memory exhausted" in combined
    ):
        status = "memout"
    elif rc != 0:
        status = f"error_rc_{rc}"

    peak_rss_kb = parsed_tv.get("peak_rss_kb", 0)
    if parse_uppaal_rss:
        urss = parse_uppaal_rss_kb(stdout_text)
        if urss is not None:
            peak_rss_kb = urss

    cpu_ms = parsed_tv.get("cpu_ms", 0.0)
    if parse_uppaal_rss and cpu_ms == 0.0:
        ucpu = parse_uppaal_cpu_ms(stdout_text)
        if ucpu is not None:
            cpu_ms = ucpu

    return {
        "cmd": cmd,
        "rc": rc,
        "status": status,
        "wall_ms": wall_ms,
        "cpu_ms": cpu_ms,
        "time_v_wall_ms": parsed_tv.get("time_v_wall_ms", wall_ms),
        "peak_rss_kb": peak_rss_kb,
        "major_page_faults": parsed_tv.get("major_page_faults", 0),
        "stdout": stdout_text,
        "stderr": stderr_text,
    }


def run_median(
    cmd: List[str],
    log_prefix: Path,
    timeout_sec: int = DEFAULT_TIMEOUT_SEC,
    env_extra: Optional[Dict[str, str]] = None,
    use_prlimit: bool = True,
    input_text: Optional[str] = None,
    parse_uppaal_rss: bool = False,
    telemetry_path: Optional[Path] = None,
) -> Dict[str, Any]:
    """Run sequentially once; if status=='ok' and wall_ms < 2000ms, repeat 3x and pick median."""
    runs: List[Dict[str, Any]] = []
    r1 = run_once(cmd, log_prefix, timeout_sec, env_extra, use_prlimit, input_text, parse_uppaal_rss)
    if telemetry_path and telemetry_path.exists():
        r1["telemetry"] = json.loads(telemetry_path.read_text(encoding="utf-8"))
    runs.append(r1)

    if r1["status"] == "ok" and r1["wall_ms"] < REPEAT_THRESHOLD_MS:
        for idx in (2, 3):
            p = log_prefix.with_name(f"{log_prefix.name}_rep{idx}")
            ri = run_once(cmd, p, timeout_sec, env_extra, use_prlimit, input_text, parse_uppaal_rss)
            if telemetry_path and telemetry_path.exists():
                ri["telemetry"] = json.loads(telemetry_path.read_text(encoding="utf-8"))
            runs.append(ri)
        ordered = sorted(runs, key=lambda r: r["wall_ms"])
        med = dict(ordered[1])
        med["wall_ms"] = round(statistics.median([r["wall_ms"] for r in runs]), 2)
        med["cpu_ms"] = round(statistics.median([r["cpu_ms"] for r in runs]), 2)
        med["repetitions"] = len(runs)
        med["all_wall_ms"] = [r["wall_ms"] for r in runs]
        log_prefix.with_suffix(".stdout.log").write_text(med["stdout"], encoding="utf-8")
        log_prefix.with_suffix(".stderr.log").write_text(med["stderr"], encoding="utf-8")
        for idx in (2, 3):
            for ext in (".stdout.log", ".stderr.log"):
                f = log_prefix.with_name(f"{log_prefix.name}_rep{idx}").with_suffix(ext)
                if f.exists():
                    f.unlink()
        if telemetry_path and "telemetry" in med:
            telemetry_path.write_text(json.dumps(med["telemetry"], indent=2), encoding="utf-8")
        return med

    r1["repetitions"] = 1
    r1["all_wall_ms"] = [r1["wall_ms"]]
    return r1


def run_ptpn(
    tdg_path: Path,
    log_prefix: Path,
    telemetry_path: Path,
    extra_args: Optional[List[str]] = None,
    timeout_sec: int = DEFAULT_TIMEOUT_SEC,
    max_states: Optional[int] = None,
) -> Dict[str, Any]:
    if not tool_available("ptpn"):
        return {
            "status": "missing_binary",
            "wall_ms": 0.0,
            "cpu_ms": 0.0,
            "peak_rss_kb": 0,
            "telemetry": {},
        }
    telemetry_path.parent.mkdir(parents=True, exist_ok=True)
    cmd = [str(PTPN_BIN), "analyze", "-f", str(tdg_path), "--export-telemetry", str(telemetry_path)]
    if max_states is not None:
        cmd += ["-m", str(max_states)]
    if extra_args:
        cmd += extra_args

    runs: List[Dict[str, Any]] = []
    r1 = run_once(cmd, log_prefix, timeout_sec, use_prlimit=True)
    if telemetry_path.exists():
        r1["telemetry"] = json.loads(telemetry_path.read_text(encoding="utf-8"))
    runs.append(r1)

    if r1["status"] == "ok" and r1["wall_ms"] < REPEAT_THRESHOLD_MS:
        for idx in (2, 3):
            rep_tel = telemetry_path.with_name(f"{telemetry_path.stem}_rep{idx}.json")
            rep_cmd = [str(PTPN_BIN), "analyze", "-f", str(tdg_path), "--export-telemetry", str(rep_tel)]
            if max_states is not None:
                rep_cmd += ["-m", str(max_states)]
            if extra_args:
                rep_cmd += extra_args
            rep_log = log_prefix.with_name(f"{log_prefix.name}_rep{idx}")
            ri = run_once(rep_cmd, rep_log, timeout_sec, use_prlimit=True)
            if rep_tel.exists():
                ri["telemetry"] = json.loads(rep_tel.read_text(encoding="utf-8"))
                rep_tel.unlink()
            for ext in (".stdout.log", ".stderr.log"):
                f = rep_log.with_suffix(ext)
                if f.exists():
                    f.unlink()
            runs.append(ri)

        def sort_key(r: Dict[str, Any]) -> float:
            tel = r.get("telemetry", {}).get("timing_ms", {})
            return float(tel.get("scg_build_ms", 0.0)) + float(tel.get("path_lp_ms", 0.0)) + float(r["wall_ms"]) * 0.001

        ordered = sorted(runs, key=sort_key)
        med = dict(ordered[1])
        med["wall_ms"] = round(statistics.median([r["wall_ms"] for r in runs]), 2)
        med["cpu_ms"] = round(statistics.median([r["cpu_ms"] for r in runs]), 2)
        med["repetitions"] = 3
        med["all_wall_ms"] = [r["wall_ms"] for r in runs]
        if all("telemetry" in r and "timing_ms" in r["telemetry"] for r in runs):
            med_tel = dict(med["telemetry"])
            med_timing = dict(med_tel["timing_ms"])
            for k in ("scg_build_ms", "dbm_query_ms", "path_lp_ms", "scc_starv_ms"):
                vals = [float(r["telemetry"]["timing_ms"].get(k, 0.0)) for r in runs]
                med_timing[k] = round(statistics.median(vals), 4)
            med_tel["timing_ms"] = med_timing
            med["telemetry"] = med_tel
        if "telemetry" in med:
            telemetry_path.write_text(json.dumps(med["telemetry"], indent=2), encoding="utf-8")
        log_prefix.with_suffix(".stdout.log").write_text(med["stdout"], encoding="utf-8")
        log_prefix.with_suffix(".stderr.log").write_text(med["stderr"], encoding="utf-8")
        return med

    r1["repetitions"] = 1
    r1["all_wall_ms"] = [r1["wall_ms"]]
    return r1
