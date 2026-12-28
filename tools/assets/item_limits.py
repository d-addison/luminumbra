"""Limits for a single evidence snapshot, including nested references."""

import hashlib
import os
import signal
import stat
import time
from contextlib import contextmanager
from pathlib import Path

MIB = 1 << 20
JSON_LIMIT = 4*MIB
MAX_FILES = 1024


class Expired(Exception):
    """The process-wide evidence deadline has expired."""


def expired(signum, frame):
    raise Expired("time limit")


@contextmanager
def deadline(seconds):
    start = time.monotonic()
    old = signal.signal(signal.SIGALRM, expired)
    previous, interval = signal.getitimer(signal.ITIMER_REAL)
    signal.setitimer(signal.ITIMER_REAL, min(previous or seconds, seconds))
    try:
        yield
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, old)
        if previous:
            remaining = previous - (time.monotonic() - start)
            if remaining <= 0:
                raise Expired("time limit")
            signal.setitimer(signal.ITIMER_REAL, remaining, interval)


def relative(path):
    if not isinstance(path, str) or not 0 < len(path) <= 512 or not path.isprintable():
        return False
    parts = path.split("/")
    return len(parts) <= 32 and not any(c in path for c in "\\:") and all(
        part not in ("", ".", "..") for part in parts)


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Files:
    """Read regular files under an open directory, once, without following links."""

    def __init__(self, root):
        self.root = Path(root).resolve(strict=True)
        self.hashes = {}
        self.validated_pcm = set()
        self.data = {}
        self.errors = {}
        self.total = 0
        self.identities = set()
        self.until = time.monotonic() + 90

    def read(self, path):
        if not relative(path):
            raise ValueError("invalid relative path")
        if path in self.errors:
            error, message = self.errors[path]
            raise error(message)
        if path not in self.data:
            if len(self.hashes) >= MAX_FILES:
                raise Expired("file count limit")
            self.hashes[path] = None
            try:
                with deadline(5):
                    data = self._read(path)
                    self.hashes[path] = sha(data)
                self.data[path] = data
            except (OSError, ValueError) as exc:
                self.errors[path] = (type(exc), str(exc))
                raise
        return self.data[path]

    def _read(self, path):
        limit = JSON_LIMIT if path.lower().endswith(".json") else 128*MIB
        limit = min(limit, 384*MIB - self.total)
        stop = min(self.until, time.monotonic()+5)
        flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
        fd = os.open(self.root, flags | os.O_DIRECTORY)
        try:
            parts = path.split("/")
            for index, part in enumerate(parts):
                mode = flags if index == len(parts)-1 else flags | os.O_DIRECTORY
                child = os.open(part, mode, dir_fd=fd)
                os.close(fd)
                fd = child
            info = os.fstat(fd)
            identity = info.st_dev, info.st_ino
            if not stat.S_ISREG(info.st_mode) or identity in self.identities:
                raise ValueError("non-regular or aliased input")
            if info.st_size > limit:
                raise ValueError("file byte limit")
            self.identities.add(identity)
            chunks = []
            remaining = info.st_size
            while remaining:
                if time.monotonic() > stop:
                    raise ValueError("read time limit")
                block = os.read(fd, min(MIB, remaining))
                if not block:
                    raise ValueError("short input")
                chunks.append(block)
                remaining -= len(block)
                self.total += len(block)
            if os.read(fd, 1) or time.monotonic() > stop:
                raise ValueError("input changed or read time limit")
            return b"".join(chunks)
        finally:
            os.close(fd)

    def collect(self, contract, decode):
        """Discover all pins for partial runs. The owner rule reports invalid entries."""
        def read(path, parse=False):
            try:
                data = self.read(path)
                if parse:
                    value = decode(data)
                    if isinstance(value, dict):
                        return value
            except (OSError, ValueError, RecursionError, TypeError):
                pass
            return {}

        def bounded(entries):
            if len(entries) > MAX_FILES:
                raise Expired("reference count limit")
            return entries

        inputs = contract.get("inputs", {})
        for path in inputs.values():
            read(path)
        for pin in contract.get("design", []):
            read(pin["file"])
        if "manifest" in inputs:
            path = inputs["manifest"]
            manifest = read(path, True)
            entries = manifest.get("clips")
            root_paths = manifest.get("root_paths")
            for entry in [manifest.get("mesh"), manifest.get("companion"),
                          *(bounded(entries) if isinstance(entries, list) else []),
                          *(bounded(root_paths) if isinstance(root_paths, list) else [])]:
                if isinstance(entry, dict):
                    name = entry.get("file")
                    if relative(name) and "/" not in name:
                        read((Path(path).parent / name).as_posix())
        if "wiring" in inputs:
            effects = read(inputs["wiring"], True).get("effects")
            if not isinstance(effects, dict):
                return
            for spec in bounded(effects.values()):
                if not isinstance(spec, dict):
                    continue
                path = spec.get("file")
                profile = read(path, spec.get("kind") != "sound" or
                               str(path).lower().endswith(".json"))
                textures = profile.get("textures")
                if isinstance(textures, list):
                    for entry in bounded(textures):
                        if isinstance(entry, dict):
                            read(entry.get("path"))
                bank = profile.get("events")
                if isinstance(bank, dict):
                    for entry in bounded(bank.values()):
                        if isinstance(entry, dict):
                            read(entry.get("file"))
