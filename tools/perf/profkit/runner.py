"""Start the processes of a scenario, sample the profiled ones, and collect what they leave."""

from __future__ import annotations

import json
import os
import resource
import shutil
import signal
import socket
import subprocess
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

CLOCK_TICKS = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
ROOT_COPIES = ("data/common", "worlds/atlas/presets")


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def make_root(directory: Path, source: Path) -> Path:
    """A private server root holding the shipped data, so runs never touch the checkout."""
    directory.mkdir(parents=True, exist_ok=True)
    for relative in ROOT_COPIES:
        origin = source / relative
        if origin.is_dir():
            shutil.copytree(origin, directory / relative, dirs_exist_ok=True)
    return directory


def read_thread_times(pid: int) -> dict[int, dict[str, Any]]:
    """Per-thread CPU seconds from /proc; empty when the process is gone."""
    result: dict[int, dict[str, Any]] = {}
    try:
        tids = os.listdir(f"/proc/{pid}/task")
    except OSError:
        return result
    for entry in tids:
        try:
            text = Path(f"/proc/{pid}/task/{entry}/stat").read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        name = text[text.find("(") + 1:text.rfind(")")]
        fields = text[text.rfind(")") + 2:].split()
        try:
            cpu = (int(fields[11]) + int(fields[12])) / CLOCK_TICKS  # utime + stime
        except (IndexError, ValueError):
            continue
        result[int(entry)] = {"tid": int(entry), "name": name, "cpu_s": cpu}
    return result


class ThreadWatcher(threading.Thread):
    """Polls per-thread CPU time so threads that exit before the end are still counted."""

    def __init__(self, pid: int, interval: float = 0.25):
        super().__init__(daemon=True)
        self.pid = pid
        self.interval = interval
        self.seen: dict[int, dict[str, Any]] = {}
        self._stop_event = threading.Event()

    def run(self) -> None:
        while not self._stop_event.is_set():
            self.poll()
            self._stop_event.wait(self.interval)

    def poll(self) -> None:
        for tid, entry in read_thread_times(self.pid).items():
            old = self.seen.get(tid)
            if old is None or entry["cpu_s"] >= old["cpu_s"]:
                self.seen[tid] = entry

    def finish(self) -> list[dict[str, Any]]:
        self._stop_event.set()
        self.join(timeout=2)
        self.poll()
        return sorted(self.seen.values(), key=lambda entry: -entry["cpu_s"])


def child_of(pid: int, timeout: float = 20.0) -> int | None:
    """The process `perf record` started: perf's only child."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            for entry in os.listdir(f"/proc/{pid}/task"):
                text = Path(f"/proc/{pid}/task/{entry}/children").read_text(encoding="utf-8").split()
                if text:
                    return int(text[0])
        except OSError:
            pass
        try:
            os.kill(pid, 0)
        except OSError:
            return None
        time.sleep(0.05)
    return None


@dataclass
class Child:
    name: str
    argv: list[str]
    popen: subprocess.Popen
    started: float
    log: Path
    profiled: bool
    target_pid: int | None = None
    watcher: ThreadWatcher | None = None
    returncode: int | None = None
    wall_s: float = 0.0
    rusage: Any = None
    timed_out: bool = False
    extra: dict[str, Any] = field(default_factory=dict)


def start(name: str, argv: Sequence[str], env: dict[str, str], cwd: Path, log: Path,
          profiled: bool) -> Child:
    handle = open(log, "wb")
    popen = subprocess.Popen(list(argv), cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=handle,
                             stderr=subprocess.STDOUT)
    handle.close()
    child = Child(name, list(argv), popen, time.monotonic(), log, profiled)
    if profiled:
        child.target_pid = child_of(popen.pid)
    else:
        child.target_pid = popen.pid
    if child.target_pid:
        child.watcher = ThreadWatcher(child.target_pid)
        child.watcher.start()
    return child


def reap(child: Child, deadline: float) -> bool:
    """Wait for the child until `deadline` (monotonic). True when it ended; keeps rusage."""
    while True:
        try:
            pid, status, usage = os.wait4(child.popen.pid, os.WNOHANG)
        except ChildProcessError:
            return True
        if pid:
            child.popen.returncode = os.waitstatus_to_exitcode(status)
            child.returncode = child.popen.returncode
            child.rusage = usage
            child.wall_s = time.monotonic() - child.started
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)


def stop(child: Child, grace: float = 20.0) -> None:
    """Interrupt a child we started. perf record flushes its data on SIGINT."""
    if child.popen.poll() is not None or child.returncode is not None:
        return
    child.timed_out = True
    try:
        os.kill(child.popen.pid, signal.SIGINT)
    except OSError:
        return
    if not reap(child, time.monotonic() + grace):
        try:
            os.kill(child.popen.pid, signal.SIGKILL)
        except OSError:
            pass
        reap(child, time.monotonic() + 5)


def usage_dict(usage: Any) -> dict[str, Any] | None:
    if usage is None:
        return None
    return {"user_s": round(usage.ru_utime, 3), "system_s": round(usage.ru_stime, 3),
            "max_rss_kb": usage.ru_maxrss}


def perf_command(perf: str, data: Path, frequency: int, argv: Sequence[str]) -> list[str]:
    return [perf, "record", "-q", "-o", str(data), "-k", "CLOCK_MONOTONIC", "-e", "cpu-clock:u",
            "-F", str(frequency), "--call-graph", "dwarf,8192", "-m", "8M", "--", *argv]


def perf_script(perf: str, data: Path, out: Path, err: Path) -> int:
    command = [perf, "script", "-i", str(data), "--no-inline", "--show-lost-events",
               "-F", "comm,pid,tid,time,period,ip,sym,dso"]
    with open(out, "wb") as stdout, open(err, "wb") as stderr:
        return subprocess.run(command, stdout=stdout, stderr=stderr, check=False).returncode


def read_artifact(path: Path) -> dict[str, Any] | None:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return value if isinstance(value, dict) else None
