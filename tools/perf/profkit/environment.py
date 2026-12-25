"""What the run happened on: commit, build, CPU, machine load, and which profiler is usable."""

from __future__ import annotations

import glob
import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parents[3]


def _run(argv: list[str], cwd: Path | None = None, timeout: float = 30.0) -> tuple[int, str, str]:
    try:
        done = subprocess.run(argv, cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired) as error:
        return (127, "", str(error))
    return (done.returncode, done.stdout, done.stderr)


def git_stamp(repo: Path = REPO) -> dict[str, Any]:
    code, commit, _ = _run(["git", "rev-parse", "HEAD"], repo)
    if code != 0:
        return {"commit": "unknown", "dirty": None, "branch": None}
    _, branch, _ = _run(["git", "rev-parse", "--abbrev-ref", "HEAD"], repo)
    _, status, _ = _run(["git", "status", "--porcelain", "--untracked-files=no"], repo)
    return {"commit": commit.strip(), "dirty": bool(status.strip()), "branch": branch.strip()}


def cpu_model() -> str:
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.lower().startswith("model name"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or "unknown"


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def elf_compiler(path: Path) -> str | None:
    """The compiler named in the binary's .comment section, which survives a copy of the file."""
    readelf = shutil.which("readelf")
    if readelf:
        code, out, _ = _run([readelf, "-p", ".comment", str(path)])
        if code == 0:
            found = re.findall(r"\]\s+((?:GCC|clang|Ubuntu clang|Debian clang)[^\n]*)", out)
            if found:
                return "; ".join(dict.fromkeys(entry.strip() for entry in found))
    return None


def cmake_build_info(binary: Path) -> dict[str, str]:
    """Build type and compiler from a CMakeCache.txt near the binary, when there is one."""
    for parent in list(binary.resolve().parents)[:5]:
        cache = parent / "CMakeCache.txt"
        if cache.is_file():
            info = {}
            for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                for key, name in (("CMAKE_BUILD_TYPE", "build_type"),
                                  ("CMAKE_CXX_COMPILER", "compiler_path")):
                    if line.startswith(key + ":"):
                        info[name] = line.split("=", 1)[1].strip()
            info["cache"] = str(cache)
            return info
    return {}


def binary_stamp(binary: Path, build_type: str | None, compiler: str | None) -> dict[str, Any]:
    info = cmake_build_info(binary)
    compiler_text = compiler or elf_compiler(binary) or "unknown"
    return {
        "path": str(binary), "sha256": file_sha256(binary), "bytes": binary.stat().st_size,
        "mtime": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(binary.stat().st_mtime)),
        "build_type": build_type or info.get("build_type") or "unknown",
        "compiler": compiler_text,
        "build_type_source": "option" if build_type else ("CMakeCache.txt" if "build_type" in info
                                                           else "not recorded"),
    }


# --- machine load ---------------------------------------------------------------------------

def _cpu_times() -> tuple[int, int] | None:
    try:
        first = Path("/proc/stat").read_text(encoding="utf-8").splitlines()[0].split()
    except (OSError, IndexError):
        return None
    values = [int(value) for value in first[1:9]]
    idle = values[3] + values[4]
    return (sum(values), idle)


def _psi_cpu() -> float | None:
    try:
        text = Path("/proc/pressure/cpu").read_text(encoding="utf-8")
    except OSError:
        return None
    match = re.search(r"some avg10=([0-9.]+)", text)
    return float(match.group(1)) if match else None


class LoadMeter:
    """Whole-machine CPU busy share over an interval. Wall time is only trustworthy when it is low."""

    QUIET_BUSY_PCT = 25.0
    QUIET_LOAD_PER_CPU = 0.5

    def __init__(self) -> None:
        self.cpus = os.cpu_count() or 1
        self._start = _cpu_times()
        self._load_start = os.getloadavg() if hasattr(os, "getloadavg") else (0.0, 0.0, 0.0)

    def finish(self) -> dict[str, Any]:
        end = _cpu_times()
        busy = None
        if self._start and end and end[0] > self._start[0]:
            busy = 100.0 * (1 - (end[1] - self._start[1]) / (end[0] - self._start[0]))
        load_end = os.getloadavg() if hasattr(os, "getloadavg") else (0.0, 0.0, 0.0)
        quiet = (busy is not None and busy < self.QUIET_BUSY_PCT and
                 max(self._load_start[0], load_end[0]) / self.cpus < self.QUIET_LOAD_PER_CPU)
        return {"cpus": self.cpus, "loadavg1_start": round(self._load_start[0], 2),
                "loadavg1_end": round(load_end[0], 2),
                "machine_busy_pct": None if busy is None else round(busy, 1),
                "cpu_pressure_avg10": _psi_cpu(), "quiet": quiet,
                "wall_time_trustworthy": quiet}


# --- profiler discovery -------------------------------------------------------------------------

_PERF_CACHE: dict[str, Any] = {}


def _perf_works(path: str) -> tuple[bool, str]:
    """A perf binary counts only if it can record the event the tool uses."""
    with tempfile.TemporaryDirectory(prefix="lumprof-probe-") as scratch:
        code, _, err = _run([path, "record", "-q", "-o", str(Path(scratch) / "probe.data"),
                             "-e", "cpu-clock:u", "--", "true"], timeout=20)
    return (code == 0, err.strip().splitlines()[0] if err.strip() else f"exit {code}")


def find_perf(explicit: str | None = None) -> dict[str, Any]:
    """Locate a working `perf`. The /usr/bin wrapper often refuses on WSL; real builds live under
    /usr/lib/linux-tools-*/perf. Returns {"path", "version", "probe"} or {"path": None, "tried": [...]}.
    """
    key = explicit or ""
    if key in _PERF_CACHE:
        return _PERF_CACHE[key]
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    elif os.environ.get("LUMINUMBRA_PERF"):
        candidates.append(os.environ["LUMINUMBRA_PERF"])
    else:
        found = shutil.which("perf")
        if found:
            candidates.append(found)
        for pattern in ("/usr/lib/linux-tools-*/perf", "/usr/lib/linux-tools/*/perf",
                        "/usr/lib/linux-*-tools-*/perf"):
            candidates.extend(sorted(glob.glob(pattern), reverse=True))
    tried = []
    for path in dict.fromkeys(candidates):
        works, why = _perf_works(path)
        tried.append({"path": path, "works": works, "detail": why})
        if works:
            _, version, _ = _run([path, "--version"])
            result = {"path": path, "version": version.strip(), "tried": tried}
            _PERF_CACHE[key] = result
            return result
    result = {"path": None, "version": None, "tried": tried}
    _PERF_CACHE[key] = result
    return result


def hardware_counters(perf: str) -> bool:
    """Whether cycle and instruction counters exist (they are often missing on WSL)."""
    code, out, err = _run([perf, "stat", "-e", "cycles,instructions", "--", "true"], timeout=20)
    text = out + err
    return code == 0 and "<not supported>" not in text and "<not counted>" not in text


def machine_stamp() -> dict[str, Any]:
    return {"cpu": cpu_model(), "cpus": os.cpu_count(), "os": platform.platform(),
            "python": sys.version.split()[0]}
