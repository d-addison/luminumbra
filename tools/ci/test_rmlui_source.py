#!/usr/bin/env python3
"""Exercise delivery using the complete immutable vendor input and real Git apply.

An offline author may supply a pristine archive extraction directly under TMPDIR
with LUMINUMBRA_RMLUI_TEST_SOURCE. It is temporarily moved, never copied or used
as a production source override. The caller must give each direct CLI process
exclusive ownership of this input until it returns; the CTest resource lock only
coordinates the registered CTest consumers. CTest can also provide its verified
build root for a private copy. Standalone runs without either input download
the exact pin.
"""
from __future__ import annotations

import ast
import concurrent.futures
import contextlib
import functools
import io
import hashlib
import importlib.util
import itertools
import json
import os
import re
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import threading
import textwrap
import unittest
from unittest import mock
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fault_paths import same_path
from hang_guard import HANG_GUARD_SECONDS

MODULE_PATH = Path(__file__).with_name("dependency_source.py")
WRAPPER = MODULE_PATH.with_name("rmlui_source.py")
SOURCE_INPUTS = (
    "tools/ci/rmlui_source.py", "tools/ci/dependency_source.py",
    "vendor/rmlui/rmlui-6.1-source.json", "cmake/patches/rmlui-6.1-shadow.patch",
    "vendor/basisu/basisu-v1_60-source.json", "cmake/patches/basisu-v1_60.patch",
)
LOADER = importlib.util.spec_from_file_location("dependency_source", MODULE_PATH)
assert LOADER and LOADER.loader
M = importlib.util.module_from_spec(LOADER)
LOADER.loader.exec_module(M)
ROOT = MODULE_PATH.resolve().parents[2]

# Wall-clock limits in this file only guard against hangs, so they must not
# depend on host load (#1721). Ordering uses readiness signals (events, pipes,
# marker files); the limits below cost time only when the code under test is
# broken. tools/ci/test_wallclock_waits.py refuses short literal waits.
HANG_GUARD = HANG_GUARD_SECONDS
# These two stay distinct from HANG_GUARD so fault-injection tests can tell
# which wait a mocked join or event belongs to.
LAUNCH_READY_GUARD = 75
COMMAND_RETURN_GUARD = 90
# Fixture children end themselves after this long. It bounds the leak of a
# reverted implementation and is far above any loaded-host scheduling delay.
CHILD_LIFETIME = 30
# A leaked fixture tree is gone after CHILD_LIFETIME; then the pipe drains.
DRAIN_GUARD = HANG_GUARD + CHILD_LIFETIME


def fixture_script(text):
    """Dedent a child-process fixture and fill in its self-destruct lifetime."""
    return textwrap.dedent(text).replace("FIXTURE_GUARD", str(CHILD_LIFETIME))



# A signalled process is runnable until the scheduler lets it die, so a single
# /proc read can see 'R' or 'S' on a loaded host (#1902). Poll with a bound.
# Gone from /proc means it was reaped, which is also dead.
PROCESS_DEAD_STATES = (None, "Z", "X")
# Built once at import. Tests that mock os.name to "posix" must not construct a
# Path while patched: on Windows that selects PosixPath, which cannot exist there.
PROC_ROOT = Path("/proc")
# How long the fixture descendant outlives the start of the stopped-state check.
SLOW_EXIT_DELAY = 0.5


def read_process_state(pid):
    """State letter from /proc/<pid>/stat, or None when the process is gone."""
    try:
        text = (PROC_ROOT / str(pid) / "stat").read_text(encoding="ascii")
    except (FileNotFoundError, ProcessLookupError):
        return None
    fields = text.rsplit(") ", 1)
    if len(fields) != 2 or not fields[1]:
        raise AssertionError("invalid process status")
    return fields[1][0]


def wait_for_process_death(pid, guard=HANG_GUARD, *, read_state=read_process_state,
                           sleep=time.sleep, clock=time.monotonic):
    """Poll until the process is a zombie or gone; return the last observed state.

    Returns as soon as a dead state appears. After `guard` seconds it returns the
    last live state, so the caller can fail with what it saw.
    """
    deadline = clock() + guard
    while True:
        state = read_state(pid)
        if state in PROCESS_DEAD_STATES or clock() >= deadline:
            return state
        sleep(0.005)


def specification():
    return M.Specification(ROOT / "vendor/rmlui/rmlui-6.1-source.json",
                           ROOT / "cmake/patches/rmlui-6.1-shadow.patch")


def object_file(source, kind, data):
    raw = kind.encode() + b" " + str(len(data)).encode() + b"\0" + data
    identity = hashlib.sha1(raw).hexdigest()
    path = source / ".git/objects" / identity[:2] / identity[2:]
    path.parent.mkdir(exist_ok=True)
    if not path.exists():
        path.write_bytes(zlib.compress(raw))
    return identity


def install_exact_git(source, spec):
    """Reconstitute the original Git objects from the full verified archive."""
    spec.verify_files(source, False)
    M.git(source, "init", "--template=")
    directory = {}
    for name, entry in spec.files.items():
        data = M.read_file(source / name, entry["size"])
        identity = object_file(source, "blob", data)
        if identity != entry["blob"]:
            raise AssertionError(name)
        parts = name.split("/")
        node = directory
        for component in parts[:-1]:
            node = node.setdefault(component, {})
        node[parts[-1]] = identity

    def write_tree(node):
        records = []
        for name in sorted(node, key=lambda n: (n + ("/" if isinstance(node[n], dict) else "")).encode()):
            child = node[name]
            is_directory = isinstance(child, dict)
            identity = write_tree(child) if is_directory else child
            records.append((b"40000" if is_directory else b"100644") + b" " + name.encode() + b"\0" + bytes.fromhex(identity))
        return object_file(source, "tree", b"".join(records))

    if write_tree(directory) != spec.data["tree"]:
        raise AssertionError("tree identity")
    if object_file(source, "commit", spec.data["commit"].encode()) != spec.pin.revision:
        raise AssertionError("commit identity")
    (source / ".git/HEAD").write_bytes((spec.pin.revision + "\n").encode())
    (source / ".git/shallow").write_bytes((spec.pin.revision + "\n").encode())
    M.git(source, "read-tree", spec.pin.revision)
    M.verify_git(source, spec)


def file_identity(path):
    info = os.lstat(path)
    return info.st_dev, info.st_ino


class StatFields:
    """Override selected fields without losing native named stat metadata.

    Rebuilding from the stat tuple drops Windows file attributes and reparse
    tags, as well as nanosecond timestamps on all platforms.
    """

    def __init__(self, original, **fields):
        self.original = original
        self.__dict__.update(fields)

    def __getattr__(self, field):
        return getattr(self.original, field)


@functools.lru_cache(maxsize=None)
def symlink_denial():
    """Return why real symlinks cannot be created here, or None when they can.

    Windows accounts without the symlink privilege (and without Developer Mode)
    fail with WinError 1314; some platforms lack os.symlink altogether. Probe
    once in a private directory so every real-symlink case shares one answer.
    """
    with tempfile.TemporaryDirectory(prefix="rmlui-symlink-probe-") as directory:
        try:
            os.symlink("target", os.path.join(directory, "probe"))
        except (OSError, NotImplementedError, AttributeError) as error:
            return f"symlink creation unavailable: {error}"
    return None


def require_symlinks():
    reason = symlink_denial()
    if reason is not None:
        raise unittest.SkipTest(reason)


def make_symlink(link, target, *, directory=False):
    """Create a real symlink, skipping the calling test where that is not permitted."""
    require_symlinks()
    os.symlink(target, link, target_is_directory=directory)


@contextlib.contextmanager
def reported_as_symlinks(*paths):
    """Portable stand-in for real symlinks: os.lstat reports these ordinary entries as links.

    The entries must be created as plain files or directories. Nothing here needs
    link privilege, so the refusal logic is covered on every platform.
    """
    links = {Path(path) for path in paths}
    lstat = os.lstat
    rmtree = shutil.rmtree
    def inspect(candidate, *args, **kwargs):
        info = lstat(candidate, *args, **kwargs)
        if Path(candidate) in links:
            return StatFields(info, st_mode=stat.S_IFLNK | 0o777, st_nlink=1)
        return info
    def remove_tree(candidate, *args, **kwargs):
        # Windows' rmtree reads the patched lstat and refuses a reported link; do so on every platform.
        if Path(candidate) in links:
            raise OSError("Cannot call rmtree on a symbolic link")
        return rmtree(candidate, *args, **kwargs)
    with mock.patch.object(os, "lstat", side_effect=inspect), \
            mock.patch.object(shutil, "rmtree", side_effect=remove_tree):
        yield


def ungated_symlink_calls(source):
    """Line numbers of symlink creation that bypasses the capability gate.

    Real creation must go through make_symlink (or the one-time probe). Calls
    that are replaced by mock.patch.object(..., "symlink") are not real.
    """
    names = {"symlink", "symlink_to"}
    allowed = {"make_symlink", "symlink_denial"}
    def patches_symlink(item):
        call = item.context_expr
        return (isinstance(call, ast.Call) and isinstance(call.func, ast.Attribute) and call.func.attr == "object"
                and any(isinstance(a, ast.Constant) and a.value in names for a in call.args))
    found = []
    def visit(node, gated):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name in allowed:
            gated = True
        if isinstance(node, (ast.With, ast.AsyncWith)) and any(patches_symlink(i) for i in node.items):
            gated = True
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in names and not gated):
            found.append(node.lineno)
        for child in ast.iter_child_nodes(node):
            visit(child, gated)
    visit(ast.parse(source), False)
    return sorted(found)


def clear_fixture_readonly(path, expected):
    """Clear only the readonly attribute through an exclusively opened own file."""
    import ctypes
    from ctypes import wintypes
    import msvcrt
    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                               ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    api.CreateFileW.restype = wintypes.HANDLE
    api.CloseHandle.argtypes = [wintypes.HANDLE]
    api.CloseHandle.restype = wintypes.BOOL
    class BasicInfo(ctypes.Structure):
        _fields_ = [(name, ctypes.c_longlong) for name in
                    ("CreationTime", "LastAccessTime", "LastWriteTime", "ChangeTime")]
        _fields_ += [("FileAttributes", wintypes.DWORD)]
    for name in ("GetFileInformationByHandleEx", "SetFileInformationByHandle"):
        method = getattr(api, name)
        method.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
        method.restype = wintypes.BOOL
    # Share mode zero refuses live users/writers before any attribute mutation.
    handle = api.CreateFileW(str(path), 0x80 | 0x100, 0, None, 3, 0x00200000, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY)
    except BaseException:
        api.CloseHandle(handle)
        raise
    try:
        info = os.fstat(fd)
        if (info.st_dev, info.st_ino) != expected or not M.ordinary(info) or info.st_nlink != 1:
            raise AssertionError("fixture file custody changed")
        basic = BasicInfo()
        if not api.GetFileInformationByHandleEx(handle, 0, ctypes.byref(basic), ctypes.sizeof(basic)):
            raise ctypes.WinError(ctypes.get_last_error())
        if not basic.FileAttributes & stat.FILE_ATTRIBUTE_READONLY:
            raise AssertionError("cleanup failure was not a readonly file")
        basic.FileAttributes &= ~stat.FILE_ATTRIBUTE_READONLY
        if not api.SetFileInformationByHandle(handle, 0, ctypes.byref(basic), ctypes.sizeof(basic)):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        os.close(fd)


def remove_source_fixture(directory, expected_directory, sources):
    """Remove a verified fresh test allocation; foreign or busy files fail closed."""
    if file_identity(directory) != expected_directory or directory != M.canonical(directory):
        raise AssertionError("fixture directory custody changed")
    identities = {directory / name: (info.st_dev, info.st_ino)
                  for name, info in M.inventory(directory).items()}
    def retry(function, filename, error_info):
        error = error_info[1]
        path = Path(filename)
        # Recursive removal can observe an entry after it has disappeared.
        # No mutation remains to authorize, but an occupied name still refuses.
        if (isinstance(error, FileNotFoundError)
                and (path == directory or path.is_relative_to(directory))):
            try:
                file_identity(path)
            except FileNotFoundError:
                try:
                    current_directory = file_identity(directory)
                except FileNotFoundError:
                    return
                if current_directory != expected_directory:
                    raise AssertionError("fixture directory custody changed")
                return
        if (function is not os.unlink or not isinstance(error, PermissionError)
                or getattr(error, "winerror", None) != 5
                or file_identity(directory) != expected_directory or path not in identities):
            raise error
        # Git marks pack/loose object files readonly. Only those exact owned files
        # qualify; reparse points, links, ordinary access errors and locks do not.
        eligible = any(path.is_relative_to(source / ".git") and
                       re.fullmatch(r"objects/(?:pack/pack-[0-9a-f]{40}\.(?:pack|idx|rev)|[0-9a-f]{2}/[0-9a-f]{38})",
                                    path.relative_to(source / ".git").as_posix())
                       for source in sources)
        info = os.lstat(path)
        if (not eligible or not M.ordinary(info) or info.st_nlink != 1
                or not getattr(info, "st_file_attributes", 0) & 1
                or file_identity(path) != identities[path]):
            raise error
        clear_fixture_readonly(path, identities[path])
        if file_identity(directory) != expected_directory or file_identity(path) != identities[path]:
            raise AssertionError("fixture custody changed before unlink")
        function(path)
    shutil.rmtree(directory, onerror=retry)


def remove_teardown_fixture(directory, expected_directory, sources, *, retries=8, delay=0.1):
    """Retry transient Windows sharing violations (WinError 32) during fixture teardown."""
    for attempt in range(retries + 1):
        try:
            remove_source_fixture(directory, expected_directory, sources)
            return
        except PermissionError as exc:
            if getattr(exc, "winerror", None) != 32 or attempt == retries:
                raise
            time.sleep(delay * (attempt + 1))


class BorrowedSource:
    """Return only the enrolled tree; failed recovery forbids ancestor cleanup."""

    def __init__(self, original, spec):
        self.original = M.canonical(original)
        self.spec = spec
        spec.verify_files(self.original, False)
        self.identity = file_identity(self.original)
        self.had_git = (self.original / ".git").exists()
        if self.had_git:
            M.verify_git(self.original, spec)
        self.seal = self.snapshot(self.original)
        self.created_git = None
        self.created_git_seal = None

    @staticmethod
    def snapshot(path):
        # Both passes cap entries; inventory also bounds total bytes before hashing.
        files = M.inventory(path)
        result = {name: (info.st_size, stat.S_IMODE(info.st_mode),
                         M.digest(M.read_file(path / name, info.st_size)))
                  for name, info in files.items()}
        result["./"] = (0, stat.S_IMODE(os.lstat(path).st_mode), "")
        pending, seen, count = [path], set(), 0
        while pending:
            with os.scandir(pending.pop()) as entries:
                for entry in entries:
                    count += 1
                    M.require(count <= M.STORAGE_ENTRIES, "fixture directory entry bound exceeded")
                    name = Path(entry.path).relative_to(path).as_posix()
                    info = os.lstat(entry.path)
                    if M.ordinary(info, True):
                        result[name + "/"] = (0, stat.S_IMODE(info.st_mode), "")
                        pending.append(Path(entry.path))
                    else:
                        M.require(name in files and M.ordinary(info) and info.st_nlink == 1,
                                  "fixture inventory changed during sealing")
                        seen.add(name)
        M.require(seen == set(files), "fixture inventory changed during sealing")
        return result

    def prepare_git(self, current):
        if not self.had_git:
            admin = current / ".git"
            admin.mkdir()
            self.created_git = file_identity(admin)
            install_exact_git(current, self.spec)
            self.created_git_seal = self.snapshot(admin)

    def restore(self, *locations):
        original_error = sys.exc_info()[1]
        try:
            candidates = set((self.original, *locations))
            present = [path for path in candidates if os.path.lexists(path)]
            if len(present) != 1 or file_identity(present[0]) != self.identity:
                raise AssertionError("borrowed tree missing, replaced or destination occupied")
            current = present[0]
            if current != M.canonical(current):
                raise AssertionError("borrowed tree path changed")
            if self.had_git or self.created_git is not None:
                if not self.had_git and self.created_git_seal is None:
                    raise AssertionError("incomplete created Git administration; preserve for recovery")
                M.verify_git(current, self.spec)
                try:
                    self.spec.verify_files(current, False)
                except M.Refusal:
                    # A mixed or partial tree is never treated as a patched tree.
                    self.spec.verify_files(current, True)
                    M.git(current, "apply", "--reverse", "--unidiff-zero", "-p1", "--check",
                          "--", str(self.spec.patch))
                    M.git(current, "apply", "--reverse", "--unidiff-zero", "-p1",
                          "--", str(self.spec.patch))
                self.spec.verify_files(current, False)
                # The complete trusted seal below checks every Git byte after
                # reversal, including created administration before its removal.
                if not self.had_git:
                    admin = current / ".git"
                    if (file_identity(admin) != self.created_git
                            or self.snapshot(admin) != self.created_git_seal):
                        raise AssertionError("created Git administration custody changed")
                    remove_source_fixture(admin, self.created_git, (current,))
                    self.created_git = None
                    self.created_git_seal = None
            self.spec.verify_files(current, False)
            if self.snapshot(current) != self.seal:
                raise AssertionError("borrowed source bytes, modes or Git metadata changed")
            if file_identity(current) != self.identity:
                raise AssertionError("borrowed tree custody changed before return")
            if current != self.original:
                if os.path.lexists(self.original):
                    raise AssertionError("borrowed return destination occupied")
                os.rename(current, self.original)
            if (file_identity(self.original) != self.identity
                    or self.snapshot(self.original) != self.seal):
                raise AssertionError("borrowed source return verification failed")
        except BaseException as error:
            raise AssertionError(
                f"borrowed source recovery failed; preserve {self.original} and {locations}; "
                f"original failure: {original_error!r}; restoration failure: {error!r}") from error


class SourceFiles(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.spec = specification()
        cls.directory = Path(tempfile.mkdtemp(prefix="rmlui-contract-")).resolve(strict=True)
        cls.directory_identity = file_identity(cls.directory)
        cls.workspace = M.Workspace(cls.directory / "build", cls.spec)
        cls.offline = os.environ.get("LUMINUMBRA_RMLUI_TEST_SOURCE")
        cls.borrowed = None
        try:
            cls.workspace.initialize()
            if cls.offline:
                cls.input = M.canonical(cls.offline)
                if cls.input.parent != M.canonical(os.environ["TMPDIR"]):
                    raise AssertionError("offline input must belong directly to the private temporary root")
                cls.borrowed = BorrowedSource(cls.input, cls.spec)
                cls.workspace.stage.parent.mkdir()
                os.rename(cls.input, cls.workspace.stage)
                cls.borrowed.prepare_git(cls.workspace.stage)
            else:
                if build_root := os.environ.get("LUMINUMBRA_RMLUI_TEST_BUILD_ROOT"):
                    # Never patch or move the build input. A bad receipt or pin is
                    # a hard failure, even when the upstream network is available.
                    configured = M.Workspace(Path(build_root).absolute(), cls.spec)
                    configured.verify()
                    shutil.copytree(configured.source, cls.workspace.stage)
                else:
                    cls.workspace.download()
                    cls.workspace.receipt.unlink()
                    os.rename(cls.workspace.source, cls.workspace.stage)
                M.git(cls.workspace.stage, "apply", "--reverse", "--unidiff-zero", "-p1", "--", str(cls.spec.patch))
            M.verify_git(cls.workspace.stage, cls.spec)
            cls.spec.verify_files(cls.workspace.stage, False)
        except BaseException:
            if cls.borrowed is not None:
                cls.borrowed.restore(cls.workspace.stage, cls.workspace.source)
            # Without an enrolled offline input this fresh directory is owned.
            # A failed restoration raises above and preserves its ancestor.
            remove_source_fixture(cls.directory, cls.directory_identity,
                                  (cls.workspace.stage, cls.workspace.source))
            raise

    @classmethod
    def tearDownClass(cls):
        if cls.borrowed is not None:
            cls.borrowed.restore(cls.workspace.stage, cls.workspace.source)
        else:
            current = cls.workspace.stage if cls.workspace.stage.exists() else cls.workspace.source
            M.verify_git(current, cls.spec)
            cls.spec.verify_files(current, False)
        remove_teardown_fixture(cls.directory, cls.directory_identity,
                                (cls.workspace.stage, cls.workspace.source))

    def test_full_pin_publication_and_readonly_repeat(self):
        w = self.workspace
        owner = w.owner()
        before = {n: M.digest(M.read_file(w.stage / n, e["size"])) for n, e in self.spec.files.items()}
        M.write_exclusive(w.admission, b"test admission\n")
        self.assertFalse(w.receipt.exists())
        borrowed = BorrowedSource(w.stage, self.spec)
        try:
            w.publish(owner)
            self.assertFalse(w.stage.exists())
            self.assertTrue(w.receipt.exists())
            w.verify()
            paths = [w.owner_path, w.receipt, *[w.source / p for p in M.inventory(w.source)]]
            seal = {str(p): (M.digest(p.read_bytes()), os.lstat(p).st_mtime_ns) for p in paths}
            with mock.patch.object(M, "write_exclusive", side_effect=AssertionError("repeat wrote")):
                w.verify()
                w.preflight(True)
                w.download()
            self.assertEqual(seal, {str(p): (M.digest(p.read_bytes()), os.lstat(p).st_mtime_ns) for p in paths})
            changed = [n for n, e in self.spec.files.items() if e["pristine_sha256"] != e["patched_sha256"]]
            self.assertEqual(len(changed), 33)
            self.assertEqual(len(before), 1118)
            for n, e in self.spec.files.items():
                self.assertEqual(M.digest((w.source / n).read_bytes()), e["patched_sha256"])
                if n not in changed:
                    self.assertEqual(before[n], e["patched_sha256"])
            for field in ("owner_sha256", "source", "delivery", "index_sha256"):
                raw = w.receipt.read_bytes()
                value = json.loads(raw)
                value[field] = "mismatch"
                w.receipt.write_bytes(M.encoded(value))
                with self.assertRaises((ValueError, TypeError)):
                    w.verify()
                self.assertEqual(w.receipt.read_bytes(), M.encoded(value))
                w.receipt.write_bytes(raw)
        finally:
            borrowed.restore(w.source)
            if w.receipt.exists():
                w.receipt.unlink()

    def test_every_changed_file_preserves_operations_defaults_and_enum_declarations(self):
        source = self.workspace.stage
        changed = [n for n, e in self.spec.files.items() if e["pristine_sha256"] != e["patched_sha256"]]
        pristine = {n: (source / n).read_bytes() for n in changed}
        M.git(source, "apply", "--unidiff-zero", "-p1", "--", str(self.spec.patch))
        try:
            block = "".join("\tusing " + n + " = LengthPercentageAuto;\n" for n in ("Top", "Right", "Bottom", "Left"))
            for name, before in pristine.items():
                after = (source / name).read_text(encoding="utf-8", errors="strict")
                restored = re.sub(r"\binitial_(\w+)\b", r"\1", after)
                original = before.decode("utf-8", errors="strict")
                if name.endswith("/StyleTypes.h"):
                    self.assertEqual(after.count(block), 1)
                    self.assertGreater(after.index(block), after.index("enum class OriginY"))
                    self.assertEqual(re.findall(r"enum class[^;]+;", original), re.findall(r"enum class[^;]+;", after))
                    restored = restored.replace(block, "")
                    original = original.replace(block, "")
                self.assertEqual(restored, original, name)
        finally:
            M.git(source, "apply", "--reverse", "--unidiff-zero", "-p1", "--", str(self.spec.patch))

    def test_operation_assertions_use_strict_utf8_with_a_cp1252_default(self):
        read = Path.read_text
        def cp1252(path, *args, **kwargs):
            kwargs.setdefault("encoding", "cp1252")
            kwargs.setdefault("errors", "strict")
            return read(path, *args, **kwargs)
        with mock.patch.object(Path, "read_text", cp1252):
            self.test_every_changed_file_preserves_operations_defaults_and_enum_declarations()

    def assert_interrupted_publication(self, boundary):
        w = self.workspace
        real_git, real_rename, real_write = M.git, M.os.rename, M.write_exclusive
        real_unlink = Path.unlink
        M.write_exclusive(w.admission, b"controlled admission\n")
        owner = w.owner()
        borrowed = BorrowedSource(w.stage, self.spec)
        def command(source, *args, **kwargs):
            if args[0] == "apply" and ((boundary == "check" and "--check" in args)
                                       or (boundary == "apply" and "--check" not in args)):
                raise KeyboardInterrupt(boundary)
            return real_git(source, *args, **kwargs)
        calls = 0
        real_verify = self.spec.verify_files
        def verify(source, patched):
            nonlocal calls
            calls += 1
            if boundary == "postverify" and patched:
                raise KeyboardInterrupt(boundary)
            real_verify(source, patched)
        def rename(source, destination):
            self.assertFalse(w.receipt.exists())
            if boundary == "rename":
                raise KeyboardInterrupt(boundary)
            real_rename(source, destination)
        def write(path, data):
            self.assertFalse(w.stage.exists())
            self.assertTrue(w.source.exists())
            if boundary == "receipt":
                real_write(path, b"{partial")
                raise KeyboardInterrupt(boundary)
            real_write(path, data)
        def unlink(path, *args, **kwargs):
            if boundary == "admission" and same_path(path, w.admission):
                raise KeyboardInterrupt(boundary)
            return real_unlink(path, *args, **kwargs)
        try:
            with mock.patch.object(M, "git", side_effect=command), mock.patch.object(M.os, "rename", side_effect=rename), mock.patch.object(M, "write_exclusive", side_effect=write), mock.patch.object(self.spec, "verify_files", side_effect=verify), mock.patch.object(Path, "unlink", autospec=True, side_effect=unlink):
                with self.assertRaises(KeyboardInterrupt):
                    w.publish(owner)
            with self.assertRaises((ValueError, OSError)):
                w.preflight(False)
            self.assertTrue(w.admission.exists())
        finally:
            borrowed.restore(w.source)
            if w.receipt.exists():
                w.receipt.unlink()
            w.admission.unlink()
        self.spec.verify_files(w.stage, False)

    def test_interruption_at_check_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("check")

    def test_interruption_at_apply_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("apply")

    def test_interruption_at_postverify_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("postverify")

    def test_interruption_at_rename_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("rename")

    def test_interruption_at_receipt_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("receipt")

    def test_interruption_at_admission_never_marks_incomplete_ready(self):
        self.assert_interrupted_publication("admission")

    def test_files_mixed_missing_extra_and_partial_refuse_untouched(self):
        source = self.workspace.stage
        self.spec.verify_files(source, False)
        for name in ("Include/RmlUi/Core/StyleTypes.h", "Source/Core/Geometry.cpp", "LICENSE.txt"):
            if name not in self.spec.files:
                name = next(iter(self.spec.files))
            path = source / name
            original = path.read_bytes()
            original_mode = stat.S_IMODE(os.lstat(path).st_mode)
            for replacement in (b"", original[:-1], original + b"\n"):
                path.write_bytes(replacement)
                with self.assertRaises(M.Refusal):
                    self.spec.verify_files(source, False)
                self.assertEqual(path.read_bytes(), replacement)
            path.unlink()
            with self.assertRaises(M.Refusal):
                self.spec.verify_files(source, False)
            self.assertFalse(path.exists())
            path.write_bytes(original)
            path.chmod(original_mode)
        for directory in (False, True):
            extra = source / "untracked-input"
            extra.mkdir() if directory else extra.write_bytes(b"foreign")
            with self.assertRaises(M.Refusal):
                self.spec.verify_files(source, False)
            self.assertTrue(extra.exists())
            extra.rmdir() if directory else extra.unlink()
        M.git(source, "apply", "--unidiff-zero", "-p1", "--", str(self.spec.patch))
        try:
            name = "Include/RmlUi/Core/StyleTypes.h"
            patched = (source / name).read_bytes()
            (source / name).write_bytes(b"mixed")
            with self.assertRaises(M.Refusal):
                self.spec.verify_files(source, True)
            (source / name).write_bytes(patched)
        finally:
            M.git(source, "apply", "--reverse", "--unidiff-zero", "-p1", "--", str(self.spec.patch))

    def test_git_pin_index_modes_flags_alternates_and_config_refusals(self):
        source = self.workspace.stage
        admin = source / ".git"
        for name, replacement in (("HEAD", b"0" * 40 + b"\n"), ("index", b"partial-index"),
                                  ("config", b"[include]\npath = outside\n")):
            path = admin / name
            original = path.read_bytes()
            try:
                path.write_bytes(replacement)
                with self.assertRaises((M.Refusal, ValueError)):
                    M.verify_git(source, self.spec)
                self.assertEqual(path.read_bytes(), replacement)
            finally:
                path.write_bytes(original)
        for name in ("commondir", "objects/info/alternates", "objects/info/http-alternates", "info/grafts"):
            path = admin / name
            # These fixed probes need at most two administrative parent levels.
            missing = [parent for parent in path.parents
                       if parent != admin and parent.is_relative_to(admin)
                       and not os.path.lexists(parent)]
            created, probe_identity = [], None
            try:
                for parent in reversed(missing):
                    parent.mkdir()
                    created.append((parent, file_identity(parent)))
                with path.open("xb") as stream:
                    info = os.fstat(stream.fileno())
                    probe_identity = info.st_dev, info.st_ino
                    stream.write(b"foreign\n")
                with self.assertRaises(M.Refusal):
                    M.verify_git(source, self.spec)
                self.assertEqual(path.read_bytes(), b"foreign\n")
            finally:
                if probe_identity is not None:
                    M.require(file_identity(path) == probe_identity, "Git fixture probe custody changed")
                    path.unlink()
                for parent, identity in reversed(created):
                    M.require(file_identity(parent) == identity, "Git fixture parent custody changed")
                    parent.rmdir()
        original = (admin / "index").read_bytes()
        name = next(iter(self.spec.files))
        for args in (("--assume-unchanged",), ("--skip-worktree",), ("--chmod=+x",)):
            try:
                M.git(source, "update-index", *args, "--", name)
                with self.assertRaises(M.Refusal):
                    M.verify_git(source, self.spec)
            finally:
                (admin / "index").write_bytes(original)
        M.verify_git(source, self.spec)

    def test_nonordinary_files_and_links(self):
        source = self.workspace.stage
        name = next(iter(self.spec.files))
        path = source / name
        original = path.read_bytes()
        original_info = os.lstat(path)
        original_mode = stat.S_IMODE(original_info.st_mode)
        path.unlink()
        try:
            with mock.patch.object(M.os, "lstat", return_value=StatFields(original_info, st_mode=stat.S_IFLNK)):
                with self.assertRaises(M.Refusal):
                    M.read_file(path, len(original))
            if os.name == "posix":
                os.mkfifo(path)
                with self.assertRaises(M.Refusal):
                    self.spec.verify_files(source, False)
                path.unlink()
            target = source / "link-target"
            target.write_bytes(original)
            os.link(target, path)
            with self.assertRaises(M.Refusal):
                M.read_file(path, len(original))
            path.unlink()
            target.unlink()
            with mock.patch.object(M.os, "symlink", side_effect=PermissionError("creation denied")):
                with self.assertRaises(PermissionError):
                    M.os.symlink("outside", path)
                self.assertFalse(path.exists())
        finally:
            if os.path.lexists(path):
                path.unlink()
            path.write_bytes(original)
            path.chmod(original_mode)

    def test_mode_and_unreadable_refuse(self):
        path = self.workspace.stage / next(iter(self.spec.files))
        if os.name == "posix":
            original = path.stat().st_mode
            try:
                path.chmod(original | stat.S_IXUSR)
                with self.assertRaises(M.Refusal):
                    self.spec.verify_files(self.workspace.stage, False)
            finally:
                path.chmod(original)
        with mock.patch.object(M.os, "open", side_effect=PermissionError("unreadable")):
            with self.assertRaises(PermissionError):
                M.read_file(path, 1024)


class BorrowedFixtureRecovery(unittest.TestCase):
    setUpClass = classmethod(SourceFiles.setUpClass.__func__)
    tearDownClass = classmethod(SourceFiles.tearDownClass.__func__)

    def test_setup_final_verification_failure_returns_the_complete_input(self):
        original = self.workspace.stage
        identity, seal = file_identity(original), BorrowedSource.snapshot(original)
        for boundary in ("git", "files"):
            with self.subTest(boundary=boundary):
                class Fixture:
                    pass
                real_git, real_files = M.verify_git, M.Specification.verify_files
                failed = False
                def verify_git(path, spec):
                    nonlocal failed
                    real_git(path, spec)
                    if boundary == "git" and path != original and not failed:
                        failed = True
                        raise RuntimeError("injected setup verification")
                def verify_files(spec, path, patched):
                    nonlocal failed
                    real_files(spec, path, patched)
                    if boundary == "files" and path != original and not failed:
                        failed = True
                        raise RuntimeError("injected setup verification")
                with mock.patch.dict(os.environ, LUMINUMBRA_RMLUI_TEST_SOURCE=str(original),
                                     TMPDIR=str(original.parent)), \
                        mock.patch.object(M, "verify_git", side_effect=verify_git), \
                        mock.patch.object(M.Specification, "verify_files", verify_files):
                    with self.assertRaisesRegex(RuntimeError, "injected setup verification"):
                        SourceFiles.setUpClass.__func__(Fixture)
                self.assertTrue(failed)
                self.assertFalse(Fixture.directory.exists())
                self.assertEqual(file_identity(original), identity)
                self.assertEqual(BorrowedSource.snapshot(original), seal)

    def test_teardown_refusal_preserves_ancestor_and_can_retry_both_locations(self):
        self.exercise_teardown_refusal((True,))

    def test_teardown_refusal_preserves_ancestor_and_can_retry_both_locations_unpublished(self):
        self.exercise_teardown_refusal((False,))

    def exercise_teardown_refusal(self, states):
        original = self.workspace.stage
        for published in states:
            with self.subTest(published=published):
                class Fixture:
                    pass
                with mock.patch.dict(os.environ, LUMINUMBRA_RMLUI_TEST_SOURCE=str(original),
                                     TMPDIR=str(original.parent)):
                    SourceFiles.setUpClass.__func__(Fixture)
                try:
                    if published:
                        M.write_exclusive(Fixture.workspace.admission, b"test admission\n")
                        Fixture.workspace.publish(Fixture.workspace.owner())
                    current = Fixture.workspace.source if published else Fixture.workspace.stage
                    with mock.patch.object(M, "verify_git", side_effect=OSError("injected teardown refusal")):
                        with self.assertRaisesRegex(AssertionError, "restoration failure:.*teardown refusal"):
                            SourceFiles.tearDownClass.__func__(Fixture)
                    self.assertTrue(Fixture.directory.exists())
                    self.assertEqual(file_identity(current), Fixture.borrowed.identity)
                    self.assertFalse(original.exists())
                finally:
                    SourceFiles.tearDownClass.__func__(Fixture)
                self.assertTrue(original.exists())
                self.assertFalse(Fixture.directory.exists())

    def test_borrowed_recovery_refuses_unknown_partial_and_changed_metadata(self):
        original = self.workspace.stage
        borrowed = BorrowedSource(original, self.spec)
        root = Path(tempfile.mkdtemp(prefix="borrowed refusal ")).resolve(strict=True)
        root_identity = file_identity(root)
        try:
            current, hidden = root / "current", root / "hidden"
            os.rename(original, current)
            try:
                # Missing custody and an occupied original destination cannot
                # select or adopt a different tree, including empty input sets.
                os.rename(current, hidden)
                with self.assertRaisesRegex(AssertionError, "missing, replaced or destination occupied"):
                    borrowed.restore(current)
                current.mkdir()
                with self.assertRaisesRegex(AssertionError, "missing, replaced or destination occupied"):
                    borrowed.restore(current)
                current.rmdir()
                os.rename(hidden, current)
                original.mkdir()
                with self.assertRaisesRegex(AssertionError, "destination occupied"):
                    borrowed.restore(current)
                original.rmdir()
                name = next(iter(self.spec.files))
                for path in (current / name, current / ".git/HEAD"):
                    raw = path.read_bytes()
                    path.write_bytes(b"partial")
                    try:
                        with self.assertRaisesRegex(AssertionError, "borrowed source recovery failed"):
                            borrowed.restore(current)
                        self.assertEqual(file_identity(current), borrowed.identity)
                        self.assertEqual(path.read_bytes(), b"partial")
                    finally:
                        path.write_bytes(raw)
                extra = current / ".git/unexpected-empty"
                extra.mkdir()
                try:
                    with self.assertRaisesRegex(AssertionError, "bytes, modes or Git metadata changed"):
                        borrowed.restore(current)
                    self.assertTrue(extra.is_dir())
                    self.assertEqual(file_identity(current), borrowed.identity)
                finally:
                    extra.rmdir()
                with mock.patch.object(M, "read_file", side_effect=PermissionError("injected unreadable input")):
                    with self.assertRaisesRegex(AssertionError, "unreadable input"):
                        borrowed.restore(current)
                with mock.patch.object(os, "rename", side_effect=OSError("injected return failure")):
                    with self.assertRaisesRegex(AssertionError, "return failure"):
                        borrowed.restore(current)
                self.assertEqual(file_identity(current), borrowed.identity)
            finally:
                borrowed.restore(current)
        finally:
            # A restoration exception bypasses recursive allocation cleanup.
            borrowed.restore(root / "current", root / "hidden")
            remove_source_fixture(root, root_identity, ())

        if os.name == "posix":
            # Two fixed unpatched files isolate both unlink/recreate consumers
            # from Git's permission normalization when applying changed files.
            names = (next(iter(self.spec.files)), "LICENSE.txt")
            self.assertTrue(all(self.spec.files[name]["pristine_sha256"]
                                == self.spec.files[name]["patched_sha256"] for name in names))
            paths = [original / name for name in names]
            modes = {path: stat.S_IMODE(os.lstat(path).st_mode) for path in paths}
            try:
                for path, mode in modes.items():
                    variant = mode ^ stat.S_IRGRP
                    self.assertNotEqual(variant, mode)
                    path.chmod(variant)
                SourceFiles.test_nonordinary_files_and_links(self)
                SourceFiles.test_files_mixed_missing_extra_and_partial_refuse_untouched(self)
                for path, mode in modes.items():
                    variant = mode ^ stat.S_IRGRP
                    self.assertEqual(stat.S_IMODE(os.lstat(path).st_mode), variant)
            finally:
                for path, mode in modes.items():
                    path.chmod(mode)

    def test_borrowed_archive_without_git_returns_its_original_metadata(self):
        self.exercise_borrowed_archive(("prepared",))

    def test_borrowed_archive_without_git_returns_its_original_metadata_unprepared(self):
        self.exercise_borrowed_archive(("unprepared",))

    def test_borrowed_archive_without_git_returns_its_original_metadata_partial(self):
        self.exercise_borrowed_archive(("partial",))

    def exercise_borrowed_archive(self, states):
        original = self.workspace.stage
        root = Path(tempfile.mkdtemp(prefix="borrowed Git recovery ")).resolve(strict=True)
        root_identity = file_identity(root)
        try:
            saved_git = root / "original-git"
            os.rename(original / ".git", saved_git)
            try:
                for state in states:
                    with self.subTest(state=state):
                        borrowed = BorrowedSource(original, self.spec)
                        current = root / "current"
                        os.rename(original, current)
                        try:
                            if state == "partial":
                                partial_identity = None
                                def install_failure(path, spec):
                                    nonlocal partial_identity
                                    head = path / ".git/HEAD"
                                    head.write_bytes(b"partial")
                                    partial_identity = file_identity(head)
                                    raise OSError("injected Git installation failure")
                                with mock.patch(__name__ + ".install_exact_git", side_effect=install_failure):
                                    with self.assertRaisesRegex(OSError, "installation failure"):
                                        borrowed.prepare_git(current)
                                with self.assertRaisesRegex(AssertionError, "restoration failure"):
                                    borrowed.restore(current)
                                self.assertTrue(current.exists())
                                head = current / ".git/HEAD"
                                self.assertEqual(head.read_bytes(), b"partial")
                                self.assertEqual(file_identity(head), partial_identity)
                                # Explicitly repair only this injection's own file
                                # and empty directory; the helper never adopts it.
                                head.unlink()
                                self.assertEqual(file_identity(current / ".git"), borrowed.created_git)
                                (current / ".git").rmdir()
                                borrowed.created_git = None
                            elif state == "prepared":
                                borrowed.prepare_git(current)
                                extra = current / ".git/unexpected-empty"
                                extra.mkdir()
                                try:
                                    with self.assertRaisesRegex(AssertionError, "administration custody changed"):
                                        borrowed.restore(current)
                                    self.assertTrue(extra.exists())
                                finally:
                                    extra.rmdir()
                                M.git(current, "apply", "--unidiff-zero", "-p1", "--", str(self.spec.patch))
                                with mock.patch(__name__ + ".remove_source_fixture",
                                                side_effect=PermissionError("injected Git cleanup refusal")):
                                    with self.assertRaisesRegex(AssertionError, "Git cleanup refusal"):
                                        borrowed.restore(current)
                                self.assertTrue((current / ".git").exists())
                                with mock.patch.object(os, "rename", side_effect=OSError("injected return failure")):
                                    with self.assertRaisesRegex(AssertionError, "return failure"):
                                        borrowed.restore(current)
                                self.assertTrue(current.exists())
                                self.assertFalse((current / ".git").exists())
                        finally:
                            borrowed.restore(current)
                        self.assertFalse((original / ".git").exists())
                        self.assertEqual(BorrowedSource.snapshot(original), borrowed.seal)
            finally:
                os.rename(saved_git, original / ".git")
        finally:
            # Keep the saved original Git directory if any recovery step failed.
            M.verify_git(original, self.spec)
            self.spec.verify_files(original, False)
            remove_source_fixture(root, root_identity, ())


class DeliveryRefusals(unittest.TestCase):
    @contextlib.contextmanager
    def windows_job_api(self, *, existing=False, failure=False, limit_failure=False):
        import ctypes
        api = mock.Mock()
        error = [183]
        events = []
        def set_error(value):
            events.append(("clear", value))
            previous, error[0] = error[0], value
            return previous
        def get_error():
            events.append(("capture", error[0]))
            return error[0]
        def create(attributes, name):
            self.assertIsNone(attributes)
            self.assertEqual(name, "private-fixture-job")
            events.append(("create", error[0]))
            if existing or failure:
                error[0] = 5 if failure else 183
            return None if failure else 71
        def open_job(rights, inherit, name):
            self.assertEqual((rights, inherit, name), (9, False, "private-fixture-job"))
            events.append(("open", error[0]))
            error[0] = 87 if failure else 183
            return None if failure else 71
        def limits(*args):
            events.append(("limits", args[0]))
            error[0] = 8 if limit_failure else 183
            return not limit_failure
        def close(handle):
            events.append(("close", handle))
            error[0] = 6
            return True
        api.CreateJobObjectW.side_effect = create
        api.OpenJobObjectW.side_effect = open_job
        api.SetInformationJobObject.side_effect = limits
        api.CloseHandle.side_effect = close
        api.GetCurrentProcess.return_value = 72
        with contextlib.ExitStack() as stack:
            for name, value in (("WinDLL", mock.Mock(return_value=api)),
                                ("set_last_error", set_error), ("get_last_error", get_error),
                                ("WinError", lambda code: OSError(code, "fixture Windows error"))):
                stack.enter_context(mock.patch.object(ctypes, name, value, create=True))
            yield api, events

    def test_windows_job_stale_creation_error_is_cleared_before_the_call(self):
        with self.windows_job_api() as (api, events):
            job = M.WindowsJob("private-fixture-job")
            self.assertEqual(events[:3], [("clear", 0), ("create", 0), ("capture", 0)])
            api.SetInformationJobObject.assert_called_once()
            job.close()
            api.CloseHandle.assert_called_once_with(71)
            self.assertIsNone(job.handle)

    def test_windows_job_real_name_collision_refuses_and_closes(self):
        with self.windows_job_api(existing=True) as (api, events):
            with self.assertRaisesRegex(M.Refusal, "private process job already exists"):
                M.WindowsJob("private-fixture-job")
            self.assertEqual(events[:3], [("clear", 0), ("create", 0), ("capture", 183)])
            api.SetInformationJobObject.assert_not_called()
            api.AssignProcessToJobObject.assert_not_called()
            api.CloseHandle.assert_called_once_with(71)

    def test_windows_job_null_handles_preserve_create_and_open_errors(self):
        for existing, code in ((False, 5), (True, 87)):
            with self.subTest(existing=existing), self.windows_job_api(failure=True) as (api, events):
                with self.assertRaises(OSError) as result:
                    M.WindowsJob("private-fixture-job", existing=existing)
                self.assertEqual(result.exception.errno, code)
                self.assertEqual(events[-1], ("capture", code))
                api.CloseHandle.assert_not_called()
                api.SetInformationJobObject.assert_not_called()

    def test_windows_job_open_enrollment_does_not_reinitialize_the_job(self):
        with self.windows_job_api() as (api, events):
            job = M.WindowsJob("private-fixture-job", existing=True)
            job.enroll_bootstrap()
            self.assertEqual(events[:2], [("open", 183), ("capture", 183)])
            api.AssignProcessToJobObject.assert_called_once_with(71, 72)
            api.CreateJobObjectW.assert_not_called()
            api.SetInformationJobObject.assert_not_called()
            job.close()
            api.CloseHandle.assert_called_once_with(71)

    def test_windows_job_limit_failure_keeps_the_error_and_closes(self):
        with self.windows_job_api(limit_failure=True) as (api, events):
            with self.assertRaises(OSError) as result:
                M.WindowsJob("private-fixture-job")
            self.assertEqual(result.exception.errno, 8)
            self.assertIn(("capture", 8), events)
            api.CloseHandle.assert_called_once_with(71)

    @contextlib.contextmanager
    def small_git_source(self):
        # Two tiny files, one blob, two trees and one commit; no fetch or hooks.
        with tempfile.TemporaryDirectory(prefix="rmlui-tree-") as directory:
            source = Path(directory).resolve(strict=True)
            (source / ".git/objects").mkdir(parents=True)
            (source / ".git/refs").mkdir()
            (source / ".git/config").write_text(
                "[core]\nrepositoryformatversion=0\nbare=false\nfilemode=true\n", encoding="ascii")
            blob = object_file(source, "blob", b"fixture\n")
            nested = object_file(source, "tree", b"100644 file.txt\0" + bytes.fromhex(blob))
            tree = object_file(source, "tree", b"40000 nested\0" + bytes.fromhex(nested)
                               + b"100644 root.txt\0" + bytes.fromhex(blob))
            commit = object_file(source, "commit", (
                f"tree {tree}\nauthor Fixture <fixture@example.invalid> 1 +0000\n"
                "committer Fixture <fixture@example.invalid> 1 +0000\n\nfixture\n").encode())
            (source / ".git/HEAD").write_bytes((commit + "\n").encode("ascii"))
            (source / "nested").mkdir()
            for name in ("root.txt", "nested/file.txt"):
                (source / name).write_bytes(b"fixture\n")
            spec = mock.Mock(data={"tree": tree}, files={
                name: {"mode": "100644", "blob": blob} for name in ("root.txt", "nested/file.txt")})
            M.git(source, "read-tree", commit)
            spec.pin = M.RMLUI._replace(revision=commit, file_count=2)
            yield source, spec, nested

    def test_local_pack_supplies_a_fresh_checkout_without_fetch(self):
        with self.small_git_source() as (source, spec, _), tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            M.git(source, "pack-objects", "--all", str(root / "fixture"))
            pack, = root.glob("*.pack")
            spec.delivery = {}
            workspace = M.Workspace(root / "build", spec)
            workspace.initialize()
            with mock.patch.object(workspace, "publish") as publish, mock.patch.object(M, "git", wraps=M.git) as git:
                workspace.download(pack)
            publish.assert_called_once()
            self.assertNotIn("fetch", [call.args[1] for call in git.call_args_list])
            M.verify_git(workspace.stage, spec)

    def test_verification_combines_revision_and_index_queries(self):
        with self.small_git_source() as (source, spec, nested):
            with mock.patch.object(M, "git", wraps=M.git) as git:
                M.verify_git(source, spec)
            self.assertEqual(git.call_count, 3)
            self.assertEqual([call.args[1:] for call in git.call_args_list], [
                ("rev-parse", "HEAD", "HEAD:"), ("ls-files", "--stage", "-v", "-z"),
                ("ls-tree", "-rz", spec.pin.revision)])
            original = (source / ".git/index").read_bytes()
            for flag in ("--assume-unchanged", "--skip-worktree", "--chmod=+x"):
                try:
                    M.git(source, "update-index", flag, "--", "root.txt")
                    with self.assertRaises(M.Refusal):
                        M.verify_git(source, spec)
                finally:
                    (source / ".git/index").write_bytes(original)

    def test_combined_revision_query_refuses_partial_or_extra_results(self):
        with self.small_git_source() as (source, spec, nested):
            for result in (b"", spec.pin.revision.encode() + b"\n", b"partial\n" + spec.data["tree"].encode(),
                           spec.pin.revision.encode() + b"\nwrong-tree\n",
                           (spec.pin.revision + "\n" + spec.data["tree"] + "\nextra\n").encode()):
                with self.subTest(result=result), mock.patch.object(M, "git", return_value=result):
                    with self.assertRaises(M.Refusal):
                        M.verify_git(source, spec)

    def test_small_git_source_keeps_canonical_head_under_crlf_text_writes(self):
        native_open = Path.open
        def crlf_text_open(path, mode="r", buffering=-1, encoding=None, errors=None, newline=None):
            # Model Windows default text translation for this two-file fixture.
            if mode == "w" and newline is None:
                newline = "\r\n"
            return native_open(path, mode, buffering, encoding, errors, newline)
        with mock.patch.object(Path, "open", autospec=True, side_effect=crlf_text_open):
            with self.small_git_source() as (source, spec, nested):
                self.assertIn(b"\r\n", (source / ".git/config").read_bytes())
                self.assertEqual((source / ".git/HEAD").read_bytes(), (spec.pin.revision + "\n").encode("ascii"))
                for name in ("root.txt", "nested/file.txt"):
                    self.assertEqual((source / name).read_bytes(), b"fixture\n")
                M.verify_git(source, spec)

    def test_root_tree_verification_refuses_noncanonical_head_bytes(self):
        with self.small_git_source() as (source, spec, nested):
            for content in (b"", spec.pin.revision.encode("ascii"), (spec.pin.revision + "\r\n").encode("ascii")):
                with self.subTest(content=content):
                    (source / ".git/HEAD").write_bytes(content)
                    with self.assertRaisesRegex(M.Refusal, "HEAD is not the detached pin"):
                        M.verify_git(source, spec)
                    self.assertEqual((source / ".git/HEAD").read_bytes(), content)

    def test_root_tree_query_is_equivalent_for_root_and_nested_working_directories(self):
        with self.small_git_source() as (source, spec, nested):
            for directory in (source, source / "nested"):
                with self.subTest(directory=directory.name):
                    old = M.git(directory, "show", "--no-patch", "--format=%T", "HEAD").strip().decode()
                    current = M.git(directory, "rev-parse", "HEAD:").strip().decode()
                    self.assertEqual(old, spec.data["tree"])
                    self.assertEqual(current, old)
                    self.assertNotEqual(current, nested)
            M.verify_git(source, spec)

    def test_root_tree_equivalence_oracle_survives_singleton_brace_expansion(self):
        original = M.run_command
        queries = []
        def native_parent_glob(directory, argv, environment, input_bytes=None, **kwargs):
            converted = [re.sub(r"\{([^,{}]*)\}", r"\1", arg)
                         if '"' not in subprocess.list2cmdline([arg]) else arg for arg in argv]
            if "--format=%T" in argv:
                queries.append(directory)
            return original(directory, converted, environment, input_bytes, **kwargs)
        with mock.patch.object(M, "run_command", side_effect=native_parent_glob):
            self.test_root_tree_query_is_equivalent_for_root_and_nested_working_directories()
        self.assertEqual(len(queries), 2)
        self.assertEqual(queries[1].name, "nested")

    def test_root_tree_verification_survives_singleton_brace_expansion(self):
        with self.small_git_source() as (source, spec, nested):
            original = M.run_command
            queries = []
            def native_parent_glob(directory, argv, environment, input_bytes=None, **kwargs):
                # Model only unquoted singleton braces at the native/MSYS boundary.
                # The executable remains real Git; this does not qualify Windows.
                converted = [re.sub(r"\{([^,{}]*)\}", r"\1", arg)
                             if '"' not in subprocess.list2cmdline([arg]) else arg for arg in argv]
                queries.append((argv[-1], converted[-1]))
                return original(directory, converted, environment, input_bytes, **kwargs)
            self.assertEqual(subprocess.list2cmdline(["HEAD^{tree}"]), "HEAD^{tree}")
            with mock.patch.object(M, "run_command", side_effect=native_parent_glob):
                with self.assertRaises(M.Refusal):
                    M.git(source, "rev-parse", "HEAD^{tree}")
                M.verify_git(source, spec)
            self.assertIn(("HEAD^{tree}", "HEAD^tree"), queries)
            self.assertIn(("HEAD:", "HEAD:"), queries)

    def test_root_tree_verification_retains_pin_and_tree_mismatch_refusals(self):
        with self.small_git_source() as (source, spec, nested):
            spec.data["tree"] = "0" * 40
            with self.assertRaisesRegex(M.Refusal, "wrong Git tree"):
                M.verify_git(source, spec)
            head = (source / ".git/HEAD").read_bytes()
            with mock.patch.object(spec, "pin", spec.pin._replace(revision="0" * 40)):
                with self.assertRaisesRegex(M.Refusal, "HEAD is not the detached pin"):
                    M.verify_git(source, spec)
            self.assertEqual((source / ".git/HEAD").read_bytes(), head)

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="rmlui-refusal-")
        self.addCleanup(self.directory.cleanup)
        self.spec = specification()
        self.w = M.Workspace(Path(self.directory.name).resolve(strict=True) / "build", self.spec)

    def test_init_never_adopts_existing_file_directory_or_owner(self):
        self.w.root.write_bytes(b"foreign")
        with self.assertRaises(M.Refusal):
            self.w.initialize()
        self.assertEqual(self.w.root.read_bytes(), b"foreign")
        self.w.root.unlink()
        self.w.root.mkdir()
        with self.assertRaises(M.Refusal):
            self.w.initialize()
        self.assertEqual(list(self.w.root.iterdir()), [])
        self.w.root.rmdir()
        self.w.initialize()
        owner = self.w.owner_path.read_bytes()
        with self.assertRaises(M.Refusal):
            self.w.initialize()
        self.assertEqual(self.w.owner_path.read_bytes(), owner)

    def test_all_delivery_fields_and_missing_partial_ownership_refuse(self):
        self.w.initialize()
        original = self.w.owner_path.read_bytes()
        for field in self.spec.delivery:
            value = json.loads(original)
            value["delivery"]["rmlui"][field] = "mismatch"
            data = M.encoded(value)
            self.w.owner_path.write_bytes(data)
            with self.assertRaises(M.Refusal):
                self.w.preflight(False)
            self.assertEqual(self.w.owner_path.read_bytes(), data)
        for data in (b"", b"{", b"{}", b"null"):
            self.w.owner_path.write_bytes(data)
            with self.assertRaises((ValueError, TypeError)):
                self.w.preflight(False)
            self.assertEqual(self.w.owner_path.read_bytes(), data)
        self.w.owner_path.unlink()
        with self.assertRaises(OSError):
            self.w.preflight(False)
        self.assertFalse(self.w.owner_path.exists())

    def test_missing_source_fully_disconnected_and_every_occupant_refuses(self):
        self.w.initialize()
        with self.assertRaises(M.Refusal):
            self.w.preflight(True)
        for path in (self.w.source, self.w.stage, self.w.admission, self.w.receipt):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"foreign")
            with self.assertRaises((ValueError, OSError)):
                self.w.preflight(False)
            self.assertEqual(path.read_bytes(), b"foreign")
            path.unlink()
        self.w.preflight(False)

    def test_interrupted_download_has_no_ready_and_cannot_resume(self):
        self.w.initialize()
        with mock.patch.object(M, "git", side_effect=KeyboardInterrupt):
            with self.assertRaises(KeyboardInterrupt):
                self.w.download()
        self.assertTrue(self.w.stage.exists())
        self.assertTrue(self.w.admission.exists())
        self.assertFalse(self.w.receipt.exists())
        with self.assertRaises(M.Refusal):
            self.w.download()

    def test_two_exclusive_admissions_never_share_stage(self):
        self.w.initialize()
        entered = threading.Event()
        release = threading.Event()
        failures = []

        def fake_git(*args, **kwargs):
            entered.set()
            if not release.wait(HANG_GUARD):
                raise AssertionError("fixture barrier did not release")
            raise M.Refusal("controlled fetch failure")

        def invoke():
            try:
                self.w.download()
            except (M.Refusal, OSError) as error:
                failures.append(str(error))

        with mock.patch.object(M, "git", side_effect=fake_git):
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as executor:
                first = executor.submit(invoke)
                try:
                    self.assertTrue(entered.wait(HANG_GUARD))
                    second = executor.submit(invoke)
                    second.result(timeout=HANG_GUARD)
                    self.assertEqual(len(failures), 1)
                finally:
                    release.set()
                first.result(timeout=HANG_GUARD)
        self.assertEqual(len(failures), 2)
        self.assertFalse(self.w.receipt.exists())
        self.assertEqual(self.w.admission.read_bytes(), b"exclusive source delivery\n")

    def test_path_escape_drive_relative_alias_and_reparse_refuse(self):
        for name in ("../file", "/file", "a//b", "a/./b", "a/../b", "a\\b", "C:thing", "NUL", "aux.txt", "file.", "file ", "short~1"):
            with self.subTest(name=name), self.assertRaises(M.Refusal):
                M.safe_relative(name)
        for name in ("", "C:relative", "a/../b"):
            with self.subTest(name=name), self.assertRaises(M.Refusal):
                M.canonical(name)
        info = StatFields(os.lstat(self.w.root.parent), st_mode=stat.S_IFDIR,
                          st_file_attributes=M.REPARSE)
        with mock.patch.object(M.os, "lstat", return_value=info):
            with self.assertRaises(M.Refusal):
                M.canonical(self.w.root.parent)

    def test_path_validation_observes_missing_without_hiding_other_refusals(self):
        path = self.w.root.parent / ".git"
        path.mkdir()
        native = os.lstat(path)
        lstat = os.lstat
        for outcome in (FileNotFoundError("vanished"), PermissionError("unreadable"),
                        StatFields(native, st_mode=stat.S_IFLNK),
                        StatFields(native, st_file_attributes=M.REPARSE)):
            with self.subTest(outcome=outcome):
                def inspect(candidate, *args, **kwargs):
                    if same_path(candidate, path):
                        if isinstance(outcome, BaseException):
                            raise outcome
                        return outcome
                    return lstat(candidate, *args, **kwargs)
                # Hold resolution/existence stable to place disappearance at
                # the metadata lookup, independent of platform path internals.
                with mock.patch.object(Path, "resolve", autospec=True, side_effect=lambda candidate: candidate), \
                        mock.patch.object(M.os.path, "lexists", return_value=True), \
                        mock.patch.object(M.os, "lstat", side_effect=inspect):
                    with mock.patch.object(self.w, "population", path):
                        for check in (lambda: M.canonical(path), self.w.verify_population):
                            if isinstance(outcome, FileNotFoundError):
                                check()
                            else:
                                with self.assertRaises((PermissionError, M.Refusal)):
                                    check()

    def test_cmake_and_ci_registration_preserve_population_and_verification_order(self):
        cmake = (ROOT / "cmake/rmlui_source.cmake").read_text(encoding="utf-8", errors="strict")
        self.assertLess(cmake.index("preflight --root"), cmake.index("FetchContent_Declare(RmlUi"))
        self.assertLess(cmake.index("FetchContent_MakeAvailable(RmlUi)"), cmake.index("verify --root"))
        self.assertLess(cmake.index("FetchContent_MakeAvailable(RmlUi)"), cmake.index("download --root"))
        self.assertLess(cmake.index("download --root"), cmake.index("verify --root"))
        self.assertIn('DOWNLOAD_COMMAND ""', cmake)
        self.assertIn('download --root "${CMAKE_BINARY_DIR}" ${_rmlui_disconnected}', cmake)
        self.assertIn('if(NOT _rmlui_downloaded EQUAL 0)', cmake)
        self.assertLess(cmake.index("verify --root"), cmake.index("add_subdirectory("))
        self.assertIn('NOT "${FETCHCONTENT_SOURCE_DIR_RMLUI}" STREQUAL ""', cmake)
        self.assertIn('PROPERTY __FETCHCONTENT_MAKEAVAILABLE_SERIAL_PROVIDER SET', cmake)
        self.assertIn('UPDATE_COMMAND ""', cmake)
        self.assertIn('PATCH_COMMAND ""', cmake)
        self.assertIn('SOURCE_DIR "${_rmlui_population}"', cmake)
        self.assertIn('set(rmlui_SOURCE_DIR "${_rmlui_expected_source}")', cmake)
        for refusal in ("FETCHCONTENT_SOURCE_DIR_RMLUI", "_rmlui_provider", "rmlui_POPULATED", "FETCHCONTENT_BASE_DIR"):
            self.assertIn(refusal, cmake)
        self.assertIn('"tools/ci/test_rmlui_source.py"', (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8", errors="strict"))
        self.assertIn("RmlUiSourceScriptContract", (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8", errors="strict"))
        for workflow in ("ci.yml", "windows-build.yml", "asan.yml", "performance.yml", "release.yml"):
            text = (ROOT / ".github/workflows" / workflow).read_text(encoding="utf-8", errors="strict")
            self.assertIn("rmlui_source.py init --root", text)
        self.assertIn("tools/ci/ci_paths.py python-tests", (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8", errors="strict"))

    def test_git_inventory_errors_are_strict_during_live_and_final_scans(self):
        real_process, real_inventory = subprocess.Popen, M.inventory
        for error, final_error in itertools.product((FileNotFoundError, PermissionError), (False, True)):
            with self.subTest(error=error.__name__, final_error=final_error):
                observed = threading.Event()
                calls = 0
                def scan(source, **kwargs):
                    nonlocal calls
                    calls += 1
                    observed.set()
                    if not final_error or not kwargs.get("live_git", False):
                        raise error("controlled inventory error")
                    return real_inventory(source, **kwargs)
                class Output:
                    def __init__(self, stream):
                        self.stream = stream
                    def __enter__(self):
                        self.stream.__enter__()
                        return self
                    def __exit__(self, *args):
                        return self.stream.__exit__(*args)
                    def fileno(self):
                        if not observed.wait(HANG_GUARD):
                            raise AssertionError("storage monitor did not run")
                        return self.stream.fileno()
                    def close(self):
                        return self.stream.close()
                def launch(*args, **kwargs):
                    process = real_process(*args, **kwargs)
                    process.stdout = Output(process.stdout)
                    return process
                with mock.patch.object(M, "inventory", side_effect=scan), mock.patch.object(M.subprocess, "Popen", side_effect=launch):
                    with self.assertRaisesRegex((M.Refusal, OSError), "controlled inventory error"):
                        M.git(self.w.root.parent, "--version")
                    if final_error:
                        self.assertGreaterEqual(calls, 2)
                    else:
                        self.assertEqual(calls, 1)
                self.assertFalse(self.w.root.exists())

    def git_with_two_link_inventory(self, *, remove_after_live_scan):
        root = self.w.root.parent
        admin = root / ".git" / "objects"
        admin.mkdir(parents=True)
        final = admin / "object"
        temporary = admin / "tmp_object"
        final.write_bytes(b"controlled Git object")
        os.link(final, temporary)
        self.assertEqual(os.lstat(final).st_nlink, 2)
        real_inventory = M.inventory
        live_scans = final_scans = 0
        def scan(source, **kwargs):
            nonlocal live_scans, final_scans
            if kwargs.get("live_git", False):
                live_scans += 1
            else:
                final_scans += 1
            result = real_inventory(source, **kwargs)
            if kwargs.get("live_git", False) and temporary.exists() and remove_after_live_scan:
                self.assertEqual(result[".git/objects/object"].st_nlink, 2)
                temporary.unlink()
            return result
        with mock.patch.object(M, "inventory", side_effect=scan):
            if remove_after_live_scan:
                self.assertTrue(M.git(root, "--version").startswith(b"git version"))
                self.assertEqual(os.lstat(final).st_nlink, 1)
            else:
                with self.assertRaisesRegex(M.Refusal, "nonordinary source entry"):
                    M.git(root, "--version")
                self.assertEqual(os.lstat(final).st_nlink, 2)
                self.assertEqual(final.read_bytes(), b"controlled Git object")
                self.assertEqual(temporary.read_bytes(), final.read_bytes())
                self.assertEqual(file_identity(final), file_identity(temporary))
        self.assertGreaterEqual(live_scans, 1)
        self.assertEqual(final_scans, 1)
        self.assertFalse(self.w.root.exists())

    def test_git_live_scan_accepts_transient_two_link_admin_file(self):
        self.git_with_two_link_inventory(remove_after_live_scan=True)

    def test_git_post_exit_inventory_refuses_two_link_admin_file(self):
        self.git_with_two_link_inventory(remove_after_live_scan=False)

    def git_with_admin_symlink(self, *, remove_after_live_scan, location=".git", real=False):
        """Plant Git's probe entry mid-scan: a real symlink, or a plain file that lstat reports as one."""
        if real:
            require_symlinks()
        root = self.w.root.parent
        (root / ".git").mkdir(parents=True)
        probe = root / location / "tjdVJTC"
        real_inventory = M.inventory
        live_scans = final_scans = 0
        # Listing the directory observes the entry without lstat, which the portable variant replaces.
        def present():
            return probe.name in os.listdir(probe.parent)
        def scan(source, **kwargs):
            nonlocal live_scans, final_scans
            live = kwargs.get("live_git", False)
            if live:
                live_scans += 1
                if live_scans == 1:
                    if real:
                        make_symlink(probe, "elsewhere")
                    else:
                        probe.write_bytes(b"")
            else:
                final_scans += 1
            try:
                result = real_inventory(source, **kwargs)
            finally:
                if live and remove_after_live_scan and present():
                    probe.unlink()
            if live:
                self.assertNotIn(probe.relative_to(root).as_posix(), result)
            return result
        links = contextlib.nullcontext() if real else reported_as_symlinks(probe)
        with links, mock.patch.object(M, "inventory", side_effect=scan):
            if remove_after_live_scan:
                self.assertTrue(M.git(root, "--version").startswith(b"git version"))
            else:
                pattern = r"nonordinary source entry: " + re.escape(probe.relative_to(root).as_posix()) + r" mode=0o120"
                with self.assertRaisesRegex(M.Refusal, pattern):
                    M.git(root, "--version")
                self.assertTrue(present())
                if real:
                    self.assertTrue(probe.is_symlink())
        self.assertGreaterEqual(live_scans, 1)
        self.assertFalse(self.w.root.exists())

    def test_git_live_scan_skips_transient_git_symlink_probe(self):
        self.git_with_admin_symlink(remove_after_live_scan=True)

    def test_git_post_exit_inventory_refuses_git_symlink(self):
        self.git_with_admin_symlink(remove_after_live_scan=False)

    def test_git_live_scan_still_refuses_symlink_outside_git(self):
        self.git_with_admin_symlink(remove_after_live_scan=False, location=".")

    def test_git_live_scan_skips_transient_git_symlink_probe_real_symlink(self):
        self.git_with_admin_symlink(remove_after_live_scan=True, real=True)

    def test_git_post_exit_inventory_refuses_git_symlink_real_symlink(self):
        self.git_with_admin_symlink(remove_after_live_scan=False, real=True)

    def test_git_live_scan_still_refuses_symlink_outside_git_real_symlink(self):
        self.git_with_admin_symlink(remove_after_live_scan=False, location=".", real=True)

    def inventory_with_git_symlinks(self, *, real):
        """Real symlinks, or ordinary entries that lstat reports as links (the directory one holds a file)."""
        if real:
            require_symlinks()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / ".git" / "refs").mkdir(parents=True)
            (root / "outside").mkdir()
            (root / "outside" / "large").write_bytes(b"x" * 64)
            (root / "source").write_bytes(b"ok")
            directory_link = root / ".git" / "tjdVJTC"
            file_link = root / ".git" / "refs" / "probe"
            plain_link = root / "link"
            links = contextlib.nullcontext() if real else reported_as_symlinks(directory_link, file_link, plain_link)
            with links:
                if real:
                    make_symlink(directory_link, root / "outside", directory=True)
                    make_symlink(file_link, "source")
                else:
                    directory_link.mkdir()
                    (directory_link / "inner").write_bytes(b"x" * 64)
                    file_link.write_bytes(b"source")
                allowed = {".git", ".git/refs", "outside"}
                # The storage bound equals the regular file bytes, so a counted link would exceed it.
                with mock.patch.object(M, "STORAGE_BYTES", 66):
                    live = M.inventory(root, live_git=True, allowed_directories=allowed)
                self.assertEqual(set(live), {"outside/large", "source"})
                for kwargs in ({}, {"allowed_directories": allowed}):
                    with self.subTest(strict=kwargs), \
                            self.assertRaisesRegex(M.Refusal, r"nonordinary source entry: \.git/(tjdVJTC|refs/probe) mode=0o120"):
                        M.inventory(root, **kwargs)
                if real:
                    directory_link.unlink()
                else:
                    (directory_link / "inner").unlink()
                    directory_link.rmdir()
                file_link.unlink()
                if real:
                    make_symlink(plain_link, "source")
                else:
                    plain_link.write_bytes(b"source")
                for live_git in (False, True):
                    with self.subTest(live_git=live_git), \
                            self.assertRaisesRegex(M.Refusal, r"nonordinary source entry: link mode=0o120"):
                        M.inventory(root, live_git=live_git)

    def test_inventory_live_skips_git_symlink_without_following_or_counting_it(self):
        self.inventory_with_git_symlinks(real=False)

    def test_inventory_live_skips_real_git_symlink_without_following_or_counting_it(self):
        self.inventory_with_git_symlinks(real=True)

    def test_git_zero_link_admin_entry_is_live_only(self):
        root = self.w.root.parent
        target = root / ".git/objects/tmp_obj_1"
        target.parent.mkdir(parents=True)
        target.write_bytes(b"object")
        inventory, lstat = M.inventory, os.lstat
        for transient in (True, False):
            live_scans = final_scans = 0
            def scan(candidate, **kwargs):
                nonlocal live_scans, final_scans
                live = kwargs.get("live_git", False)
                if live:
                    live_scans += 1
                else:
                    final_scans += 1
                def inspect(path, *args, **stat_kwargs):
                    info = lstat(path, *args, **stat_kwargs)
                    if same_path(path, target) and (live or not transient):
                        return StatFields(info, st_nlink=0)
                    return info
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    return inventory(candidate, **kwargs)
            with self.subTest(transient=transient), mock.patch.object(M, "inventory", side_effect=scan):
                if transient:
                    self.assertTrue(M.git(root, "--version").startswith(b"git version"))
                else:
                    with self.assertRaisesRegex(M.Refusal, r"nonordinary source entry: \.git/objects/tmp_obj_1 mode=0o[0-7]+ nlink=0"):
                        M.git(root, "--version")
            self.assertGreaterEqual(live_scans, 1)
            self.assertEqual(final_scans, 1)
        self.assertEqual(target.read_bytes(), b"object")

    def test_git_zero_link_working_tree_entry_is_live_only(self):
        root = self.w.root.parent
        target = root / "source"
        target.write_bytes(b"source")
        inventory, lstat = M.inventory, os.lstat
        for transient in (True, False):
            live_scans = final_scans = 0
            def scan(candidate, **kwargs):
                nonlocal live_scans, final_scans
                live = kwargs.get("live_git", False)
                if live:
                    live_scans += 1
                else:
                    final_scans += 1
                def inspect(path, *args, **stat_kwargs):
                    info = lstat(path, *args, **stat_kwargs)
                    if same_path(path, target) and (live or not transient):
                        return StatFields(info, st_nlink=0)
                    return info
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    result = inventory(candidate, **kwargs)
                self.assertEqual(set(result), set() if live else {"source"})
                return result
            with self.subTest(transient=transient), mock.patch.object(M, "inventory", side_effect=scan):
                if transient:
                    self.assertTrue(M.git(root, "--version").startswith(b"git version"))
                else:
                    with self.assertRaisesRegex(M.Refusal, r"nonordinary source entry: source mode=0o[0-7]+ nlink=0"):
                        M.git(root, "--version")
            self.assertGreaterEqual(live_scans, 1)
            self.assertEqual(final_scans, 1)
        self.assertEqual(target.read_bytes(), b"source")

    def test_inventory_counts_each_directory_before_reading_entry_metadata(self):
        options = ({}, {"live_git": True}, {"ignore_git": True},
                   {"allowed_directories": {"entries"}})
        for kwargs, nested, count in itertools.product(options, (False, True), (0, 2, 3, 4)):
            with self.subTest(options=kwargs, nested=nested, count=count), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                parent = root / "entries" if nested else root
                parent.mkdir(exist_ok=True)
                leaves = {parent / str(index) for index in range(count)}
                for path in leaves:
                    path.touch()
                lstat, inspected = os.lstat, []
                def inspect(candidate, *args, **fields):
                    if Path(candidate) in leaves:
                        inspected.append(Path(candidate))
                    return lstat(candidate, *args, **fields)
                with mock.patch.object(M, "STORAGE_ENTRIES", 3 + int(nested)), \
                        mock.patch.object(M.os, "lstat", side_effect=inspect):
                    if count > 3:
                        with self.assertRaisesRegex(M.Refusal, "source entry bound exceeded"):
                            M.inventory(root, **kwargs)
                        self.assertEqual(inspected, [])
                    else:
                        actual = M.inventory(root, **kwargs)
                        self.assertEqual(set(actual), {p.relative_to(root).as_posix() for p in leaves})
                        self.assertCountEqual(inspected, leaves)

    def test_inventory_partial_directory_reads_refuse_before_entry_metadata(self):
        for live, partial, error in itertools.product((False, True), (False, True),
                                                     (FileNotFoundError, PermissionError)):
            with self.subTest(live=live, partial=partial, error=error), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "file").touch()
                scandir = os.scandir
                class InterruptedScan:
                    def __enter__(self):
                        self.entries = scandir(root)
                        return self
                    def __exit__(self, *args):
                        return self.entries.__exit__(*args)
                    def __iter__(self):
                        if partial:
                            yield next(self.entries)
                        raise error("controlled directory read failure")
                with mock.patch.object(M.os, "scandir", return_value=InterruptedScan()), \
                        mock.patch.object(M, "safe_relative") as validate:
                    with self.assertRaisesRegex(error, "controlled directory read failure"):
                        M.inventory(root, live_git=live)
                    validate.assert_not_called()

    def test_live_git_inventory_link_counts_are_scoped_to_ordinary_admin_files(self):
        cases = (("source", (1,)), ("nested/.git/object", (1,)),
                 (".git-object", (1,)), (".git/objects/xx/tmp_obj_1", (0, 1, 2)))
        for (name, accepted), links, reparse in itertools.product(cases, (-1, 0, 1, 2), (False, True)):
            with self.subTest(name=name, links=links, reparse=reparse), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"object")
                real_lstat = os.lstat
                def lstat(candidate):
                    info = real_lstat(candidate)
                    if same_path(candidate, path):
                        if reparse:
                            # Supply Windows metadata even on POSIX: changing the
                            # link count must not erase a native reparse refusal.
                            info = StatFields(info, st_file_attributes=M.REPARSE,
                                              st_reparse_tag=0xA000000C)
                        return StatFields(info, st_nlink=links)
                    return info
                with mock.patch.object(M.os, "lstat", side_effect=lstat):
                    if links in accepted and not reparse:
                        actual = M.inventory(root, live_git=True)
                        self.assertEqual(set(actual), {name})
                        native = real_lstat(path)
                        for field in dir(native):
                            if field.startswith("st_") and field != "st_nlink":
                                self.assertEqual(getattr(actual[name], field), getattr(native, field), field)
                        self.assertEqual(actual[name].st_nlink, links)
                    elif links == 0 and not reparse and not name.startswith(".git/"):
                        with mock.patch.object(M, "STORAGE_BYTES", 0):
                            actual = M.inventory(root, live_git=True)
                        self.assertEqual(set(actual), set())
                    else:
                        expected = f"nonordinary source entry: {name} mode={oct(real_lstat(path).st_mode)} nlink={links}"
                        with self.assertRaises(M.Refusal) as refused:
                            M.inventory(root, live_git=True)
                        self.assertEqual(str(refused.exception), expected)
                    if links != 1 or reparse:
                        with self.assertRaises(M.Refusal) as refused:
                            M.inventory(root)
                        self.assertEqual(str(refused.exception),
                                         f"nonordinary source entry: {name} mode={oct(real_lstat(path).st_mode)} nlink={links}")

    def test_inventory_missing_entries_are_transient_only_during_live_scans(self):
        names = (".git/objects/xx/tmp_obj_1", ".git/index.lock", "source",
                 "nested/.git/object", ".git-object/file", ".git")
        for name, live, error in itertools.product(names, (False, True), (FileNotFoundError, PermissionError)):
            with self.subTest(name=name, live=live, error=error), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                if name == ".git":
                    target.mkdir()
                else:
                    target.write_bytes(b"temporary object")
                # A vanished entry must not abort the rest of the bounded scan.
                (root / "retained").write_bytes(b"source")
                lstat = os.lstat
                hits = 0
                def inspect(candidate, *args, **kwargs):
                    nonlocal hits
                    if Path(candidate) == target:
                        hits += 1
                        raise error("controlled missing entry")
                    return lstat(candidate, *args, **kwargs)
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    if live and error is FileNotFoundError:
                        self.assertEqual(set(M.inventory(root, live_git=live)), {"retained"})
                    else:
                        with self.assertRaisesRegex(error, "controlled missing entry"):
                            M.inventory(root, live_git=live)
                self.assertEqual(hits, 1)

    def test_file_inventory_tolerates_only_vanished_ignored_git_entry(self):
        cases = itertools.product((".git", "nested/.git", ".git-other", "required.txt"),
                                  (False, True), (False, True), (FileNotFoundError, PermissionError))
        for name, ignore_git, populated, error in cases:
            with self.subTest(name=name, ignore_git=ignore_git, populated=populated, error=error), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                if name == ".git":
                    target.mkdir()
                else:
                    target.write_bytes(b"required source")
                if populated:
                    (root / "retained.txt").write_bytes(b"retained source")
                lstat = os.lstat
                hits = 0
                def inspect(candidate, *args, **kwargs):
                    nonlocal hits
                    if Path(candidate) == target:
                        hits += 1
                        if error is PermissionError:
                            raise PermissionError("unreadable entry")
                        # Remove the entry after listing, before its metadata lookup.
                        if name == ".git":
                            target.rmdir()
                        else:
                            target.unlink()
                    return lstat(candidate, *args, **kwargs)
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    if ignore_git and name == ".git" and error is FileNotFoundError:
                        self.assertEqual(set(M.inventory(root, ignore_git=True)),
                                         {"retained.txt"} if populated else set())
                    else:
                        with self.assertRaises(error):
                            M.inventory(root, ignore_git=ignore_git)
                self.assertEqual(hits, 1)
                if populated:
                    self.assertEqual((root / "retained.txt").read_bytes(), b"retained source")

    def test_ignored_git_entry_still_requires_an_ordinary_directory(self):
        for directory_entry, reparse in itertools.product((False, True), (False, True)):
            with self.subTest(directory=directory_entry, reparse=reparse), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                admin = root / ".git"
                if directory_entry:
                    admin.mkdir()
                else:
                    admin.write_bytes(b"external administration")
                lstat = os.lstat
                def inspect(candidate, *args, **kwargs):
                    info = lstat(candidate, *args, **kwargs)
                    if same_path(candidate, admin) and reparse:
                        return StatFields(info, st_file_attributes=M.REPARSE,
                                          st_reparse_tag=0xA000000C)
                    return info
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    if directory_entry and not reparse:
                        self.assertEqual(M.inventory(root, ignore_git=True), {})
                    else:
                        with self.assertRaisesRegex(M.Refusal, "Git administration must be a local directory"):
                            M.inventory(root, ignore_git=True)

    def test_live_scan_skips_vanished_worktree_entries_but_refuses_surviving_ones_and_final_scan_is_strict(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "src").mkdir()
            vanished = root / "src" / "patched.cpp"
            vanished.write_bytes(b"replaced by git apply")
            (root / "kept.txt").write_bytes(b"source")
            lstat = os.lstat
            def inspect(candidate, *args, **kwargs):
                if same_path(candidate, vanished):
                    raise FileNotFoundError("controlled missing entry")
                return lstat(candidate, *args, **kwargs)
            with mock.patch.object(M.os, "lstat", side_effect=inspect):
                self.assertEqual(set(M.inventory(root, live_git=True)), {"kept.txt"})
            os.link(root / "kept.txt", root / "src" / "second-link.txt")
            with mock.patch.object(M.os, "lstat", side_effect=inspect):
                with self.assertRaisesRegex(M.Refusal, "nonordinary source entry"):
                    M.inventory(root, live_git=True)
            vanished.write_bytes(b"recreated")
            with self.assertRaisesRegex(M.Refusal, "nonordinary source entry"):
                M.inventory(root)

    def test_inventory_missing_queued_directories_are_transient_only_during_live_scans(self):
        cases = itertools.product((".git/objects/xx", "source", "nested/.git", ".git-objects", ".git", "."),
                                  (False, True), ("lstat", "scandir"), (FileNotFoundError, PermissionError))
        for name, live, boundary, error in cases:
            with self.subTest(name=name, live=live, boundary=boundary, error=error), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                target = root / name
                target.mkdir(parents=True, exist_ok=True)
                (root / "retained").write_bytes(b"source")
                lstat, scandir = os.lstat, os.scandir
                hits = 0
                def inspect(candidate, *args, **kwargs):
                    nonlocal hits
                    if Path(candidate) == target:
                        hits += 1
                        # Non-root directories are first checked while enqueuing.
                        if hits == (1 if name == "." else 2):
                            raise error("controlled missing directory")
                    return lstat(candidate, *args, **kwargs)
                def scan(candidate):
                    nonlocal hits
                    if Path(candidate) == target:
                        hits += 1
                        raise error("controlled missing directory")
                    return scandir(candidate)
                with mock.patch.object(M.os, boundary, side_effect=inspect if boundary == "lstat" else scan):
                    if live and error is FileNotFoundError and name != ".":
                        self.assertEqual(set(M.inventory(root, live_git=live)), {"retained"})
                    else:
                        with self.assertRaisesRegex(error, "controlled missing directory"):
                            M.inventory(root, live_git=live)
                self.assertEqual(hits, 2 if boundary == "lstat" and name != "." else 1)

    def test_live_git_inventory_refuses_nonregular_modes_at_every_link_count(self):
        cases = itertools.product((".git/objects/xx/tmp_obj_1", "source"), (-1, 0, 1, 2),
                                  (0, stat.S_IFIFO, stat.S_IFSOCK, stat.S_IFLNK, stat.S_IFCHR, stat.S_IFBLK))
        for name, links, mode in cases:
            with self.subTest(name=name, links=links, mode=mode), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(b"object")
                lstat = os.lstat
                def inspect(candidate, *args, **kwargs):
                    info = lstat(candidate, *args, **kwargs)
                    return StatFields(info, st_mode=mode, st_nlink=links) if same_path(candidate, target) else info
                with mock.patch.object(M.os, "lstat", side_effect=inspect):
                    for live in (False, True):
                        if live and mode == stat.S_IFLNK and name.startswith(".git/"):
                            # Git's transient core.symlinks probe: skipped, not recorded.
                            self.assertNotIn(name, M.inventory(root, live_git=True))
                            continue
                        with self.assertRaises(M.Refusal) as refused:
                            M.inventory(root, live_git=live)
                        self.assertEqual(str(refused.exception),
                                         f"nonordinary source entry: {name} mode={oct(mode)} nlink={links}")

    def test_live_git_transients_remain_within_entry_and_storage_bounds(self):
        root = self.w.root.parent
        admin = root / ".git/objects"
        admin.mkdir(parents=True)
        target = admin / "tmp_obj_1"
        target.write_bytes(b"object")
        lstat = os.lstat
        for links in (0, 2):
            def inspect(candidate, *args, **kwargs):
                info = lstat(candidate, *args, **kwargs)
                return StatFields(info, st_nlink=links) if same_path(candidate, target) else info
            with self.subTest(links=links), mock.patch.object(M.os, "lstat", side_effect=inspect):
                with mock.patch.object(M, "STORAGE_BYTES", 6):
                    self.assertEqual(set(M.inventory(root, live_git=True)), {".git/objects/tmp_obj_1"})
                with mock.patch.object(M, "STORAGE_BYTES", 5):
                    with self.assertRaisesRegex(M.Refusal, "source storage bound exceeded"):
                        M.inventory(root, live_git=True)
        def vanished(candidate, *args, **kwargs):
            if same_path(candidate, target):
                raise FileNotFoundError("controlled missing entry")
            return lstat(candidate, *args, **kwargs)
        with mock.patch.object(M.os, "lstat", side_effect=vanished):
            with mock.patch.object(M, "STORAGE_ENTRIES", 3):
                self.assertEqual(M.inventory(root, live_git=True), {})
            with mock.patch.object(M, "STORAGE_ENTRIES", 2):
                with self.assertRaisesRegex(M.Refusal, "source entry bound exceeded"):
                    M.inventory(root, live_git=True)

    def test_population_is_empty_ordinary_and_never_evaluates_foreign_cmake(self):
        self.w.initialize()
        self.w.preflight(False)
        self.w.population.parent.mkdir()
        self.w.population.mkdir()
        self.w.preflight(False)
        for name in ("CMakeLists.txt", "rmlui-population-only-" + M.RMLUI.source_id + "/CMakeLists.txt"):
            with self.subTest(path=name):
                file = self.w.population / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(b"foreign source must never be evaluated")
                with self.assertRaises(M.Refusal):
                    self.w.preflight(False)
                self.assertEqual(file.read_bytes(), b"foreign source must never be evaluated")
                file.unlink()
                if file.parent != self.w.population:
                    file.parent.rmdir()
        self.w.population.rmdir()
        self.w.population.write_bytes(b"foreign population file")
        with self.assertRaises(M.Refusal):
            self.w.preflight(False)
        self.assertEqual(self.w.population.read_bytes(), b"foreign population file")
        self.w.population.unlink()
        self.w.population.mkdir()
        with mock.patch.object(M.os, "scandir", side_effect=PermissionError("unreadable population")):
            with self.assertRaises(PermissionError):
                self.w.preflight(False)
        self.assertEqual(list(self.w.population.iterdir()), [])
        self.assertFalse(self.w.receipt.exists())

    def test_population_removed_after_lstat_is_treated_as_absent(self):
        self.w.initialize()
        self.w.population.parent.mkdir()
        self.w.population.mkdir()
        with mock.patch.object(M.os, "scandir", side_effect=FileNotFoundError("population vanished")):
            self.w.verify_population()

    def test_delivery_inputs_select_python_and_native_lanes(self):
        loader = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(loader)
        loader.loader.exec_module(paths)
        for name in ("cmake/rmlui_source.cmake", "cmake/patches/rmlui-6.1-shadow.patch",
                     "vendor/rmlui/rmlui-6.1-source.json", "tools/ci/rmlui_source.py",
                     "tools/ci/test_rmlui_source.py"):
            with self.subTest(path=name):
                self.assertTrue(paths.needs_python(name))
                self.assertTrue(paths.needs_cpp(name))

    def test_manifest_metadata_path_matches_helper_cmake_and_lf_checkout(self):
        manifest = "vendor/rmlui/rmlui-6.1-source.json"
        result = subprocess.run([sys.executable, "-I", "-B", str(WRAPPER),
                                 "init", "--root", str(self.w.root)],
                                capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(self.w.owner_path.read_bytes())["delivery"], self.w.deliveries)
        self.assertEqual(self.spec.manifest_bytes, (ROOT / manifest).read_bytes())
        self.assertFalse((ROOT / "cmake/patches/rmlui-6.1-source.json").exists())
        self.assertEqual(M.RMLUI.manifest, manifest)
        self.assertIn('set(_rmlui_manifest "${CMAKE_SOURCE_DIR}/' + manifest + '")',
                      (ROOT / "cmake/rmlui_source.cmake").read_text(encoding="utf-8", errors="strict"))
        result = subprocess.run(["git", "check-attr", "text", "eol", "--", manifest],
                                cwd=ROOT, capture_output=True, text=True, encoding="utf-8", check=True,
                                env=dict(os.environ, GIT_OPTIONAL_LOCKS="0"))
        self.assertEqual(result.stdout.splitlines(),
                         [manifest + ": text: set", manifest + ": eol: lf"])
        self.assertNotIn(b"\r", self.spec.manifest_bytes)

    def test_ucrt_enrollment_failure_stops_configure_and_legacy_tree_remains_usable(self):
        sys.path.insert(0, str(MODULE_PATH.parent))
        from ci_shell import bash_executable
        script = (ROOT / "tools/ci/ucrt_attribution.sh").read_text(encoding="utf-8", errors="strict")
        begin = script.index("    # Legacy source trees")
        end = script.index("    if (( rc != 0 )); then", begin)
        fragment = script[begin:end]
        with tempfile.TemporaryDirectory(prefix="rmlui-caller-") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "cmake").mkdir()
            (root / "logs").mkdir()
            module = root / "cmake/rmlui_source.cmake"
            for current, initialization_exit in ((True, 0), (True, 7), (False, 0)):
                if current:
                    module.write_text("delivery module", encoding="utf-8")
                elif module.exists():
                    module.unlink()
                harness = ("rc=0; dir=logs; bdir=build/cell-0\n"
                           "bounded() { echo \"$1\" >> calls; "
                           f"if [[ $1 == python ]]; then return {initialization_exit}; fi; }}\n"
                           + fragment + "\nprintf '%s' \"$rc\"\n")
                result = subprocess.run([bash_executable(), "-c", harness], cwd=root,
                                        capture_output=True, text=True, encoding="utf-8", check=True)
                calls = (root / "calls").read_text(encoding="utf-8", errors="strict").splitlines()
                self.assertEqual(calls, (["python", "cmake"] if initialization_exit == 0 else ["python"])
                                 if current else ["cmake"])
                self.assertEqual(result.stdout, str(initialization_exit if current else 0))
                (root / "calls").unlink()

    def test_atomic_exclusive_creation_collision_and_flush_failure(self):
        path = Path(self.directory.name).resolve(strict=True) / "record"
        path.write_bytes(b"foreign")
        with self.assertRaises(FileExistsError):
            M.write_exclusive(path, b"ours")
        self.assertEqual(path.read_bytes(), b"foreign")
        path.unlink()
        with mock.patch.object(M.os, "fsync", side_effect=OSError("flush failure")):
            with self.assertRaises(OSError):
                M.write_exclusive(path, b"partial operation")
        self.assertEqual(path.read_bytes(), b"partial operation")

    def test_windows_long_names_drive_paths_and_api_failure(self):
        M.check_windows_spelling("C:/Package Files/build", "c:\\Package Files\\build")
        for long_name in ("", "C:/Package Files/build"):
            with self.assertRaises(M.Refusal):
                M.check_windows_spelling("C:/PACKAG~1/build", long_name)
        kernel = mock.Mock()
        kernel.GetLongPathNameW.return_value = 0
        with mock.patch("ctypes.windll", mock.Mock(kernel32=kernel), create=True):
            with self.assertRaises(M.Refusal):
                M.windows_long_name("C:/unreadable")

    def test_empty_relative_path_and_missing_executable_refuse(self):
        source = Path(self.directory.name).resolve(strict=True)
        for path in ("", ".", "relative", os.pathsep + str(source)):
            with mock.patch.dict(M.os.environ, {"PATH": path}):
                with self.assertRaises(M.Refusal):
                    M.git(source, "init")
        with mock.patch.object(M.shutil, "which", return_value=None):
            with self.assertRaises(M.Refusal):
                M.git(source, "init")

    def test_wrong_patch_manifest_pin_and_helper_identity(self):
        patch = Path(self.directory.name).resolve(strict=True) / "patch"
        manifest = Path(self.directory.name).resolve(strict=True) / "manifest.json"
        patch.write_bytes(self.spec.patch_bytes[:-1])
        manifest.write_bytes(self.spec.manifest_bytes)
        with self.assertRaises(M.Refusal):
            M.Specification(manifest, patch)
        patch.write_bytes(self.spec.patch_bytes)
        for field in ("revision", "source_identity", "schema", "file_count"):
            data = json.loads(self.spec.manifest_bytes)
            data[field] = "wrong"
            manifest.write_bytes(M.encoded(data))
            with self.assertRaises(M.Refusal):
                M.Specification(manifest, patch)
        self.w.initialize()
        with mock.patch.object(M, "__file__", str(patch)):
            changed = specification()
            self.assertNotEqual(self.spec.delivery["helper_sha256"], changed.delivery["helper_sha256"])
            with self.assertRaises(M.Refusal):
                M.Workspace(self.w.root, changed).preflight(False)


class PairedWorkflowInitialization(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="rmlui-paired-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name).resolve(strict=True)
        for checkout in ("base", "head"):
            for name in SOURCE_INPUTS:
                destination = self.root / checkout / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes((ROOT / name).read_bytes())
        self.base_helper = self.root / "base/tools/ci/rmlui_source.py"
        # Both helpers remain valid; ownership must distinguish their bytes.
        with self.base_helper.open("ab") as stream:
            stream.write(b"\n# Distinct source revision.\n")
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8", errors="strict")
        marker = "      - name: Configure identical builds\n        run: |\n"
        self.assertEqual(workflow.count(marker), 1)
        self.fragment = textwrap.dedent(workflow.split(marker, 1)[1].split("\n      - name:", 1)[0])
        # Stop at configure boundaries: run only the source checkout's real
        # ownership preflight, never project configure, download or compilation.
        (self.root / "boundary.py").write_text(textwrap.dedent("""\
            import json
            from pathlib import Path
            import subprocess
            import sys

            args = sys.argv[1:]
            source = Path(args[args.index("-S") + 1])
            build = Path(args[args.index("-B") + 1])
            with Path("configure-calls.jsonl").open("a", encoding="utf-8") as stream:
                stream.write(json.dumps(args) + "\\n")
            helper = source / "tools/ci/rmlui_source.py"
            if helper.is_file():
                sys.exit(subprocess.run([sys.executable, "-I", "-B", str(helper),
                                         "preflight", "--root", str(build)], check=False).returncode)
            if build.exists():
                raise AssertionError("legacy base was enrolled")
            """), encoding="utf-8")

    def run_workflow(self):
        sys.path.insert(0, str(MODULE_PATH.parent))
        from ci_shell import bash_executable
        harness = ('python3() { "$FIXTURE_PYTHON" "$@"; }\n'
                   'cmake() { python3 -I -B boundary.py "$@"; }\n' + self.fragment)
        return subprocess.run([bash_executable(), "-e", "-o", "pipefail", "-c", harness],
                              cwd=self.root, capture_output=True, text=True, encoding="utf-8", check=False,
                              env=dict(os.environ, FIXTURE_PYTHON=Path(sys.executable).as_posix(),
                                       GITHUB_WORKSPACE=self.root.as_posix()))

    def calls(self):
        path = self.root / "configure-calls.jsonl"
        return [json.loads(line) for line in path.read_text(encoding="utf-8", errors="strict").splitlines()] if path.exists() else []

    def assert_owner(self, checkout):
        root = self.root / "build" / checkout
        owner = json.loads((root / ".rmlui-owner.json").read_bytes())
        expected = {key: M.Specification.load(pin).delivery for key, pin in M.PINS.items()}
        wrapper = self.root / checkout / "tools/ci/rmlui_source.py"
        for delivery in expected.values():
            delivery["wrapper_sha256"] = M.digest(wrapper.read_bytes())
        self.assertEqual(owner["delivery"], expected)
        self.assertEqual(owner["root"], str(M.canonical(root)))
        self.assertEqual(set(p.name for p in root.iterdir()), {".rmlui-owner.json"})
        return owner["delivery"]["rmlui"]

    def test_distinct_revisions_initialize_with_their_own_helpers(self):
        result = self.run_workflow()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        base = self.assert_owner("base")
        head = self.assert_owner("head")
        self.assertNotEqual(base["wrapper_sha256"], head["wrapper_sha256"])
        self.assertEqual([args[:4] for args in self.calls()],
                         [["-S", "base", "-B", "build/base"], ["-S", "head", "-B", "build/head"]])

    def test_legacy_base_is_not_enrolled_and_head_keeps_its_own_helper(self):
        self.base_helper.unlink()
        result = self.run_workflow()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.root / "build/base").exists())
        self.assert_owner("head")
        self.assertEqual([args[:4] for args in self.calls()],
                         [["-S", "base", "-B", "build/base"], ["-S", "head", "-B", "build/head"]])

    @staticmethod
    def foreign_fixture_path(build):
        # Native enumeration appends a backslash even when the parent uses slashes.
        separator = chr(92) if os.name == "nt" else "/"
        return type(build)(str(build) + separator + "foreign")

    def foreign_file_snapshot(self, build, foreign):
        # Directory enumeration may choose another Windows namespace spelling.
        # Bind the exact leaf and inode independently, never compare spellings.
        root_info = os.lstat(build)
        self.assertTrue(M.ordinary(root_info, True))
        with os.scandir(build) as entries:
            entry = next(entries, None)
            self.assertIsNotNone(entry)
            self.assertEqual(entry.name, foreign.name)
            self.assertIsNone(next(entries, None))
        before = os.lstat(foreign)
        self.assertTrue(M.ordinary(before))
        self.assertEqual(before.st_nlink, 1)
        fd = os.open(foreign, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) |
                     getattr(os, "O_NOFOLLOW", 0))
        with os.fdopen(fd, "rb") as stream:
            opened = os.fstat(stream.fileno())
            self.assertTrue(M.ordinary(opened))
            self.assertEqual(opened.st_nlink, 1)
            self.assertEqual((opened.st_dev, opened.st_ino), (before.st_dev, before.st_ino))
            # Nine bytes bound the read and detect trailing fixture data.
            payload = stream.read(9)
            self.assertEqual(payload, b"preserve")
            after = os.lstat(foreign)
            self.assertTrue(M.ordinary(after))
            self.assertEqual(after.st_nlink, 1)
            self.assertEqual((after.st_dev, after.st_ino), (before.st_dev, before.st_ino))
        return (root_info.st_dev, root_info.st_ino, entry.name,
                before.st_dev, before.st_ino, before.st_mode, before.st_nlink, payload)

    def test_foreign_fixture_path_matches_native_enumeration_spelling(self):
        class SlashPath(str):
            def __truediv__(self, child):
                return type(self)(str(self) + "/" + child)
        for platform, separator in (("nt", chr(92)), ("posix", "/")):
            with self.subTest(platform=platform), mock.patch.object(os, "name", platform):
                path = self.foreign_fixture_path(SlashPath("D:/fixture/build/base"))
                self.assertEqual(path, "D:/fixture/build/base" + separator + "foreign")
        build = self.root / "foreign-check"
        build.mkdir()
        foreign = self.foreign_fixture_path(build)
        foreign.write_bytes(b"preserve")
        snapshot = self.foreign_file_snapshot(build, foreign)
        self.assertEqual(snapshot, self.foreign_file_snapshot(build, foreign))
        self.assertEqual(foreign.read_bytes(), b"preserve")

    def test_foreign_file_oracle_refuses_namespace_identity_type_links_and_bytes_changes(self):
        build = self.root / "oracle"
        build.mkdir()
        foreign = build / "foreign"
        foreign.write_bytes(b"preserve")
        snapshot = self.foreign_file_snapshot(build, foreign)
        # Overwriting this inode must fail even when every identity field matches.
        foreign.write_bytes(b"modified")
        try:
            with self.assertRaises(AssertionError):
                self.foreign_file_snapshot(build, foreign)
        finally:
            foreign.write_bytes(b"preserve")
        self.assertEqual(self.foreign_file_snapshot(build, foreign), snapshot)
        for mutation in ("rename", "extra", "replace", "directory", "link", "bytes"):
            with self.subTest(mutation=mutation):
                backup = build / "backup"
                foreign.rename(backup)
                try:
                    if mutation == "directory":
                        foreign.mkdir()
                    elif mutation == "link":
                        os.link(backup, foreign)
                    elif mutation != "rename":
                        foreign.write_bytes(b"modified" if mutation == "bytes" else b"preserve")
                    if mutation not in ("rename", "extra", "link"):
                        # Keep the old inode alive outside enumeration, preventing reuse.
                        backup.rename(self.root / "backup")
                    with self.assertRaises(AssertionError):
                        self.assertEqual(self.foreign_file_snapshot(build, foreign), snapshot)
                finally:
                    if foreign.is_dir():
                        foreign.rmdir()
                    elif os.path.lexists(foreign):
                        foreign.unlink()
                    (backup if backup.exists() else self.root / "backup").rename(foreign)
                self.assertEqual(self.foreign_file_snapshot(build, foreign), snapshot)

    def test_base_initialization_refusals_stop_before_configure(self):
        manifest = self.root / "base/vendor/rmlui/rmlui-6.1-source.json"
        original = manifest.read_bytes()
        for data in (None, b"{", b"{}"):
            with self.subTest(manifest=data):
                if data is None:
                    manifest.unlink()
                else:
                    manifest.write_bytes(data)
                try:
                    result = self.run_workflow()
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(self.calls(), [])
                    self.assertFalse((self.root / "build").exists())
                finally:
                    manifest.write_bytes(original)
        build = self.root / "build/base"
        build.mkdir(parents=True)
        foreign = self.foreign_fixture_path(build)
        foreign.write_bytes(b"preserve")
        snapshot = self.foreign_file_snapshot(build, foreign)
        result = self.run_workflow()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.calls(), [])
        self.assertEqual(self.foreign_file_snapshot(build, foreign), snapshot)
        self.assertEqual(foreign.read_bytes(), b"preserve")
        self.assertFalse((self.root / "build/head").exists())


class BootstrapInterpreterBinding(unittest.TestCase):
    def test_validated_interpreter_is_normalized_before_every_helper_command(self):
        cmake = (ROOT / "cmake/rmlui_source.cmake").read_text(encoding="utf-8", errors="strict")
        cmake = re.sub(r'(?m)#.*$', '', cmake)
        self.assertIn(
            'if(NOT IS_ABSOLUTE "${Python3_EXECUTABLE}" OR NOT EXISTS "${Python3_EXECUTABLE}")\n'
            '  message(FATAL_ERROR "RmlUi requires an absolute bootstrap Python3_EXECUTABLE")\n'
            'endif()\n'
            'file(TO_CMAKE_PATH "${Python3_EXECUTABLE}" _rmlui_python)\n', cmake)
        commands = re.findall(r'execute_process\(COMMAND\s+([^\n]+)', cmake)
        self.assertEqual(commands, ['"${_rmlui_python}" -I -B "${_rmlui_helper}"'] * 3)
        self.assertIn('DOWNLOAD_COMMAND ""', cmake)
        self.assertLess(cmake.index('file(TO_CMAKE_PATH'), cmake.index('execute_process('))

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="rmlui-interpreter-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name).resolve(strict=True)
        for name in ("cmake/rmlui_source.cmake", *SOURCE_INPUTS):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes((ROOT / name).read_bytes())
        (self.root / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.20)\n'
            'project(InterpreterBoundary LANGUAGES NONE)\n'
            'include(FetchContent)\n'
            'set(FETCHCONTENT_FULLY_DISCONNECTED ON)\n'
            'include("${CMAKE_SOURCE_DIR}/cmake/rmlui_source.cmake")\n', encoding="utf-8")

    def initialize(self, build):
        result = subprocess.run([sys.executable, "-I", "-B", str(self.root / "tools/ci/rmlui_source.py"),
                                 "init", "--root", str(build)], capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return (build / ".rmlui-owner.json").read_bytes()

    def configure(self, build, executable):
        args = ["cmake", "-S", str(self.root), "-B", str(build), "-G", "Ninja"]
        if executable is not None:
            args.append("-DPython3_EXECUTABLE=" + executable)
        return subprocess.run(args, capture_output=True, text=True, encoding="utf-8", check=False)

    def test_ucrt_workflow_binds_bootstrap_interpreter_at_real_cmake_boundary(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        marker = "      - name: Prepare fresh RmlUi build root\n        shell: msys2 {0}\n"
        section = workflow.split(marker, 1)[1]
        initializer = textwrap.dedent(section.split("run: |\n", 1)[1]
                                      .split("      - name: Configure", 1)[0])
        self.assertEqual(initializer.splitlines(), [
            'CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"',
            '"$CI_PYTHON_BASH" -I -B tools/ci/rmlui_source.py init --root build/release',
        ])
        self.assertIn("CI_PYTHON_EXECUTABLE: ${{ steps.python.outputs.python-path }}",
                      section.split("      - name: Configure", 1)[0])
        configure = " ".join(textwrap.dedent(section.split("run: >-\n", 1)[1]
                                             .split("\n      - name:", 1)[0]).splitlines())
        # Model an independent discovery candidate through the preset. The real
        # workflow must replace it with the bootstrap's actual executable.
        (self.root / "CMakePresets.json").write_text(json.dumps({
            "version": 2, "configurePresets": [{"name": "release", "generator": "Ninja",
                "binaryDir": "${sourceDir}/build/release", "cacheVariables": {
                    "Python3_EXECUTABLE": str(self.root / "unselected-python")}}]}), encoding="utf-8")
        sys.path.insert(0, str(MODULE_PATH.parent))
        from ci_shell import bash_executable
        script = ('python3() { "$FIXTURE_PYTHON" "$@"; }\n'
                  'cygpath() { printf \'%s\\n\' "$2"; }\n' + initializer + "\n" + configure)
        result = subprocess.run([bash_executable(), "-e", "-o", "pipefail", "-c", script],
                                cwd=self.root, capture_output=True, text=True, encoding="utf-8", check=False,
                                env=dict(os.environ, FIXTURE_PYTHON=Path(sys.executable).as_posix(),
                                         CI_PYTHON_EXECUTABLE=Path(sys.executable).as_posix()))
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0)
        # Stop at the real helper's disconnected-delivery refusal: no project,
        # compiler, download, generated native target or upstream CMake runs.
        self.assertIn("fully disconnected source unavailable", output)
        self.assertNotIn("workspace ownership root mismatch", output)
        build = self.root / "build/release"
        owner = (build / ".rmlui-owner.json").read_bytes()
        again = self.configure(build, sys.executable)
        self.assertIn("fully disconnected source unavailable", again.stdout + again.stderr)
        self.assertEqual((build / ".rmlui-owner.json").read_bytes(), owner)
        self.assertFalse((build / ".rmlui-ready.json").exists())

    @staticmethod
    def mixed_writer_program():
        return textwrap.dedent("""\
            import importlib.util
            import os
            from pathlib import Path
            import sys
            loader = importlib.util.spec_from_file_location("source", sys.argv[1])
            module = importlib.util.module_from_spec(loader)
            loader.loader.exec_module(module)
            root = Path(sys.argv[2])
            canonical = module.canonical
            class WriterPath(type(root)):
                def __str__(self):
                    value = super().__str__()
                    if value == str(root):
                        return value + "/"
                    return value
            def writer_canonical(raw):
                path = canonical(raw)
                return WriterPath(path) if path == root else path
            module.canonical = writer_canonical
            raise SystemExit(module.main(["init", "--root", str(root)]))
            """)

    def test_mixed_writer_fixture_spelling_is_distinct_for_native_slash_paths(self):
        root = self.root / "build"
        root.mkdir()
        program = ast.parse(self.mixed_writer_program())
        definition = next(node for node in program.body
                          if isinstance(node, ast.ClassDef) and node.name == "WriterPath")
        namespace = {"root": root, "os": os}
        exec(compile(ast.Module(body=[definition], type_ignores=[]), "<writer-fixture>", "exec"), namespace)
        path = namespace["WriterPath"](root)
        for platform in ("nt", "posix"):
            with self.subTest(platform=platform):
                with mock.patch.object(os, "name", platform):
                    alternate = str(path)
                self.assertNotEqual(alternate, str(root))
                self.assertTrue(os.path.samefile(root, alternate))

    def test_mixed_writer_fixture_refuses_at_bootstrap_preflight_without_mutation(self):
        build = self.root / "build"
        helper = str(self.root / "tools/ci/dependency_source.py")
        initialized = subprocess.run([sys.executable, "-I", "-B", "-c", self.mixed_writer_program(),
                                      helper, str(build)], capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(initialized.returncode, 0, initialized.stdout + initialized.stderr)
        owner = (build / ".rmlui-owner.json").read_bytes()
        self.assertNotEqual(json.loads(owner)["root"], str(build))
        self.assertTrue(os.path.samefile(json.loads(owner)["root"], build))
        refused = subprocess.run([sys.executable, "-I", "-B", helper, "preflight", "--root", str(build)],
                                 capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("workspace ownership root mismatch", refused.stdout + refused.stderr)
        self.assertEqual((build / ".rmlui-owner.json").read_bytes(), owner)
        self.assertFalse((build / ".rmlui-ready.json").exists())
        self.assertFalse((build / ".rmlui-admission").exists())

    def test_mixed_writer_spelling_refuses_at_real_cmake_reader_without_mutation(self):
        build = self.root / "build"
        # Keep the same path with a distinct trailing-separator serialization.
        # The unmodified reader still runs through LANGUAGES NONE.
        writer = self.mixed_writer_program()
        initialized = subprocess.run([sys.executable, "-I", "-B", "-c", writer,
                                      str(self.root / "tools/ci/dependency_source.py"), str(build)],
                                     capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(initialized.returncode, 0, initialized.stdout + initialized.stderr)
        owner = (build / ".rmlui-owner.json").read_bytes()
        self.assertNotEqual(json.loads(owner)["root"], str(build))
        refused = self.configure(build, sys.executable)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("workspace ownership root mismatch", refused.stdout + refused.stderr)
        self.assertEqual((build / ".rmlui-owner.json").read_bytes(), owner)
        self.assertFalse((build / ".rmlui-ready.json").exists())
        self.assertFalse((build / ".rmlui-admission").exists())

    def test_empty_relative_and_missing_interpreter_bindings_refuse_before_helper(self):
        for index, executable in enumerate((None, "", "python3", str(self.root / "missing-python"))):
            with self.subTest(executable=executable):
                build = self.root / ("build-" + str(index))
                owner = self.initialize(build)
                result = self.configure(build, executable)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("RmlUi requires an absolute bootstrap Python3_EXECUTABLE",
                              result.stdout + result.stderr)
                self.assertEqual((build / ".rmlui-owner.json").read_bytes(), owner)
                self.assertFalse((build / ".rmlui-ready.json").exists())

    def test_all_current_configure_callers_bind_the_bootstrap_interpreter(self):
        for name in ("ci.yml", "windows-build.yml", "asan.yml", "performance.yml", "release.yml"):
            source = (ROOT / ".github/workflows" / name).read_text(encoding="utf-8")
            calls = [line for line in source.splitlines() if "cmake " in line and (
                re.search(r"cmake --preset (?:release|perf|debug-asan|profile)\b", line)
                or (" -S " in line and " -B build/" in line))]
            self.assertTrue(calls, name)
            for call in calls:
                with self.subTest(path=name, call=call):
                    self.assertIn("-DPython3_EXECUTABLE=", call)
                    if '"-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE"' in call or '"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"' in call:
                        step = source[:source.index(call)].rsplit("      - name:", 1)[1]
                        self.assertIn("CI_PYTHON_EXECUTABLE: ${{ steps.python.outputs.python-path }}", step)
                        self.assertRegex(source, r"python-version: ['\"]3\.14\.8['\"]")
                        self.assertEqual(call.count("-DPython3_EXECUTABLE="), 1)
                    else:
                        self.assertIn("-I -B -c 'import sys; print(sys.executable)'", call)
        for name in ("README.md", "CONTRIBUTING.md", "docs/development.md", "docs/index.md",
                     "docs/static-morph-assets.md", "docs/performance.md", "docs/known-limitations.md",
                     "docs/static-preview.md", "docs/dependency-source.md", "docs/ci/local-checks.md",
                     "tools/ci/ucrt_attribution.sh", "tools/gates/run-coverage.ps1",
                     "tools/gates/validate-engine-frontier.ps1"):
            loader = importlib.util.spec_from_file_location("binding_paths", ROOT / "tools/ci/ci_paths.py")
            paths = importlib.util.module_from_spec(loader)
            loader.loader.exec_module(paths)
            self.assertTrue(paths.needs_python(name), name)
            source = (ROOT / name).read_text(encoding="utf-8")
            calls = re.findall(r"(?m)^.*cmake (?:--preset (?:[a-z-]+|\$parityPreset)|"
                               r"-B build/debug-fresh --preset debug).*$", source)
            calls = [call for call in calls if not call.lstrip().startswith(('throw ', 'return ', '#'))]
            self.assertTrue(calls, name)
            for call in calls:
                with self.subTest(path=name, call=call):
                    self.assertIn("-DPython3_EXECUTABLE=", call)


class HostedConfigurationContracts(unittest.TestCase):
    def test_git_proxy_spellings_preserve_transport_environment_without_git_injection(self):
        source = ROOT / "synthetic-source"
        executable = ROOT / "synthetic-bin" / "git"
        base = {"Path": str(executable.parent), "SystemRoot": "system-root",
                "ComSpec": "command-shell", "PathExt": ".EXE", "Temp": "temp",
                "Tmp": "tmp", "TmpDir": "tmpdir"}
        inherited = {key: "inherited-control" for key in (
            "HOME", "XDG_CONFIG_HOME", "GIT_CONFIG", "GIT_CONFIG_COUNT",
            "GIT_CONFIG_KEY_0", "GIT_CONFIG_VALUE_0", "GIT_CONFIG_PARAMETERS",
            "GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE",
            "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
            "GIT_EXEC_PATH", "GIT_TEMPLATE_DIR", "GIT_SSH_COMMAND", "GIT_PROXY_COMMAND",
            "GIT_ASKPASS", "SSH_ASKPASS", "GIT_CONFIG_NOSYSTEM", "GIT_CONFIG_GLOBAL",
            "GIT_CONFIG_SYSTEM", "GIT_ATTR_NOSYSTEM", "GIT_NO_REPLACE_OBJECTS",
            "GIT_OPTIONAL_LOCKS", "GIT_TERMINAL_PROMPT", "GIT_CONFIG_SYSTEM_EXTRA",
            "https_proxy_extra", "core.hooksPath", "filter.fixture.clean", "credential.helper")}
        forced = {"GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": os.devnull,
                  "GIT_CONFIG_SYSTEM": os.devnull, "GIT_ATTR_NOSYSTEM": "1",
                  "GIT_NO_REPLACE_OBJECTS": "1", "GIT_OPTIONAL_LOCKS": "0",
                  "GIT_TERMINAL_PROMPT": "0"}
        proxies = {key: "http://proxy.invalid:8123" for key in (
            "http_proxy", "HTTP_PROXY", "Http_Proxy", "https_proxy", "HTTPS_PROXY",
            "Https_Proxy", "all_proxy", "ALL_PROXY", "All_Proxy")}
        proxies.update(no_proxy="local.invalid", NO_PROXY="upper.invalid", No_Proxy="")
        expected_argv = [str(executable.resolve()), "-c", "core.autocrlf=false",
                         "-c", "core.safecrlf=false", "-c", "core.hooksPath=" + os.devnull,
                         "-c", "core.fsmonitor=false", "-c", "protocol.file.allow=never",
                         "-c", "maintenance.auto=false", "-c", "gc.auto=0",
                         "-c", "core.longpaths=true", "-C", str(source), "fetch", "--depth=1", "https://source.invalid", "revision"]
        output = b"captured-output"
        for proxy_environment in ({}, proxies):
            for payload in (None, b"request-bytes"):
                with self.subTest(proxies=bool(proxy_environment), payload=payload):
                    # A plain synthetic mapping also models original spellings on
                    # hosts whose native environment mapping folds key casing.
                    environment = dict(base, **inherited, **proxy_environment)
                    with mock.patch.object(M.os, "environ", environment), \
                            mock.patch.object(M.shutil, "which", return_value=str(executable)) as which, \
                            mock.patch.object(M, "run_command", return_value=output) as command, \
                            mock.patch.object(M.subprocess, "Popen", side_effect=AssertionError("unexpected process")):
                        result = M.git(source, "fetch", "--depth=1", "https://source.invalid", "revision",
                                       input_bytes=payload)
                    self.assertIs(result, output)
                    which.assert_called_once_with("git", path=base["Path"])
                    expected = {key.upper(): value for key, value in base.items()}
                    expected.update(forced)
                    expected.update(proxy_environment)
                    command.assert_called_once_with(source, expected_argv, expected, payload,
                                                    cancellation=None, pin=M.RMLUI)

    def test_dependency_configuration_keeps_the_original_shared_option_order(self):
        vendor = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8", errors="strict")
        module = (ROOT / "cmake/rmlui_source.cmake").read_text(encoding="utf-8", errors="strict")
        calls = re.findall(r'^FetchContent_MakeAvailable\(([^)]*)\)|'
                           r'^include\("\$\{CMAKE_CURRENT_LIST_DIR\}/../cmake/rmlui_source.cmake"\)',
                           vendor, re.MULTILINE)
        # The owned hook verifies the full source before configuring RmlUi.
        self.assertEqual(module.count('add_subdirectory("${rmlui_SOURCE_DIR}" "${rmlui_BINARY_DIR}")'), 1)
        self.assertLess(module.index("verify --root"), module.index("add_subdirectory("))
        order = []
        for arguments in calls:
            order.extend(arguments.split() if arguments else ["RmlUi"])
        self.assertEqual(order, ["freetype", "EnTT", "glm", "glfw", "glad", "nlohmann_json",
                                 "JoltPhysics", "RmlUi", "soil2", "miniaudio", "meshoptimizer",
                                 "luau", "spdlog", "imgui_src", "stb",
                                 "googletest", "lz4_upstream"])
        self.assertNotIn("BUILD_SHARED_LIBS", vendor + module)

    def test_fresh_fixture_paths_are_resolved_before_strict_workspace_validation(self):
        with tempfile.TemporaryDirectory(prefix="rmlui-fixture-path-") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "alias").mkdir()
            alias = str(root / "alias" / "..")
            with self.assertRaises(M.Refusal):
                M.canonical(alias)
            # This spelling models an aliased TEMP without symlink privileges.
            # Each fixture still allocates its own fresh directory underneath it.
            allocate = tempfile.mkdtemp
            def allocate_alias(*args, **kwargs):
                allocated = Path(allocate(*args, **kwargs))
                return str(allocated.parent / "alias" / ".." / allocated.name)
            with mock.patch.object(tempfile, "tempdir", str(root)), \
                    mock.patch.object(tempfile, "mkdtemp", side_effect=allocate_alias):
                refusal = DeliveryRefusals()
                try:
                    refusal.setUp()
                    self.assertEqual(refusal.w.root, refusal.w.root.resolve())
                    refusal.w.initialize()
                    refusal.w.preflight(False)
                finally:
                    refusal.doCleanups()

    def test_paired_fixture_resolves_its_fresh_allocation_before_workflow(self):
        with tempfile.TemporaryDirectory(prefix="rmlui-paired-path-") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "alias").mkdir()
            allocate = tempfile.mkdtemp
            def allocate_alias(*args, **kwargs):
                allocated = Path(allocate(*args, **kwargs))
                return str(allocated.parent / "alias" / ".." / allocated.name)
            with mock.patch.object(tempfile, "tempdir", str(root)), \
                    mock.patch.object(tempfile, "mkdtemp", side_effect=allocate_alias):
                paired = PairedWorkflowInitialization()
                try:
                    paired.setUp()
                    self.assertEqual(paired.root, M.canonical(paired.root))
                    result = paired.run_workflow()
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    paired.assert_owner("base")
                    paired.assert_owner("head")
                finally:
                    paired.doCleanups()

    def test_full_source_fixture_resolves_its_fresh_allocation_before_workspace(self):
        class BoundaryReached(Exception):
            pass

        class Fixture(SourceFiles):
            pass

        with tempfile.TemporaryDirectory(prefix="rmlui-source-path-") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "alias").mkdir()
            allocate = tempfile.mkdtemp
            def allocate_alias(*args, **kwargs):
                allocated = Path(allocate(*args, **kwargs))
                return str(allocated.parent / "alias" / ".." / allocated.name)
            with mock.patch.object(tempfile, "tempdir", str(root)), \
                    mock.patch.object(tempfile, "mkdtemp", side_effect=allocate_alias), \
                    mock.patch.object(M.Workspace, "initialize", side_effect=BoundaryReached):
                try:
                    with self.assertRaises(BoundaryReached):
                        Fixture.setUpClass()
                    self.assertEqual(Fixture.directory, M.canonical(Fixture.directory))
                finally:
                    if "directory" in Fixture.__dict__ and Fixture.directory.exists():
                        remove_source_fixture(Fixture.directory, Fixture.directory_identity,
                                              (Fixture.workspace.stage, Fixture.workspace.source))


class OwnedCommandLifetime(unittest.TestCase):
    def setUp(self):
        self.command_threads = []
        self.test_jobs = []
        self.test_processes = []
        self.custody_lock = threading.Lock()
        self.custody_stopping = False
        self.custody_closed = False
        self.launched = []
        self.directory = tempfile.mkdtemp(prefix="rmlui-process-")
        self.root = Path(self.directory).resolve(strict=True)
        self.fixture_identity = file_identity(self.root)
        self.addCleanup(self.retire_command_fixture)
        self.addCleanup(self.stop_sessions)
        self.script = self.root / "command.py"
        self.script.write_text(fixture_script("""\
            import os
            from pathlib import Path
            import subprocess
            import sys
            import time
            root = Path(sys.argv[1])
            mode = sys.argv[2]
            if mode == "child":
                mode = sys.argv[3]
                (root / "child.pid").write_text(str(os.getpid()), encoding="ascii")
                with (root / "work").open("ab", buffering=0) as work:
                    if mode == "storage":
                        entries = root / "entries"
                        (entries / "8192").touch()
                        (root / "entries-complete").touch()
                    while True:
                        work.write(b"x")
                        if mode == "output":
                            try:
                                os.write(1, b"x" * 65536)
                            except OSError:
                                mode = "closed-output"
                        time.sleep(0.005)
            elif mode in ("storage", "output", "exited", "input"):
                subprocess.Popen([sys.executable, "-I", "-B", __file__, str(root), "child", mode])
                limit = time.monotonic() + FIXTURE_GUARD
                while not (root / "work").exists():
                    if time.monotonic() > limit:
                        raise RuntimeError("child did not start")
                    time.sleep(0.005)
                if mode in ("exited", "input"):
                    sys.exit(0)
                time.sleep(FIXTURE_GUARD)
            elif mode == "startup":
                with (root / "work").open("ab", buffering=0) as work:
                    while True:
                        work.write(b"x")
                        time.sleep(0.005)
            elif mode == "broken-input":
                os.close(0)
                (root / "closed").touch()
                time.sleep(0.2)
            elif mode == "nonzero":
                sys.exit(7)
            else:
                os.write(1, "strict utf8: ö\\n".encode("utf-8"))
            """), encoding="utf-8")
        self.launched = []
        self.process = subprocess.Popen
        if os.name == "posix":
            class RetainedProcess(subprocess.Popen):
                # Keep the private session leader unreaped until test cleanup,
                # including when exercising the old direct-parent-only code.
                def poll(self):
                    info = os.waitid(os.P_PID, self.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
                    if info is None or info.si_pid != self.pid:
                        return None
                    return info.si_status if info.si_code == os.CLD_EXITED else -info.si_status
                def wait(self, timeout=None):
                    deadline = None if timeout is None else time.monotonic() + timeout
                    while True:
                        status = self.poll()
                        if status is not None:
                            self.returncode = status
                            return status
                        if deadline is not None and time.monotonic() >= deadline:
                            raise subprocess.TimeoutExpired(self.args, timeout)
                        time.sleep(0.005)
            self.process = RetainedProcess
        process_factory = self.process
        def retained_process(argv, **kwargs):
            self.assertTrue(self.custody_lock.acquire(timeout=HANG_GUARD), "launch custody deadline exceeded")
            try:
                self.assertFalse(self.custody_stopping, "test process custody is closing")
                if os.name == "nt" and "--contained-git" in argv:
                    name = argv[argv.index("--contained-git") + 1]
                    # Retain query/termination custody before the bootstrap can run.
                    # This handle belongs only to the test; production stays real.
                    job = M.WindowsJob(name, existing=True)
                    handle = job.api.OpenJobObjectW(0x0004 | 0x0008, False, name)
                    if not handle:
                        error = job.ctypes.WinError(job.ctypes.get_last_error())
                        job.close()
                        raise error
                    job.close()
                    job.handle = handle
                    self.test_jobs.append(job)
                process = process_factory(argv, **kwargs)
                # Sibling refusal fixtures replace these methods. Retain the
                # actual methods before returning the process to any caller.
                self.test_processes.append((process, process.kill, process.wait))
                return process
            finally:
                self.custody_lock.release()
        self.process = retained_process
        self.real_popen = subprocess.Popen

    def retire_command_fixture(self):
        self.assertTrue(self.custody_closed, "fixture shutdown remains unverified")
        self.assertEqual(file_identity(self.root), self.fixture_identity)
        shutil.rmtree(self.root)

    def stop_command_tree(self):
        self.assertTrue(self.custody_lock.acquire(timeout=HANG_GUARD), "shutdown custody deadline exceeded")
        try:
            self.custody_stopping = True
            processes, jobs = tuple(self.test_processes), tuple(self.test_jobs)
        finally:
            self.custody_lock.release()
        if os.name == "nt":
            # A live bootstrap may not have enrolled yet. Observe its death
            # before terminating and observing the exact retained job empty.
            for process, kill, wait in processes:
                kill()
                wait(timeout=HANG_GUARD)
            for job in jobs:
                job.terminate()
                job.wait_empty()
        else:
            import signal
            for process, kill, wait in processes:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass

    def stop_sessions(self):
        self.stop_command_tree()
        for thread in self.command_threads:
            thread.join(HANG_GUARD)
            self.assertFalse(thread.is_alive(), "owned command cleanup did not join")
        for job in self.test_jobs:
            job.close()
        self.test_jobs.clear()

        if os.name == "posix":
            import signal
            for process in self.launched:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            for process in self.launched:
                deadline = time.monotonic() + HANG_GUARD
                try:
                    while True:
                        waited, status = os.waitpid(process.pid, os.WNOHANG)
                        if waited:
                            process.returncode = os.waitstatus_to_exitcode(status)
                            break
                        if time.monotonic() >= deadline:
                            raise AssertionError("test session cleanup deadline exceeded")
                        time.sleep(0.005)
                except ChildProcessError:
                    pass
            self.launched.clear()
        self.custody_closed = True

    def command_diagnostics(self, thread):
        # One snapshot, 16 frames, four retained launch records and three known
        # fixture paths only. Never inspect locals, scan storage or poll/wait children.
        frame = sys._current_frames().get(thread.ident)
        stack = []
        for _ in range(16):
            if frame is None:
                break
            stack.append(dict(file=Path(frame.f_code.co_filename).name,
                              function=frame.f_code.co_name, line=frame.f_lineno))
            frame = frame.f_back
        details = dict(stack=stack, stack_truncated=frame is not None,
                       launches=[dict(pid=p.pid, returncode=p.returncode) for p in self.launched[-4:]])
        del frame
        for name in ("work", "child.pid", "entries-complete"):
            try:
                info = os.lstat(self.root / name)
                details[name] = dict(size=info.st_size, mode=info.st_mode)
                if name == "child.pid":
                    details[name]["pid"] = int(M.read_file(self.root / name, 32))
            except (OSError, ValueError) as error:
                details[name] = dict(unavailable=type(error).__name__)
        return details

    def command(self, mode, input_bytes=None):
        with M.CommandCancellation() as cancellation:
            return self.owned_command(mode, input_bytes, cancellation)

    def owned_command(self, mode, input_bytes, cancellation):
        if mode == "storage":
            # The real 8192-entry limit stays unchanged. Prepare the fixed bulk
            # input before timing shutdown; the live descendant adds the last
            # entry and retains stdout before the first production scan.
            entries = self.root / "entries"
            entries.mkdir()
            for index in range(8192):
                (entries / str(index)).touch()
        ready = threading.Event()
        def launch(argv, **kwargs):
            actual = [sys.executable, "-I", "-B", str(self.script), str(self.root), mode]
            if "--contained-git" in argv:
                offset = argv.index("--contained-git") + 2
                actual = argv[:offset] + actual
            # Test custody also contains a reverted implementation's leaked
            # children, so demonstrating the old hang cannot strand a writer.
            if os.name == "posix":
                kwargs["start_new_session"] = True
            result = self.process(actual, **kwargs)
            self.launched.append(result)
            if mode in ("input", "broken-input") and os.name == "posix":
                import fcntl
                if hasattr(fcntl, "F_SETPIPE_SZ"):
                    fcntl.fcntl(result.stdin.fileno(), fcntl.F_SETPIPE_SZ, 4096)
            if mode == "broken-input":
                deadline = time.monotonic() + HANG_GUARD
                while not (self.root / "closed").exists():
                    if time.monotonic() > deadline:
                        raise AssertionError("input closure not reached")
                    time.sleep(0.005)
            if mode == "storage":
                deadline = time.monotonic() + HANG_GUARD
                while not (self.root / "entries-complete").exists():
                    if time.monotonic() >= deadline:
                        raise AssertionError("storage descendant did not become ready")
                    time.sleep(0.005)
            ready.set()
            return result
        result, errors = [], []
        def run():
            try:
                with mock.patch.object(M.subprocess, "Popen", side_effect=launch):
                    result.append(M.git(self.root, "--version", input_bytes=input_bytes,
                                        cancellation=cancellation))
            except BaseException as error:
                errors.append(error)
            finally:
                # Launch refusals also release the caller to inspect errors.
                ready.set()
        thread = threading.Thread(target=run, daemon=True)
        self.command_threads.append(thread)
        thread.start()
        try:
            launched = ready.wait(LAUNCH_READY_GUARD)
            if launched:
                thread.join(COMMAND_RETURN_GUARD)
            if thread.is_alive():
                print("owned command deadline: " + json.dumps(self.command_diagnostics(thread),
                                                              sort_keys=True), file=sys.stderr)
            self.assertTrue(launched, "owned command launch did not become ready")
            self.assertFalse(thread.is_alive(), "owned command did not return within its hang guard")
            if errors:
                raise errors[0]
            return result[0]
        finally:
            # Retire the exact tree before releasing any diagnostic barrier
            # through join(). No writer may survive into fixture removal.
            if thread.is_alive():
                self.stop_command_tree()
            thread.join(HANG_GUARD)
            self.assertFalse(thread.is_alive(), "owned command cleanup did not join")

    def assert_child_stopped(self):
        pid = int((self.root / "child.pid").read_text(encoding="ascii"))
        # The descendant has been signalled, but dying takes scheduler time. Wait
        # for the death (bounded) before asserting that no work continues.
        if os.name == "posix":
            if (PROC_ROOT / str(pid) / "stat").exists():
                state = wait_for_process_death(pid, sleep=time.sleep, clock=time.monotonic)
                self.assertIn(state, PROCESS_DEAD_STATES,
                              f"descendant did not stop; descendant still in state {state!r} after {HANG_GUARD} s")
        else:
            import ctypes
            from ctypes import wintypes
            api = ctypes.WinDLL("kernel32", use_last_error=True)
            api.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            api.OpenProcess.restype = wintypes.HANDLE
            api.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
            api.WaitForSingleObject.restype = wintypes.DWORD
            api.CloseHandle.argtypes = [wintypes.HANDLE]
            handle = api.OpenProcess(0x00100000, False, pid)
            if handle:
                try:
                    self.assertEqual(api.WaitForSingleObject(handle, HANG_GUARD * 1000), 0)
                finally:
                    api.CloseHandle(handle)
            else:
                self.assertEqual(ctypes.get_last_error(), 87)
        before = (self.root / "work").stat().st_size
        time.sleep(0.12)
        self.assertEqual(before, (self.root / "work").stat().st_size, "descendant continued work")

    @unittest.skipUnless(os.name == "posix" and Path("/proc/self/stat").exists(), "needs /proc process states")
    def test_descendant_that_exits_after_the_check_starts_is_accepted_as_a_zombie(self):
        # A signalled descendant can still be runnable when the check starts on a
        # loaded host (#1902). Reproduce that without load: the descendant keeps
        # running for a fixed delay, then exits and stays unreaped.
        (self.root / "work").write_bytes(b"x")
        child = subprocess.Popen([sys.executable, "-I", "-B", "-c",
                                  "import sys, time; time.sleep(float(sys.argv[1]))", str(SLOW_EXIT_DELAY)])
        self.addCleanup(child.wait)
        (self.root / "child.pid").write_text(str(child.pid), encoding="ascii")
        self.assert_child_stopped()
        self.assertEqual(read_process_state(child.pid), "Z")

    def test_process_death_poll_returns_a_dead_state_as_soon_as_it_appears(self):
        states = iter(["R", "R", "S", "Z", "R"])
        sleeps = []
        result = wait_for_process_death(1, 5, read_state=lambda pid: next(states),
                                        sleep=sleeps.append, clock=lambda: 0)
        self.assertEqual(result, "Z")
        self.assertEqual(len(sleeps), 3)
        for dead in PROCESS_DEAD_STATES:
            self.assertEqual(wait_for_process_death(1, 5, read_state=lambda pid: dead,
                                                    sleep=sleeps.append, clock=lambda: 0), dead)

    def test_process_death_poll_reports_the_last_live_state_after_its_deadline(self):
        now = [0.0]
        def sleep(seconds):
            now[0] += 1
        states = iter(["R", "S", "S", "R", "R", "R", "R", "R"])
        result = wait_for_process_death(1, 3, read_state=lambda pid: next(states), sleep=sleep,
                                        clock=lambda: now[0])
        self.assertEqual(result, "R")
        self.assertEqual(now[0], 3)

    @unittest.skipUnless(os.name == "posix" and Path("/proc/self/stat").exists(), "needs /proc process states")
    def test_child_stopped_check_fails_with_the_last_state_of_a_live_descendant(self):
        (self.root / "work").write_bytes(b"x")
        (self.root / "child.pid").write_text(str(os.getpid()), encoding="ascii")
        with mock.patch.object(sys.modules[__name__], "wait_for_process_death", return_value="S"), \
                self.assertRaisesRegex(AssertionError, "descendant still in state 'S'"):
            self.assert_child_stopped()


    def pipe_exit_after_empty_read(self, final_output, returncode=0):
        """Synchronize at the real pipe boundary, without replacing run_command."""
        self.script.write_text(fixture_script("""\
            import os
            from pathlib import Path
            import sys
            import time
            root = Path(sys.argv[1])
            (root / "ready").touch()
            deadline = time.monotonic() + FIXTURE_GUARD
            while not (root / "release").exists():
                if time.monotonic() >= deadline:
                    raise RuntimeError("release deadline exceeded")
                time.sleep(0.005)
            os.write(1, bytes.fromhex(sys.argv[2]))
            sys.exit(int(sys.argv[3]))
            """), encoding="utf-8")
        observed = []
        original_read = os.read
        original_available = M.WindowsJob.available
        def wait_until(predicate):
            deadline = time.monotonic() + HANG_GUARD
            while not predicate():
                if time.monotonic() >= deadline:
                    raise AssertionError("pipe synchronization deadline exceeded")
                time.sleep(0.005)
        def launch(argv, **kwargs):
            process = self.process(argv, **kwargs)
            self.launched.append(process)
            wait_until(lambda: (self.root / "ready").exists())
            return process
        def release_after_empty():
            process = self.launched[0]
            self.assertIsNone(process.poll(), "empty read must precede leader exit")
            (self.root / "release").touch()
            # POSIX test poll uses WNOWAIT, preserving the owned session identity.
            wait_until(lambda: process.poll() is not None)
            self.assertEqual(process.poll(), returncode)
            observed.append(True)
        def read(fd, count):
            try:
                return original_read(fd, count)
            except BlockingIOError:
                if not observed and self.launched and fd == self.launched[0].stdout.fileno():
                    release_after_empty()
                raise
        def available(job, stream):
            count = original_available(job, stream)
            if count == 0 and not observed:
                release_after_empty()
            return count
        argv = [sys.executable, "-I", "-B", str(self.script), str(self.root),
                final_output.hex(), str(returncode)]
        try:
            with mock.patch.object(M.subprocess, "Popen", side_effect=launch), \
                    mock.patch.object(M.os, "read", side_effect=read), \
                    mock.patch.object(M.WindowsJob, "available", available):
                return M.run_command(self.root, argv, dict(os.environ))
        finally:
            self.assertEqual(observed, [True], "real empty pipe boundary was not exercised")
            self.assertIsNotNone(self.launched[0].poll())
            self.assertFalse((self.root / "child.pid").exists(), "fixture must have no descendant")

    def drain_pipe_boundary(self, final_output, *, descendant=False, returncode=0,
                            read_error=False, expire=False, close_at_deadline=False):
        """Release real pipe writers only after observing an empty, live pipe."""
        self.script.write_text(fixture_script("""\
            import os
            import subprocess
            import sys
            import threading
            watchdog = threading.Timer(FIXTURE_GUARD, lambda: os._exit(9))
            watchdog.daemon = True
            watchdog.start()
            if os.read(0, 1) != b"x":
                raise RuntimeError("release byte missing")
            if sys.argv[1] == "writer":
                os.write(1, b"tail\\n")
                if sys.argv[2] == "ack":
                    os.close(1)
                    os.write(2, b"closed\\n")
            else:
                os.write(1, bytes.fromhex(sys.argv[2]))
                if sys.argv[1] == "descendant":
                    subprocess.Popen([sys.executable, "-I", "-B", __file__, "writer", sys.argv[4]])
                sys.exit(int(sys.argv[3]))
            """), encoding="utf-8")
        original_read, original_available = os.read, M.WindowsJob.available
        clock = mock.Mock(wraps=time)
        if expire or close_at_deadline:
            clock.monotonic.return_value = 0
        observed = []
        failed_read = False
        def launch(argv, **kwargs):
            kwargs["stdin"] = subprocess.PIPE
            if close_at_deadline:
                kwargs["stderr"] = subprocess.PIPE
            process = self.process(argv, **kwargs)
            self.launched.append(process)
            return process
        def empty_pipe():
            process = self.launched[0]
            if not observed:
                self.assertIsNone(process.poll(), "empty read must precede leader exit")
                self.assertEqual(process.stdin.write(b"x"), 1)
                # The fixture's POSIX wait retains the leader with WNOWAIT.
                self.assertEqual(process.wait(timeout=HANG_GUARD), returncode)
                observed.append("exited")
            elif descendant and observed == ["exited"]:
                if expire:
                    clock.monotonic.return_value = 2
                    observed.append("expired")
                else:
                    self.assertEqual(process.stdin.write(b"x"), 1)
                    if close_at_deadline:
                        clock.monotonic.return_value = 2
                        self.assertEqual(process.stderr.read(7), b"closed\n")
                    observed.append("released")
        def read(fd, count):
            nonlocal failed_read
            if not self.launched or fd != self.launched[0].stdout.fileno():
                return original_read(fd, count)
            if read_error and observed and not failed_read:
                failed_read = True
                raise OSError("controlled drain read failure")
            try:
                # Force multiple reads, including a split UTF-8 sequence.
                return original_read(fd, min(count, 13))
            except BlockingIOError:
                empty_pipe()
                raise
        def available(job, stream):
            count = original_available(job, stream)
            if count == 0:
                empty_pipe()
            return count
        argv = [sys.executable, "-I", "-B", str(self.script),
                "descendant" if descendant else "leader", final_output.hex(), str(returncode),
                "ack" if close_at_deadline else "no"]
        try:
            with mock.patch.object(M.subprocess, "Popen", side_effect=launch), \
                    mock.patch.object(M.os, "read", side_effect=read), \
                    mock.patch.object(M.WindowsJob, "available", available), \
                    mock.patch.object(M, "time", clock):
                result = M.run_command(self.root, argv, dict(os.environ))
                self.assertEqual(observed, ["exited", "released"] if descendant else ["exited"])
                return result
        finally:
            if close_at_deadline and self.launched:
                self.launched[0].stderr.close()
            self.assertTrue(observed and observed[0] == "exited")
            if expire:
                self.assertEqual(observed, ["exited", "expired"])
            self.assertIsNotNone(self.launched[0].poll())

    def test_bounded_drain_preserves_empty_exit_after_live_empty_read(self):
        self.assertEqual(self.drain_pipe_boundary(b""), b"")

    def test_bounded_drain_preserves_final_output_after_live_empty_read(self):
        data = "final utf8: ö\r\n".encode("utf-8")
        self.assertEqual(self.drain_pipe_boundary(data), data)

    def test_bounded_drain_preserves_final_output_and_transient_writer(self):
        data = "final utf8: ö\r\n".encode("utf-8")
        self.assertEqual(self.drain_pipe_boundary(data, descendant=True), data + b"tail\n")

    def test_bounded_drain_preserves_nonzero_refusal_and_final_output(self):
        with self.assertRaisesRegex(M.Refusal, "Git command refused\nfinal failuretail"):
            self.drain_pipe_boundary(b"final failure", descendant=True, returncode=7)

    def test_bounded_drain_rechecks_empty_observation_before_deadline(self):
        self.assertEqual(self.drain_pipe_boundary(b"", descendant=True, close_at_deadline=True), b"tail\n")

    def test_bounded_drain_keeps_output_limit(self):
        with mock.patch.object(M, "OUTPUT_BYTES", 16):
            with self.assertRaisesRegex(M.Refusal, "Git output bound exceeded"):
                self.drain_pipe_boundary(b"x" * 17)

    def test_bounded_drain_accepts_exact_output_limit(self):
        with mock.patch.object(M, "OUTPUT_BYTES", 16):
            self.assertEqual(self.drain_pipe_boundary(b"x" * 16), b"x" * 16)

    def test_bounded_drain_keeps_read_failure(self):
        with self.assertRaisesRegex(OSError, "controlled drain read failure"):
            self.drain_pipe_boundary(b"final output", read_error=True)

    def test_bounded_drain_refuses_writer_at_deadline(self):
        with self.assertRaisesRegex(M.Refusal, "Git descendant retained output"):
            self.drain_pipe_boundary(b"", descendant=True, expire=True)

    def waitid_pipe_boundary(self, final_output=b"", returncode=0, descendant=False):
        if os.name != "posix":
            if descendant:
                return self.command("exited")
            return self.pipe_exit_after_empty_read(final_output, returncode)
        self.script.write_text(fixture_script("""\
            import os
            from pathlib import Path
            import subprocess
            import sys
            import time
            root = Path(sys.argv[1])
            if sys.argv[2] == "child":
                (root / "child.pid").write_text(str(os.getpid()), encoding="ascii")
                # Bound fixture work independently of the parent's cleanup.
                deadline = time.monotonic() + FIXTURE_GUARD
                with (root / "work").open("ab", buffering=0) as work:
                    while time.monotonic() < deadline:
                        work.write(b"x")
                        time.sleep(0.005)
                sys.exit(0)
            if sys.argv[2] == "descendant":
                subprocess.Popen([sys.executable, "-I", "-B", __file__, str(root), "child"])
                deadline = time.monotonic() + FIXTURE_GUARD
                while not (root / "work").exists():
                    if time.monotonic() >= deadline:
                        raise RuntimeError("descendant startup deadline exceeded")
                    time.sleep(0.005)
            (root / "ready").touch()
            deadline = time.monotonic() + FIXTURE_GUARD
            while not (root / "release").exists():
                if time.monotonic() >= deadline:
                    raise RuntimeError("release deadline exceeded")
                time.sleep(0.005)
            os.write(1, bytes.fromhex(sys.argv[3]))
            sys.exit(int(sys.argv[4]))
            """), encoding="utf-8")
        native_waitid, native_killpg = os.waitid, os.killpg
        observed, terminated = [], []
        def wait_until(predicate):
            deadline = time.monotonic() + HANG_GUARD
            while not predicate():
                if time.monotonic() >= deadline:
                    raise AssertionError("waitid boundary deadline exceeded")
                time.sleep(0.005)
        def launch(argv, **kwargs):
            process = self.process(argv, **kwargs)
            self.launched.append(process)
            self.assertEqual(os.getpgid(process.pid), process.pid)
            wait_until(lambda: (self.root / "ready").exists())
            for observation in (None, os.waitid_result((0, 0, 0, 0, 0)),
                                os.waitid_result((process.pid + 1, 0, 0, 0, os.CLD_EXITED))):
                def observe_fixture(kind, pid, options):
                    self.assertEqual((kind, pid, options),
                                     (os.P_PID, process.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT))
                    actual = native_waitid(kind, pid, options)
                    self.assertTrue(actual is None or actual.si_pid == 0)
                    return observation
                with mock.patch.object(M.os, "waitid", side_effect=observe_fixture):
                    self.assertIsNone(process.poll())
            return process
        def observe(kind, pid, options):
            self.assertEqual((kind, pid, options),
                             (os.P_PID, self.launched[0].pid, os.WEXITED | os.WNOHANG | os.WNOWAIT))
            actual = native_waitid(kind, pid, options)
            if terminated:
                return actual
            if actual is None or actual.si_pid == 0:
                if len(observed) < 3:
                    # Inject only while native WNOWAIT proves this exact child
                    # still lives with its output pipe held open by the barrier.
                    self.assertFalse((self.root / "release").exists())
                    observations = (None, os.waitid_result((0, 0, 0, 0, 0)),
                                    os.waitid_result((pid + 1, 0, 0, 0, os.CLD_EXITED)))
                    observed.append(("none", "zero", "foreign")[len(observed)])
                    return observations[len(observed) - 1]
                (self.root / "release").touch()
                def exited():
                    nonlocal actual
                    actual = native_waitid(kind, pid, options)
                    return actual is not None and actual.si_pid == pid
                wait_until(exited)
            self.assertEqual(actual.si_pid, pid)
            if len(observed) == 3:
                observed.append("exact-exit")
            return actual
        def terminate(pid, sig):
            # A native WNOWAIT observation proves the leader is still our
            # unreaped child before signaling only its private process group.
            self.assertEqual(pid, self.launched[0].pid)
            actual = native_waitid(os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
            self.assertTrue(actual is None or actual.si_pid in (0, pid))
            self.assertEqual(os.getpgid(pid), pid)
            terminated.append(pid)
            return native_killpg(pid, sig)
        argv = [sys.executable, "-I", "-B", str(self.script), str(self.root),
                "descendant" if descendant else "leader", final_output.hex(), str(returncode)]
        try:
            with mock.patch.object(M.subprocess, "Popen", side_effect=launch), \
                    mock.patch.object(M.os, "waitid", side_effect=observe), \
                    mock.patch.object(M.os, "killpg", side_effect=terminate), \
                    mock.patch.object(M.os, "waitpid", side_effect=AssertionError("leader reaped before cleanup")):
                return M.run_command(self.root, argv, dict(os.environ))
        finally:
            self.assertEqual(observed, ["none", "zero", "foreign", "exact-exit"])
            self.assertEqual(terminated, [self.launched[0].pid])
            self.assertIsNotNone(self.launched[0].poll())

    def test_waitid_live_observations_preserve_empty_success(self):
        self.assertEqual(self.waitid_pipe_boundary(), b"")

    def test_waitid_live_observations_preserve_final_output(self):
        data = "final utf8: ö\n".encode("utf-8")
        self.assertEqual(self.waitid_pipe_boundary(data), data)

    def test_waitid_exact_exit_preserves_nonzero_refusal(self):
        with self.assertRaisesRegex(M.Refusal, "Git command refused\nfinal failure"):
            self.waitid_pipe_boundary(b"final failure", 7)

    def test_waitid_exact_exit_refuses_descendant_held_pipe(self):
        with self.assertRaisesRegex(M.Refusal, "descendant retained output"):
            self.waitid_pipe_boundary(descendant=True)
        self.assert_child_stopped()

    def test_pipe_exit_after_empty_read_preserves_success(self):
        self.assertEqual(self.pipe_exit_after_empty_read(b""), b"")

    def test_pipe_exit_after_empty_read_preserves_final_output(self):
        data = "final utf8: ö\n".encode("utf-8")
        self.assertEqual(self.pipe_exit_after_empty_read(data), data)

    def test_pipe_exit_after_empty_read_preserves_nonzero_refusal(self):
        with self.assertRaisesRegex(M.Refusal, "Git command refused\nfinal failure"):
            self.pipe_exit_after_empty_read(b"final failure", 7)

    def test_deadline_diagnostics_capture_the_actual_owned_parent_stack(self):
        entered, release = threading.Event(), threading.Event()
        real_inventory, real_join = M.inventory, threading.Thread.join
        def held_inventory(source, **kwargs):
            entered.set()
            if not release.wait(HANG_GUARD):
                raise AssertionError("diagnostic barrier deadline exceeded")
            return real_inventory(source, **kwargs)
        def join(thread, timeout=None):
            if timeout == COMMAND_RETURN_GUARD:
                self.assertTrue(entered.wait(HANG_GUARD))
                return
            release.set()
            return real_join(thread, timeout)
        output = io.StringIO()
        try:
            with mock.patch.object(M, "inventory", side_effect=held_inventory),                     mock.patch.object(threading.Thread, "join", join), contextlib.redirect_stderr(output):
                with self.assertRaisesRegex(AssertionError, "owned command did not return within its hang guard"):
                    self.command("storage")
        finally:
            release.set()
        self.assertIn("owned command deadline: ", output.getvalue())
        details = json.loads(output.getvalue().split("owned command deadline: ", 1)[1])
        self.assertIn("held_inventory", [frame["function"] for frame in details["stack"]])
        self.assertTrue(all(set(frame) == {"file", "function", "line"} for frame in details["stack"]))
        self.assertLessEqual(len(details["stack"]), 16)
        self.assertEqual(details["launches"][0]["pid"], self.launched[0].pid)
        self.assertIn("work", details)
        self.assertIn("entries-complete", details)
        self.assertTrue(all(not thread.is_alive() for thread in self.command_threads))
        self.assertTrue(all(process.poll() is not None for process in self.launched))
        before = (self.root / "work").stat().st_size if (self.root / "work").exists() else None
        time.sleep(0.12)
        self.assertEqual((self.root / "work").stat().st_size if before is not None else None, before)
        self.assertIs(M.subprocess.Popen, self.real_popen)
        retained = tuple(self.test_processes)
        with self.assertRaisesRegex(AssertionError, "custody is closing"):
            self.process([sys.executable, "-I", "-B", "-c", "pass"])
        self.assertEqual(tuple(self.test_processes), retained)
        with self.assertRaisesRegex(AssertionError, "shutdown remains unverified"):
            self.retire_command_fixture()
        self.assertEqual(file_identity(self.root), self.fixture_identity)
        # Final cleanup must use the original methods, including on Windows.
        for process, kill, wait in retained:
            process.kill = mock.Mock(side_effect=AssertionError("replaced kill must not run"))
            process.wait = mock.Mock(side_effect=AssertionError("replaced wait must not run"))
        self.stop_command_tree()

    def test_deadline_diagnostics_refuse_oversized_directory_before_metadata_walk(self):
        lstat, inspected = os.lstat, []
        entries = self.root / "entries"
        def inspect(candidate, *args, **kwargs):
            if Path(candidate).parent == entries:
                inspected.append(Path(candidate))
            return lstat(candidate, *args, **kwargs)
        with mock.patch.object(M.os, "lstat", side_effect=inspect):
            self.test_deadline_diagnostics_capture_the_actual_owned_parent_stack()
        self.assertEqual(inspected, [], "oversized directory delayed command retirement")

    def test_deadline_diagnostics_report_missing_progress_without_waiting(self):
        details = self.command_diagnostics(threading.current_thread())
        self.assertEqual(details["launches"], [])
        with mock.patch.object(sys, "_current_frames", return_value={}):
            absent = self.command_diagnostics(threading.current_thread())
        self.assertEqual(absent["stack"], [])
        self.assertFalse(absent["stack_truncated"])
        def nested(depth):
            if depth:
                return nested(depth - 1)
            return self.command_diagnostics(threading.current_thread())
        truncated = nested(17)
        self.assertEqual(len(truncated["stack"]), 16)
        self.assertTrue(truncated["stack_truncated"])
        for name in ("work", "child.pid", "entries-complete"):
            self.assertEqual(details[name], {"unavailable": "FileNotFoundError"})
        with mock.patch.object(M, "read_file", return_value=b"partial"):
            (self.root / "child.pid").touch()
            self.assertEqual(self.command_diagnostics(threading.current_thread())["child.pid"],
                             {"unavailable": "ValueError"})

    def test_storage_refusal_stops_actual_descendant_and_held_pipe(self):
        with self.assertRaisesRegex(M.Refusal, "entry bound"):
            self.command("storage")
        self.assert_child_stopped()

    def test_storage_setup_precedes_command_wait_and_descendant_is_ready(self):
        real_start, real_join = threading.Thread.start, threading.Thread.join
        observations = []
        def start(thread):
            entries = self.root / "entries"
            count = len(list(entries.iterdir())) if entries.exists() else 0
            observations.append((count, (self.root / "entries-complete").exists()))
            return real_start(thread)
        def join(thread, timeout=None):
            if timeout == COMMAND_RETURN_GUARD:
                observations.append(((self.root / "entries-complete").exists(),
                                     (self.root / "child.pid").exists()))
            return real_join(thread, timeout)
        with mock.patch.object(threading.Thread, "start", start), \
                mock.patch.object(threading.Thread, "join", join):
            with self.assertRaisesRegex(M.Refusal, "entry bound"):
                self.command("storage")
        self.assertEqual(observations, [(8192, False), (True, True)])
        self.assert_child_stopped()

    def test_command_launch_refusal_releases_readiness_and_preserves_error(self):
        with mock.patch.object(self, "process", side_effect=OSError("fixture launch refused")):
            with self.assertRaisesRegex(OSError, "fixture launch refused"):
                self.command("success")
        self.assertTrue(all(not thread.is_alive() for thread in self.command_threads))
        self.assertEqual(self.launched, [])

    def test_storage_readiness_expiry_releases_waiter_and_retires_the_process(self):
        self.script.write_text("import time; time.sleep(20)\n", encoding="utf-8")
        with mock.patch.object(M.time, "monotonic", side_effect=itertools.count(0, 121)):
            with self.assertRaisesRegex(AssertionError, "storage descendant did not become ready"):
                self.command("storage")
        self.stop_sessions()
        self.assertTrue(all(not thread.is_alive() for thread in self.command_threads))
        self.assertTrue(all(process.returncode is not None for process, kill, wait in self.test_processes))

    def test_launch_readiness_deadline_reports_stack_and_joins_the_command(self):
        entered, release, ready = threading.Event(), threading.Event(), threading.Event()
        real_event, real_join = threading.Event, threading.Thread.join
        first = True
        def event():
            nonlocal first
            if first:
                first = False
                return ready
            return real_event()
        def wait(timeout):
            self.assertEqual(timeout, LAUNCH_READY_GUARD)
            self.assertTrue(entered.wait(HANG_GUARD))
            return False
        def held_git(*args, **kwargs):
            entered.set()
            if not release.wait(HANG_GUARD):
                raise AssertionError("launch diagnostic barrier deadline exceeded")
            raise M.Refusal("controlled launch refusal")
        def join(thread, timeout=None):
            release.set()
            return real_join(thread, timeout)
        output = io.StringIO()
        try:
            with mock.patch.object(threading, "Event", side_effect=event), \
                    mock.patch.object(ready, "wait", side_effect=wait), \
                    mock.patch.object(M, "git", side_effect=held_git), \
                    mock.patch.object(threading.Thread, "join", join), contextlib.redirect_stderr(output):
                with self.assertRaisesRegex(AssertionError, "launch did not become ready"):
                    self.command("success")
        finally:
            release.set()
        details = json.loads(output.getvalue().split("owned command deadline: ", 1)[1])
        self.assertIn("held_git", [frame["function"] for frame in details["stack"]])
        self.assertTrue(all(not thread.is_alive() for thread in self.command_threads))

    def test_output_refusal_stops_actual_descendant_and_held_pipe(self):
        with self.assertRaisesRegex(M.Refusal, "output bound"):
            self.command("output")
        self.assert_child_stopped()

    def test_exited_parent_with_descendant_output_refuses_and_stops_work(self):
        with self.assertRaisesRegex(M.Refusal, "descendant retained output"):
            self.command("exited")
        self.assert_child_stopped()

    def test_blocked_input_writer_joins_after_descendant_shutdown(self):
        with self.assertRaises(M.Refusal):
            self.command("input", b"x" * 22655)
        self.assert_child_stopped()

    def test_input_failure_nonzero_success_and_launch_failure_are_bounded(self):
        with self.assertRaises(M.Refusal):
            self.command("broken-input", b"x" * 22655)
        with self.assertRaises(M.Refusal):
            self.command("nonzero")
        self.assertEqual(self.command("success"), "strict utf8: ö\n".encode("utf-8"))
        with mock.patch.object(M.subprocess, "Popen", side_effect=OSError("launch refused")):
            with self.assertRaisesRegex(OSError, "launch refused"):
                M.git(self.root, "--version")

    def test_input_thread_start_failure_terminates_the_already_launched_command(self):
        def launch(argv, **kwargs):
            actual = [sys.executable, "-I", "-B", str(self.script), str(self.root), "startup"]
            if "--contained-git" in argv:
                actual = argv[:argv.index("--contained-git") + 2] + actual
            if os.name == "posix":
                kwargs["start_new_session"] = True
            process = self.process(actual, **kwargs)
            self.launched.append(process)
            deadline = time.monotonic() + HANG_GUARD
            while not (self.root / "work").exists():
                if time.monotonic() >= deadline:
                    raise AssertionError("writer startup fixture did not start")
                time.sleep(0.005)
            return process
        native_start = threading.Thread.start
        def start(thread):
            if thread.daemon:
                raise RuntimeError("thread start refused")
            return native_start(thread)
        with mock.patch.object(M.subprocess, "Popen", side_effect=launch), \
                mock.patch.object(threading.Thread, "start", start):
            with self.assertRaisesRegex(RuntimeError, "thread start refused"):
                M.git(self.root, "--version", input_bytes=b"input")
        before = (self.root / "work").stat().st_size
        time.sleep(0.12)
        self.assertEqual((self.root / "work").stat().st_size, before)
        self.assertIsNotNone(self.launched[0].poll())

    def test_command_deadline_and_excess_input_refuse_without_live_writer(self):
        with mock.patch.object(M.time, "monotonic", side_effect=itertools.count(0, 121)):
            with self.assertRaisesRegex(M.Refusal, "deadline"):
                M.run_command(self.root, [sys.executable, "-I", "-B", "-c", "import time; time.sleep(20)"],
                              dict(os.environ))
        with mock.patch.object(M.subprocess, "Popen", side_effect=AssertionError("must not launch")):
            with self.assertRaisesRegex(M.Refusal, "input bound"):
                M.git(self.root, "--version", input_bytes=b"x" * 22656)


class CommandCancellationContract(unittest.TestCase):
    def setUp(self):
        # Fault injection below requires both registrations to be reachable,
        # regardless of dispositions inherited from the invoking shell.
        previous = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        for sig, callback in previous.items():
            self.addCleanup(signal.signal, sig, callback)
        signal.signal(signal.SIGINT, signal.default_int_handler)
        signal.signal(signal.SIGTERM, signal.SIG_DFL)

    def test_inherited_ignored_dispositions_remain_ignored(self):
        for ignored in ((signal.SIGINT,), (signal.SIGTERM,), (signal.SIGINT, signal.SIGTERM)):
            with self.subTest(ignored=ignored):
                before = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
                try:
                    for sig in ignored:
                        signal.signal(sig, signal.SIG_IGN)
                    with self.assertRaisesRegex(OSError, "scope failure"), M.CommandCancellation() as outer:
                        for sig in ignored:
                            self.assertEqual(signal.getsignal(sig), signal.SIG_IGN)
                            self.assertNotIn(sig, outer.handlers)
                            signal.raise_signal(sig)
                        with M.CommandCancellation() as inner:
                            for sig in ignored:
                                self.assertEqual(signal.getsignal(sig), signal.SIG_IGN)
                                self.assertNotIn(sig, inner.handlers)
                        self.assertIsNone(outer.pending)
                        # POSIX command registrations are admitted only on workers.
                        errors = []
                        def register():
                            try:
                                with outer.command():
                                    outer.check()
                            except BaseException as error:
                                errors.append(error)
                        worker = threading.Thread(target=register)
                        worker.start()
                        worker.join(HANG_GUARD)
                        self.assertFalse(worker.is_alive())
                        self.assertEqual(errors, [])
                        raise OSError("scope failure")
                    for sig, callback in before.items():
                        self.assertEqual(signal.getsignal(sig), signal.SIG_IGN if sig in ignored else callback)
                finally:
                    for sig, callback in before.items():
                        signal.signal(sig, callback)

    def test_fault_injection_contracts_under_inherited_ignored_signals(self):
        cases = (
            "test_registration_failure_restores_prior_handlers",
            "test_each_restoration_failure_retains_custody_and_attempts_other_handler",
            "test_registration_rollback_attempts_both_handlers_and_preserves_failure",
            "test_pending_signal_survives_restoration_failure_and_forwards_after_recovery",
            "test_ignored_signal_and_nested_owner_restore_on_error",
        )
        for ignored in ("SIGINT", "SIGTERM"):
            with self.subTest(ignored=ignored):
                script = ("import runpy,signal,sys; "
                          "signal.signal(getattr(signal,sys.argv.pop(1)),signal.SIG_IGN); "
                          "sys.argv.pop(0); runpy.run_path(sys.argv[0],run_name='__main__')")
                result = subprocess.run(
                    [sys.executable, "-I", "-B", "-c", script, ignored, str(Path(__file__).resolve()),
                     *["CommandCancellationContract." + case for case in cases]],
                    stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("Ran 5 tests", result.stderr)

    def test_worker_cannot_close_the_main_thread_owner(self):
        if os.name != "posix":
            self.test_registration_failure_restores_prior_handlers()
            return
        errors = []
        with M.CommandCancellation() as owner:
            before = dict(owner.handlers)
            def close():
                try:
                    owner.__exit__(None, None, None)
                except BaseException as error:
                    errors.append(error)
            worker = threading.Thread(target=close)
            worker.start()
            worker.join(HANG_GUARD)
            self.assertFalse(worker.is_alive())
            self.assertEqual(len(errors), 1)
            self.assertIsInstance(errors[0], M.Refusal)
            self.assertIn("main-thread owner", str(errors[0]))
            self.assertTrue(owner.open)
            self.assertEqual(owner.handlers, before)
            for signum in before:
                self.assertEqual(signal.getsignal(signum), owner.record)

    def test_main_thread_cannot_hold_a_posix_command_registration(self):
        if os.name != "posix":
            self.test_owner_closes_admission_restores_handlers_and_forwards_once()
            return
        with M.CommandCancellation() as owner:
            with self.assertRaisesRegex(M.Refusal, "requires a POSIX worker"), owner.command():
                self.fail("signal-handling thread admitted a command registration")
            self.assertEqual(owner.active, 0)
            self.assertTrue(owner.open)

    def test_reentrant_signal_cannot_overwrite_the_first_published_cancellation(self):
        calls = []
        previous = lambda signum, frame: calls.append(signum)
        signal.signal(signal.SIGINT, previous)
        signal.signal(signal.SIGTERM, previous)
        with M.CommandCancellation() as owner:
            class Handlers(dict):
                def __getitem__(self, signum):
                    if signum == signal.SIGTERM:
                        owner.record(signal.SIGINT, None)
                    return super().__getitem__(signum)
            # Interrupt construction of the outer record, at the actual prior
            # callback lookup, before its publication operation can run.
            owner.handlers = Handlers(owner.handlers)
            owner.record(signal.SIGTERM, None)
            self.assertEqual(owner.pending[:2], (signal.SIGINT, None))
        self.assertEqual(calls, [signal.SIGINT])

    def test_registration_failure_forwards_pending_signal_after_restoration(self):
        if os.name != "posix":
            self.test_registration_failure_restores_prior_handlers()
            return
        native = signal.signal
        calls = []
        def previous(signum, frame):
            self.assertEqual(owner.handlers, {})
            self.assertEqual(signal.getsignal(signum), previous)
            calls.append(signum)
        native(signal.SIGINT, previous)
        owner = M.CommandCancellation()
        def install(signum, callback):
            if signum == signal.SIGTERM and callback == owner.record:
                owner.record(signal.SIGINT, None)
                raise OSError("registration denied after signal")
            return native(signum, callback)
        with mock.patch.object(M.signal, "signal", side_effect=install):
            with self.assertRaisesRegex(OSError, "registration denied after signal"):
                owner.__enter__()
        self.assertEqual(calls, [signal.SIGINT])
        self.assertIsNone(owner.pending)
        self.assertFalse(owner.open)

    def test_owner_worker_start_failure_restores_handlers_without_spawning(self):
        if os.name != "posix":
            self.test_registration_failure_restores_prior_handlers()
            return
        before = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        with mock.patch.object(threading.Thread, "start", side_effect=RuntimeError("worker start refused")), \
                mock.patch.object(M.subprocess, "Popen", side_effect=AssertionError("must not launch")) as launch:
            with self.assertRaisesRegex(RuntimeError, "worker start refused"):
                M.run_command(Path("unused"), [sys.executable], dict(os.environ))
        launch.assert_not_called()
        for sig, callback in before.items():
            self.assertEqual(signal.getsignal(sig), callback)

    def test_signal_handler_retires_group_before_return_and_restores_before_forwarding(self):
        if os.name != "posix":
            self.test_owner_closes_admission_restores_handlers_and_forwards_once()
            return
        for mode in ("main", "worker", "spawn", "exited", "forward-denied", "forward-gone", "nested"):
            for signum in (signal.SIGTERM, signal.SIGINT):
                with self.subTest(mode=mode, signal=signum), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory).resolve(strict=True)
                    script = root / "owner.py"
                    script.write_text(fixture_script('''\
                        import importlib.util, os, select, signal, subprocess, sys, threading, time
                        from pathlib import Path
                        loader = importlib.util.spec_from_file_location("source_helper", sys.argv[1])
                        module = importlib.util.module_from_spec(loader)
                        loader.loader.exec_module(module)
                        root, mode, signum = Path(sys.argv[2]), sys.argv[3], int(sys.argv[4])
                        source = root / 'source'
                        source.mkdir()
                        retired, witness = os.pipe()
                        calls, observed = [], []
                        def previous(sig, frame):
                            assert signal.getsignal(sig) is previous
                            assert signal.getsignal(other) == prior_other
                            assert observed == ['retired'] * (2 if mode == 'nested' else 1), observed
                            calls.append(sig)
                        other = signal.SIGINT if signum == signal.SIGTERM else signal.SIGTERM
                        prior_other = signal.getsignal(other)
                        signal.signal(signum, previous)
                        native_record = module.CommandCancellation.record
                        def record(owner, sig, frame):
                            first = owner.pending is None
                            native_record(owner, sig, frame)
                            if first:
                                assert select.select([retired], [], [], 0)[0], 'group alive at handler return'
                                assert os.read(retired, 1) == b'', 'group witness was not EOF'
                                observed.append('retired')
                        module.CommandCancellation.record = record
                        # Both processes retain the witness until death. The
                        # writer acknowledges forwarding but keeps writing, and
                        # its leader ignores the signal: cleanup must escalate.
                        writer = ("import os,signal,sys,threading,time; from pathlib import Path; "
                                  "root=Path(sys.argv[1]); "
                                  "signal.signal(int(sys.argv[2]), lambda *args: (root/'forwarded').touch()); "
                                  "watch=threading.Timer(FIXTURE_GUARD,lambda:os._exit(8)); watch.daemon=True; watch.start(); "
                                  "f=(root/'work').open('ab',buffering=0); f.write(bytes([120])); "
                                  "print('writer-ready',flush=True); "
                                  "exec('while True: f.write(bytes([120])); time.sleep(0.005)')")
                        leader = ("import os,signal,subprocess,sys,threading,time; "
                                  "signal.signal(int(sys.argv[3]),signal.SIG_IGN); "
                                  "watch=threading.Timer(FIXTURE_GUARD,lambda:os._exit(8)); watch.daemon=True; watch.start(); "
                                  "subprocess.Popen([sys.executable,'-I','-B','-c',sys.argv[1],sys.argv[2],sys.argv[3]], "
                                  "pass_fds=(int(sys.argv[4]),)); "
                                  "time.sleep(0.02 if sys.argv[5]=='exited' else FIXTURE_GUARD)")
                        launch = module.subprocess.Popen
                        launched = []
                        def popen(*args, **kwargs):
                            kwargs['pass_fds'] = (witness,)
                            process = launch(*args, **kwargs)
                            launched.append(process)
                            os.close(witness)
                            if mode == 'spawn':
                                assert process.stdout.readline() == b'writer-ready\\n'
                                os.kill(os.getpid(), signum)
                                # Hold Popen's return until cancellation is
                                # recorded, proving custody across this window.
                                until = time.monotonic() + FIXTURE_GUARD
                                while not owner.pending:
                                    assert time.monotonic() < until, 'signal was not recorded'
                                    time.sleep(0.005)
                            return process
                        module.subprocess.Popen = popen
                        native_read = module.os.read
                        def read(fd, count):
                            data = native_read(fd, count)
                            if b'writer-ready' in data:
                                if mode == 'exited':
                                    until = time.monotonic() + FIXTURE_GUARD
                                    while True:
                                        info = os.waitid(os.P_PID, launched[0].pid,
                                            os.WEXITED | os.WNOHANG | os.WNOWAIT)
                                        if info is not None and info.si_pid == launched[0].pid:
                                            break
                                        assert time.monotonic() < until, 'leader did not exit'
                                        time.sleep(0.005)
                                print('ready', flush=True)
                                if mode == 'exited':
                                    # The production drain bound starts when the exited
                                    # leader is observed. Hold this read until the parent's
                                    # signal is recorded, so host load between 'ready' and
                                    # the signal cannot expire that bound first.
                                    until = time.monotonic() + FIXTURE_GUARD
                                    while owner.pending is None:
                                        assert time.monotonic() < until, 'signal was not recorded'
                                        time.sleep(0.005)
                            return data
                        module.os.read = read
                        native_killpg = module.os.killpg
                        def killpg(pid, sig):
                            # A different repeated signal during group cleanup
                            # must neither interrupt it nor forward a second time.
                            os.kill(os.getpid(), other)
                            if sig == signum and mode == 'forward-denied':
                                raise PermissionError('forward denied')
                            if sig == signum and mode == 'forward-gone':
                                raise ProcessLookupError('forward group gone')
                            result = native_killpg(pid, sig)
                            if sig == signum:
                                # Observe real forwarding independently of the
                                # scheduler fitting a callback into the grace.
                                until = time.monotonic() + FIXTURE_GUARD
                                while not (root/'forwarded').exists():
                                    assert time.monotonic() < until, 'signal was not forwarded'
                                    time.sleep(0.005)
                            return result
                        module.os.killpg = killpg
                        errors = []
                        def run():
                            try:
                                module.run_command(source, [sys.executable,'-I','-B','-c',leader,
                                    writer,str(root),str(signum),str(witness),mode], dict(os.environ), cancellation=owner)
                            except module.Refusal as error:
                                errors.append(error)
                        with module.CommandCancellation() as owner:
                            if mode == 'nested':
                                with module.CommandCancellation():
                                    worker = threading.Thread(target=run)
                                    worker.start()
                                    worker.join()
                            elif mode == 'worker':
                                worker = threading.Thread(target=run)
                                worker.start()
                                worker.join()
                            else:
                                run()
                        assert len(errors) == 1, errors
                        assert calls == [signum], calls
                        if mode == 'forward-denied':
                            assert 'forward denied' in str(errors[0]), errors
                        if mode not in ('forward-denied', 'forward-gone'):
                            assert (root/'forwarded').exists(), 'original signal never reached descendant'
                        before = (root/'work').stat().st_size
                        time.sleep(0.05)
                        assert (root/'work').stat().st_size == before, 'writer survived cancellation'
                        os.close(retired)
                        print('retired-and-restored', flush=True)
                        '''), encoding="utf-8")
                    process = subprocess.Popen([sys.executable, "-I", "-B", str(script),
                                                str(MODULE_PATH.resolve()), str(root), mode, str(int(signum))],
                                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                    reader = None
                    try:
                        if mode != "spawn":
                            lines = []
                            reader = threading.Thread(target=lambda: lines.append(process.stdout.readline()))
                            reader.start()
                            reader.join(HANG_GUARD)
                            self.assertFalse(reader.is_alive(), "writer did not become ready")
                            self.assertEqual(lines, [b"ready\n"])
                            process.send_signal(signum)
                        output = process.communicate(timeout=HANG_GUARD)[0]
                        self.assertEqual(process.returncode, 0, output.decode())
                        self.assertIn(b"retired-and-restored\n", output)
                    finally:
                        # Only our launched process is killed. Fixture children
                        # have their own bounded self-destruct lifetime even on the base.
                        if process.poll() is None:
                            process.kill()
                        process.communicate(timeout=DRAIN_GUARD)
                        if reader is not None:
                            reader.join(HANG_GUARD)
                            self.assertFalse(reader.is_alive())

    def test_worker_without_owner_refuses_before_spawn(self):
        errors = []
        def run():
            try:
                M.run_command(Path("unused"), [sys.executable], dict(os.environ))
            except BaseException as error:
                errors.append(error)
        with mock.patch.object(M.subprocess, "Popen") as launch:
            worker = threading.Thread(target=run)
            worker.start()
            worker.join(HANG_GUARD)
        self.assertFalse(worker.is_alive())
        self.assertEqual(len(errors), 1)
        self.assertIsInstance(errors[0], M.Refusal)
        self.assertIn("main-thread owner", str(errors[0]))
        launch.assert_not_called()

    def test_owner_closes_admission_restores_handlers_and_forwards_once(self):
        calls = []
        previous = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        def handler(signum, frame):
            self.assertEqual(owner.active, 0)
            self.assertFalse(owner.open)
            self.assertIs(signal.getsignal(signal.SIGTERM), handler)
            calls.append(signum)
        signal.signal(signal.SIGTERM, handler)
        try:
            with M.CommandCancellation() as owner:
                owner.record(signal.SIGTERM, None)
                owner.record(signal.SIGINT, None)
                with self.assertRaisesRegex(M.Refusal, "cancelled"), owner.command():
                    self.fail("cancelled owner admitted a command")
            self.assertEqual(calls, [signal.SIGTERM])
            with self.assertRaisesRegex(M.Refusal, "cancelled"), owner.command():
                self.fail("closed owner admitted a command")
            self.assertIs(signal.getsignal(signal.SIGINT), previous[signal.SIGINT])
        finally:
            for sig, callback in previous.items():
                signal.signal(sig, callback)

    def test_registration_failure_restores_prior_handlers(self):
        native = signal.signal
        before = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        for failed in before:
            with self.subTest(signal=failed):
                owner = M.CommandCancellation()
                def install(sig, callback):
                    if sig == failed and callback == owner.record:
                        raise OSError("registration denied")
                    return native(sig, callback)
                with mock.patch.object(M.signal, "signal", side_effect=install):
                    with self.assertRaisesRegex(OSError, "registration denied"):
                        with owner:
                            self.fail("registration failure admitted a scope")
                for sig, callback in before.items():
                    self.assertIs(signal.getsignal(sig), callback)

    def test_each_restoration_failure_retains_custody_and_attempts_other_handler(self):
        native = signal.signal
        for failed in (signal.SIGINT, signal.SIGTERM):
            for error_type in (OSError, KeyboardInterrupt):
                with self.subTest(signal=failed, error=error_type):
                    before = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
                    owner = M.CommandCancellation()
                    owner.__enter__()
                    attempted = []
                    def restore(sig, callback):
                        attempted.append(sig)
                        if sig == failed:
                            raise error_type("restore denied")
                        return native(sig, callback)
                    primary = ValueError("original failure")
                    try:
                        with mock.patch.object(M.signal, "signal", side_effect=restore):
                            with self.assertRaisesRegex(M.Refusal, "original failure.*\\n.*restore denied") as raised:
                                owner.__exit__(type(primary), primary, None)
                        self.assertIs(raised.exception.__cause__, primary)
                        self.assertEqual(attempted, [signal.SIGINT, signal.SIGTERM])
                        self.assertEqual(owner.handlers, {failed: before[failed]})
                        self.assertFalse(owner.open)
                    finally:
                        owner.__exit__(None, None, None)
                        for sig, callback in before.items():
                            self.assertEqual(signal.getsignal(sig), callback)

    def test_registration_rollback_attempts_both_handlers_and_preserves_failure(self):
        native = signal.signal
        before = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        owner = M.CommandCancellation()
        restored = []
        def install(sig, callback):
            if callback == owner.record:
                if sig == signal.SIGTERM:
                    raise OSError("registration denied")
            else:
                restored.append(sig)
                if sig == signal.SIGINT:
                    raise KeyboardInterrupt("rollback interrupted")
            return native(sig, callback)
        try:
            with mock.patch.object(M.signal, "signal", side_effect=install):
                with self.assertRaisesRegex(M.Refusal, "registration denied.*\\n.*rollback interrupted") as raised:
                    owner.__enter__()
            self.assertIsInstance(raised.exception.__cause__, OSError)
            self.assertEqual(restored, [signal.SIGINT, signal.SIGTERM])
            self.assertEqual(owner.handlers, {signal.SIGINT: before[signal.SIGINT]})
        finally:
            owner.__exit__(None, None, None)
        for sig, callback in before.items():
            self.assertEqual(signal.getsignal(sig), callback)

    def test_pending_signal_survives_restoration_failure_and_forwards_after_recovery(self):
        native = signal.signal
        previous = signal.getsignal(signal.SIGTERM)
        calls = []
        handler = lambda signum, frame: calls.append(signum)
        native(signal.SIGTERM, handler)
        owner = M.CommandCancellation()
        try:
            owner.__enter__()
            owner.record(signal.SIGTERM, None)
            def restore(sig, callback):
                if sig == signal.SIGINT:
                    raise OSError("restore denied")
                return native(sig, callback)
            with mock.patch.object(M.signal, "signal", side_effect=restore):
                with self.assertRaisesRegex(M.Refusal, "restore denied"):
                    owner.__exit__(None, None, None)
            self.assertEqual(calls, [])
            self.assertEqual(owner.pending[:2], (signal.SIGTERM, None))
            owner.__exit__(None, None, None)
            self.assertEqual(calls, [signal.SIGTERM])
            self.assertEqual(owner.handlers, {})
            self.assertIsNone(owner.pending)
        finally:
            owner.restore_handlers()
            native(signal.SIGTERM, previous)

    def test_ignored_signal_and_nested_owner_restore_on_error(self):
        before = signal.getsignal(signal.SIGTERM)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        try:
            with self.assertRaisesRegex(OSError, "scope failure"), M.CommandCancellation() as outer:
                self.assertEqual(signal.getsignal(signal.SIGTERM), signal.SIG_IGN)
                with M.CommandCancellation():
                    pass
                self.assertEqual(signal.getsignal(signal.SIGINT), outer.record)
                raise OSError("scope failure")
            self.assertEqual(signal.getsignal(signal.SIGTERM), signal.SIG_IGN)
        finally:
            signal.signal(signal.SIGTERM, before)

    def test_scope_exit_cancels_registered_worker_before_restoring_handlers(self):
        registered, stopped = threading.Event(), threading.Event()
        errors = []
        def run():
            try:
                with owner.command():
                    registered.set()
                    while True:
                        owner.check()
                        stopped.wait(0.001)  # short-wait: pacing interval between cancellation polls, not a limit
            except M.Refusal as error:
                errors.append(str(error))
            finally:
                stopped.set()
        with M.CommandCancellation() as owner:
            worker = threading.Thread(target=run)
            worker.start()
            self.assertTrue(registered.wait(HANG_GUARD))
        worker.join(HANG_GUARD)
        self.assertFalse(worker.is_alive())
        self.assertTrue(stopped.is_set())
        self.assertEqual(errors, ["Git command cancelled"])
        self.assertEqual(owner.active, 0)

    def test_termination_retires_main_and_worker_trees_before_forwarding(self):
        if os.name != "posix":
            # Windows' real job shutdown remains covered by OwnedCommandLifetime;
            # TerminateProcess bypasses Python signal handlers on that platform.
            self.test_owner_closes_admission_restores_handlers_and_forwards_once()
            return
        for mode in ("main", "worker"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as directory:
                root = Path(directory).resolve(strict=True)
                source = root / "source"
                source.mkdir()
                script = root / "owner.py"
                script.write_text(fixture_script('''\
                    import importlib.util, os, signal, subprocess, sys, threading, time
                    from pathlib import Path
                    loader = importlib.util.spec_from_file_location("source_helper", sys.argv[1])
                    module = importlib.util.module_from_spec(loader)
                    loader.loader.exec_module(module)
                    root = Path(sys.argv[2])
                    witness = os.dup(sys.stdout.fileno())
                    launch = module.subprocess.Popen
                    def popen(*args, **kwargs):
                        kwargs['pass_fds'] = (witness,)
                        return launch(*args, **kwargs)
                    module.subprocess.Popen = popen
                    # This child has an independent bounded lifetime even
                    # when testing an implementation that leaks its entire tree.
                    writer = "import os,time; print('writer-ready',flush=True); time.sleep(FIXTURE_GUARD)"
                    leader = ("import subprocess,sys,time; "
                              "subprocess.Popen([sys.executable,'-I','-B','-c',sys.argv[1]], "
                              "pass_fds=(int(sys.argv[2]),)); "
                              "time.sleep(FIXTURE_GUARD)")
                    native_read = module.os.read
                    def read(fd, count):
                        data = native_read(fd, count)
                        if b'writer-ready' in data:
                            print('ready', flush=True)
                        return data
                    module.os.read = read
                    # Send another signal while the real cleanup waits. It must
                    # not interrupt custody or forward termination twice.
                    native_killpg = module.os.killpg
                    def killpg(pid, signum):
                        os.kill(os.getpid(), signal.SIGTERM)
                        return native_killpg(pid, signum)
                    module.os.killpg = killpg
                    def run(owner=None):
                        try:
                            module.run_command(root / 'source',
                                [sys.executable,'-I','-B','-c',leader,writer,str(witness)],
                                dict(os.environ), cancellation=owner)
                        except module.Refusal:
                            pass
                    if sys.argv[3] == 'main':
                        run()
                    else:
                        with module.CommandCancellation() as owner:
                            worker = threading.Thread(target=run, args=(owner,))
                            worker.start()
                            while worker.is_alive():
                                worker.join(0.01)
                    raise RuntimeError('termination was not forwarded')
                    '''), encoding="utf-8")
                process = subprocess.Popen([sys.executable, "-I", "-B", str(script),
                                            str(MODULE_PATH.resolve()), str(root), mode],
                                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                try:
                    lines = []
                    reader = threading.Thread(target=lambda: lines.append(process.stdout.readline()))
                    reader.start()
                    reader.join(HANG_GUARD)
                    self.assertFalse(reader.is_alive(), "command did not reach its real output boundary")
                    self.assertEqual(lines, [b"ready\n"])
                    process.send_signal(signal.SIGTERM)
                    output = process.communicate(timeout=HANG_GUARD)[0]
                    self.assertEqual(process.returncode, -signal.SIGTERM, output)
                finally:
                    # A reverted helper may leave stdout inherited by its child;
                    # drain through that child's independent lifetime bound.
                    process.communicate(timeout=DRAIN_GUARD)
                    reader.join(HANG_GUARD)
                    self.assertFalse(reader.is_alive())


class WindowsContainmentRefusal(unittest.TestCase):
    stop_command_tree = OwnedCommandLifetime.stop_command_tree
    stop_sessions = OwnedCommandLifetime.stop_sessions
    retire_command_fixture = OwnedCommandLifetime.retire_command_fixture

    def assert_child_stopped(self):
        for api, handle in self.child_handles:
            self.assertEqual(api.WaitForSingleObject(handle, HANG_GUARD * 1000), 0)
        OwnedCommandLifetime.assert_child_stopped(self)

    def retain_native_child(self):
        if os.name == "nt":
            import ctypes
            from ctypes import wintypes
            api = ctypes.WinDLL("kernel32", use_last_error=True)
            api.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            api.OpenProcess.restype = wintypes.HANDLE
            api.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
            api.WaitForSingleObject.restype = wintypes.DWORD
            api.CloseHandle.argtypes = [wintypes.HANDLE]
            api.CloseHandle.restype = wintypes.BOOL
            # The worker is alive behind the spawn barrier in our private job.
            # Retain its synchronization handle before cleanup can terminate it.
            pid = int((self.root / "child.pid").read_text(encoding="ascii"))
            handle = api.OpenProcess(0x00100000, False, pid)
            if not handle:
                raise ctypes.WinError(ctypes.get_last_error())
            self.child_handles.append((api, handle))

    def setUp(self):
        OwnedCommandLifetime.setUp(self)
        self.events = []
        self.jobs = []
        self.owned_processes = []
        self.child_handles = []
        self.writers = []
        self.release_writer = threading.Event()
        self.drained = bytearray()
        self.script.write_text(fixture_script("""\
            import importlib.util
            import os
            from pathlib import Path
            import subprocess
            import sys
            import time

            root, helper, name, phase, has_input = sys.argv[1:]
            root = Path(root)
            def wait_for(marker):
                deadline = time.monotonic() + FIXTURE_GUARD
                while not (root / marker).exists():
                    if time.monotonic() >= deadline:
                        raise RuntimeError("bootstrap barrier deadline exceeded: " + marker)
                    time.sleep(0.005)
            if phase == "worker":
                (root / "child.pid").write_text(str(os.getpid()), encoding="ascii")
                with (root / "work").open("ab", buffering=0) as work:
                    while True:
                        work.write(b"x")
                        time.sleep(0.005)
            (root / "before").touch()
            if phase in ("before", "assignment"):
                wait_for("enroll")
            if os.name == "nt":
                loader = importlib.util.spec_from_file_location("bootstrap_helper", helper)
                module = importlib.util.module_from_spec(loader)
                loader.loader.exec_module(module)
                job = module.WindowsJob(name, existing=True)
                try:
                    job.enroll_bootstrap()
                finally:
                    job.close()
            # These are child-side barriers around actual enrollment on Windows.
            # On POSIX they control only the portable lifetime-order model.
            os.write(1, b"queued output\\n")
            if has_input == "yes":
                if os.read(0, 1) != b"x":
                    raise RuntimeError("bootstrap did not receive the input")
                (root / "input-seen").touch()
            (root / "assigned").touch()
            if phase == "spawn":
                wait_for("spawn")
                subprocess.Popen([sys.executable, "-I", "-B", __file__,
                                  str(root), helper, name, "worker", "no"])
                wait_for("work")
                (root / "spawned").touch()
            wait_for("hold")
            """), encoding="utf-8")
        self.addCleanup(self.cleanup_bootstraps)

    def wait_for(self, marker):
        deadline = time.monotonic() + HANG_GUARD
        while not (self.root / marker).exists():
            if time.monotonic() >= deadline:
                raise AssertionError("child barrier not reached: " + marker)
            time.sleep(0.005)

    def cleanup_bootstraps(self):
        # Exact retained handles only; POSIX session identities remain unreaped
        # until stop_sessions, including while exercising the old implementation.
        for process, kill, wait in self.owned_processes:
            kill()
            wait(timeout=HANG_GUARD)
        for job in self.jobs:
            job.finish()
        self.release_writer.set()
        for writer in self.writers:
            threading.Thread.join(writer, timeout=HANG_GUARD)
            self.assertFalse(writer.is_alive(), "fixture writer did not stop")
        for api, handle in self.child_handles:
            self.assertEqual(api.WaitForSingleObject(handle, HANG_GUARD * 1000), 0)
            self.assertTrue(api.CloseHandle(handle))
        self.child_handles.clear()

    def run_bootstrap(self, phase, *, errors=(), input_bytes=None, live_writer=False,
                      launch_failure=False, nonzero=False):
        """Real child/pipe ordering; only Windows runs the native job APIs."""
        native = os.name == "nt"
        real_job, real_read, real_thread = M.WindowsJob, os.read, threading.Thread
        owner = self
        platform = mock.Mock(wraps=os)
        platform.name = "nt"
        class Job:
            def __init__(self, name):
                self.real = real_job(name) if native else None
                owner.jobs.append(self)
            def terminate(self):
                owner.events.append("terminate-job")
                if owner.owned_processes and not {"kill", "wait", "kill-denied", "wait-unobserved"}.intersection(errors):
                    owner.assertIn("bootstrap-exited", owner.events)
                    owner.assertIsNotNone(owner.owned_processes[0][0].poll())
                if "terminate-denied" in errors:
                    raise PermissionError("controlled job termination denied")
                if self.real is not None:
                    self.real.terminate()
                elif owner.launched:
                    import signal
                    os.killpg(owner.launched[0].pid, signal.SIGKILL)
                if "terminate" in errors:
                    raise OSError("controlled job termination failure")
            def wait_empty(self):
                owner.events.append("wait-empty")
                if self.real is not None:
                    self.real.wait_empty()
                elif "terminate-denied" in errors:
                    # The portable model has no native active-process query.
                    raise M.Refusal("portable job emptiness remains unverified")
                if "empty" in errors:
                    raise OSError("controlled job emptiness failure")
            def available(self, stream):
                if self.real is not None:
                    return self.real.available(stream)
                import select
                return 65536 if select.select([stream.fileno()], [], [], 0)[0] else 0
            def close(self):
                owner.events.append("close-job")
                self.finish()
                if "close-job" in errors:
                    raise OSError("controlled job close failure")
            def finish(self):
                if self.real is not None:
                    self.real.close()
                elif owner.launched:
                    import signal
                    os.killpg(owner.launched[0].pid, signal.SIGKILL)
        class Pipe:
            def __init__(self, stream, kind):
                self.stream, self.kind = stream, kind
            def __enter__(self):
                return self
            def __exit__(self, *args):
                self.close()
            def fileno(self):
                return self.stream.fileno()
            def write(self, data):
                return self.stream.write(data)
            def close(self):
                if self.kind == "input" and owner.writers:
                    writer = owner.writers[0]
                    if threading.current_thread() is not writer:
                        owner.assertFalse(writer.is_alive(), "stdin closed under live writer")
                owner.events.append("close-" + self.kind)
                self.stream.close()
                if "close-" + self.kind in errors:
                    raise OSError("controlled " + self.kind + " close failure")
        class Writer(real_thread):
            def run(self):
                if live_writer:
                    if not owner.release_writer.wait(HANG_GUARD):
                        raise AssertionError("writer release deadline exceeded")
                super().run()
            def join(self, timeout=None):
                owner.events.append("join-writer")
                if "join" in errors:
                    raise OSError("controlled writer join failure")
                super().join(timeout)
        def writer(*args, **kwargs):
            thread = Writer(*args, **kwargs)
            owner.writers.append(thread)
            return thread
        def launch(argv, **kwargs):
            if launch_failure:
                raise OSError("controlled bootstrap launch failure")
            name = argv[argv.index("--contained-git") + 1]
            actual = [sys.executable, "-I", "-B", "-S", str(self.script),
                      str(self.root), str(MODULE_PATH.resolve()), name, phase,
                      "yes" if input_bytes is not None and not live_writer else "no"]
            if nonzero:
                actual = [sys.executable, "-I", "-B", "-c",
                          "import os; os.write(1, b'final failure'); raise SystemExit(7)"]
            kwargs["start_new_session"] = not native
            process = self.process(actual, **kwargs)
            self.launched.append(process)
            kill, wait = process.kill, process.wait
            self.owned_processes.append((process, kill, wait))
            def stop():
                self.events.append("kill-bootstrap")
                if phase == "assignment":
                    (self.root / "enroll").touch()
                    self.wait_for("assigned")
                elif phase == "spawn":
                    (self.root / "spawn").touch()
                    self.wait_for("spawned")
                    self.retain_native_child()
                if "kill-denied" in errors:
                    raise PermissionError("controlled bootstrap kill denied")
                kill()
                if "kill" in errors:
                    raise OSError("controlled bootstrap kill failure")
            def reap(timeout=None):
                self.events.append("wait-bootstrap")
                if "wait-unobserved" in errors:
                    raise OSError("controlled bootstrap exit unobserved")
                result = wait(timeout)
                self.events.append("bootstrap-exited")
                if "wait" in errors:
                    raise OSError("controlled bootstrap reap failure")
                return result
            process.kill, process.wait = stop, reap
            if process.stdin is not None:
                process.stdin = Pipe(process.stdin, "input")
                if not native:
                    import fcntl
                    if hasattr(fcntl, "F_SETPIPE_SZ"):
                        fcntl.fcntl(process.stdin.fileno(), fcntl.F_SETPIPE_SZ, 4096)
            process.stdout = Pipe(process.stdout, "output")
            return process
        def scan(source, **kwargs):
            self.wait_for("assigned" if phase == "spawn" else "before")
            if input_bytes is not None and not live_writer:
                # The child consumed a real byte, then held the remaining input.
                # Its pipe is smaller than the unchanged 22,655-byte payload.
                self.wait_for("input-seen")
                self.assertTrue(self.writers[0].is_alive(), "input writer was not blocked")
                self.assertNotIn("close-input", self.events)
            raise M.Refusal("controlled source refusal")
        def read(fd, count):
            data = real_read(fd, count)
            if self.launched and fd == self.launched[0].stdout.fileno():
                # Capture at most both 4 MiB budgets and their final 64 KiB reads.
                self.assertLessEqual(len(self.drained) + len(data), 2 * M.OUTPUT_BYTES + 2 * 65536)
                self.drained.extend(data)
            return data
        with mock.patch.object(M, "os", platform), \
                mock.patch.object(M, "WindowsJob", Job), \
                mock.patch.object(M.subprocess, "Popen", side_effect=launch), \
                mock.patch.object(M.threading, "Thread", side_effect=writer), \
                mock.patch.object(platform, "read", side_effect=read), \
                mock.patch.object(M, "inventory", side_effect=scan if not nonzero else lambda source, **kwargs: {}):
            return M.run_command(self.root, [sys.executable, "-I", "-B", "-c", "pass"],
                                 dict(os.environ), input_bytes)

    def assert_shutdown_order(self):
        for earlier, later in (("kill-bootstrap", "wait-bootstrap"),
                               ("bootstrap-exited", "terminate-job"),
                               ("terminate-job", "wait-empty"),
                               ("wait-empty", "close-output"), ("close-output", "close-job")):
            self.assertLess(self.events.index(earlier), self.events.index(later), self.events)

    def test_pre_enrollment_refusal_stops_exact_bootstrap_before_final_job(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal"):
            self.run_bootstrap("before")
        self.assert_shutdown_order()
        (self.root / "enroll").touch()
        self.assertFalse((self.root / "assigned").exists())
        self.assertFalse((self.root / "spawned").exists())

    def test_assignment_during_cleanup_cannot_follow_final_job_termination(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal"):
            self.run_bootstrap("assignment")
        self.assertTrue((self.root / "assigned").exists())
        self.assert_shutdown_order()
        self.assertEqual(self.drained, b"queued output\n")

    def test_spawn_during_cleanup_stops_blocked_input_and_drains_held_output(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal"):
            self.run_bootstrap("spawn", input_bytes=b"x" * 22655)
        self.assertTrue((self.root / "spawned").exists())
        self.assert_shutdown_order()
        self.assertLess(self.events.index("wait-empty"), self.events.index("join-writer"))
        self.assertFalse(self.writers[0].is_alive())
        self.assertEqual(self.drained, b"queued output\n")
        self.assert_child_stopped()

    def test_each_cleanup_failure_retains_primary_and_finishes_owned_cleanup(self):
        for failure, message in (("kill", "bootstrap kill"), ("wait", "bootstrap reap"),
                                 ("terminate", "job termination"), ("empty", "job emptiness"),
                                 ("join", "writer join"), ("close-input", "input close"),
                                 ("close-output", "output close"), ("close-job", "job close")):
            with self.subTest(failure=failure):
                # Each subcase has its own processes, barriers and pipe ownership.
                case = WindowsContainmentRefusal()
                try:
                    case.setUp()
                    with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
                        case.run_bootstrap("spawn", errors=(failure,), input_bytes=b"x" * 22655)
                    self.assertIn("controlled " + message + " failure", str(caught.exception))
                    self.assertIn("controlled source refusal", str(caught.exception.__cause__))
                    self.assertIn("wait-empty", case.events)
                    self.assertIn("close-output", case.events)
                    self.assertIn("close-job", case.events)
                    case.assert_child_stopped()
                finally:
                    self.assertTrue(case.doCleanups(), "bootstrap fixture cleanup failed")

    def test_join_failure_never_closes_stdin_under_a_live_writer(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
            self.run_bootstrap("spawn", errors=("join",), input_bytes=b"x" * 22655,
                               live_writer=True)
        self.assertIn("writer join failure", str(caught.exception))
        self.assertIn("Git input shutdown deadline exceeded", str(caught.exception))
        self.assertTrue(self.writers[0].is_alive())
        self.assertNotIn("close-input", self.events)
        self.assertIn("close-output", self.events)
        self.assertIn("close-job", self.events)

    def test_combined_cleanup_failures_keep_every_failure_and_primary(self):
        errors = ("kill", "wait", "terminate", "empty", "join", "close-output", "close-job")
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
            self.run_bootstrap("spawn", errors=errors, input_bytes=b"x" * 22655)
        for message in ("bootstrap kill", "bootstrap reap", "job termination", "job emptiness",
                        "writer join", "output close", "job close"):
            self.assertIn("controlled " + message + " failure", str(caught.exception))
        self.assertIn("controlled source refusal", str(caught.exception.__cause__))
        self.assert_child_stopped()

    def test_denied_bootstrap_kill_retains_the_actual_reap_timeout(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
            self.run_bootstrap("spawn", errors=("kill-denied",), input_bytes=b"x" * 22655)
        self.assertIn("controlled bootstrap kill denied", str(caught.exception))
        self.assertIn("TimeoutExpired", str(caught.exception))
        self.assertNotIn("bootstrap-exited", self.events)
        self.assertIn("wait-empty", self.events)
        self.assertIn("join-writer", self.events)
        self.assertIn("close-job", self.events)
        self.assert_child_stopped()

    def test_unobserved_bootstrap_exit_still_finishes_remaining_cleanup(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
            self.run_bootstrap("spawn", errors=("wait-unobserved",))
        self.assertIn("controlled bootstrap exit unobserved", str(caught.exception))
        self.assertNotIn("bootstrap-exited", self.events)
        self.assertIn("wait-empty", self.events)
        self.assertIn("close-output", self.events)
        self.assertIn("close-job", self.events)
        self.assert_child_stopped()

    def test_denied_job_termination_keeps_emptiness_and_pipe_failures(self):
        with self.assertRaisesRegex(M.Refusal, "controlled source refusal") as caught:
            self.run_bootstrap("spawn", errors=("terminate-denied",))
        self.assertIn("controlled job termination denied", str(caught.exception))
        self.assertIn("Git pipe shutdown deadline exceeded", str(caught.exception))
        self.assertIn("wait-empty", self.events)
        self.assertIn("close-output", self.events)
        self.assertIn("close-job", self.events)
        self.assert_child_stopped()

    def test_launch_and_job_cleanup_failures_are_all_retained(self):
        with self.assertRaisesRegex(M.Refusal, "controlled bootstrap launch failure") as caught:
            self.run_bootstrap("before", launch_failure=True,
                               errors=("terminate", "empty", "close-job"))
        for message in ("job termination", "job emptiness", "job close"):
            self.assertIn("controlled " + message + " failure", str(caught.exception))
        self.assertIn("controlled bootstrap launch failure", str(caught.exception.__cause__))
        self.assertEqual(self.events, ["terminate-job", "wait-empty", "close-job"])

    def test_launch_failure_still_terminates_and_verifies_the_empty_job(self):
        with self.assertRaisesRegex(OSError, "controlled bootstrap launch failure"):
            self.run_bootstrap("before", launch_failure=True)
        self.assertEqual(self.events, ["terminate-job", "wait-empty", "close-job"])
        self.assertEqual(self.owned_processes, [])

    def test_nonzero_exit_and_final_output_survive_job_close_failure(self):
        with self.assertRaisesRegex(M.Refusal, "Git command refused\nfinal failure") as caught:
            self.run_bootstrap("before", errors=("close-job",), nonzero=True)
        self.assertIn("controlled job close failure", str(caught.exception))
        self.assert_shutdown_order()

    def test_bootstrap_assignment_and_job_close_failures_are_both_retained(self):
        job = mock.Mock()
        job.enroll_bootstrap.side_effect = OSError("assignment refused")
        job.close.side_effect = OSError("bootstrap handle close refused")
        with mock.patch.object(M, "os", mock.Mock(name="nt", wraps=os)) as platform, \
                mock.patch.object(M, "WindowsJob", return_value=job), \
                mock.patch.object(M.subprocess, "call") as launch:
            platform.name = "nt"
            with self.assertRaisesRegex(M.Refusal, "assignment refused") as caught:
                M.contained_git("private-test-job", ["git", "--version"])
        self.assertIn("bootstrap handle close refused", str(caught.exception))
        self.assertIn("assignment refused", str(caught.exception.__cause__))
        job.close.assert_called_once_with()
        launch.assert_not_called()

    def test_job_initialization_and_handle_close_failures_are_both_retained(self):
        import ctypes
        api = mock.Mock()
        api.CreateJobObjectW.return_value = 1
        api.SetInformationJobObject.return_value = False
        api.CloseHandle.return_value = False
        with mock.patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                mock.patch.object(ctypes, "set_last_error", create=True), \
                mock.patch.object(ctypes, "get_last_error", return_value=0, create=True), \
                mock.patch.object(ctypes, "WinError", side_effect=[
                    OSError("job limits refused"), OSError("job handle close refused")], create=True):
            with self.assertRaisesRegex(M.Refusal, "job limits refused") as caught:
                M.WindowsJob("private-test-job")
        self.assertIn("job handle close refused", str(caught.exception))
        self.assertIn("job limits refused", str(caught.exception.__cause__))
        api.CloseHandle.assert_called_once_with(1)

    def test_bootstrap_assignment_failure_closes_job_before_any_command(self):
        job = mock.Mock()
        job.enroll_bootstrap.side_effect = OSError("assignment refused")
        with mock.patch.object(M.os, "name", "nt"), \
                mock.patch.object(M, "WindowsJob", return_value=job), \
                mock.patch.object(M.subprocess, "call", side_effect=AssertionError("uncontained launch")) as launch:
            with self.assertRaisesRegex(OSError, "assignment refused"):
                M.contained_git("private-test-job", ["git", "--version"])
        job.close.assert_called_once_with()
        launch.assert_not_called()


class OwnershipFieldDiagnostics(unittest.TestCase):
    def test_each_failed_field_is_named_without_disclosing_values(self):
        with tempfile.TemporaryDirectory(prefix="rmlui-fields-") as directory:
            w = M.Workspace(Path(directory).resolve(strict=True) / "build", specification())
            w.initialize()
            original = w.owner_path.read_bytes()
            changes = (("fields", {"extra": "secret"}), ("schema", {"schema": 2}),
                       ("root", {"root": "secret"}), ("nonce format", {"nonce": "secret"}),
                       ("nonce format", {"nonce": None}), ("delivery", {"delivery": "secret"}))
            for field, change in changes:
                with self.subTest(field=field):
                    value = json.loads(original)
                    value.update(change)
                    raw = M.encoded(value)
                    w.owner_path.write_bytes(raw)
                    with self.assertRaisesRegex(M.Refusal, field) as result:
                        w.owner()
                    self.assertNotIn("secret", str(result.exception))
                    self.assertEqual(w.owner_path.read_bytes(), raw)
            for field in w.spec.delivery:
                value = json.loads(original)
                value["delivery"]["rmlui"][field] = "secret"
                raw = M.encoded(value)
                w.owner_path.write_bytes(raw)
                with self.assertRaisesRegex(M.Refusal, "delivery " + field) as result:
                    w.owner()
                self.assertNotIn("secret", str(result.exception))
                self.assertEqual(w.owner_path.read_bytes(), raw)
            w.owner_path.write_bytes(original)
            self.assertEqual(w.owner(), original)


class RootMismatchObservations(unittest.TestCase):
    def test_cli_root_refusal_reports_spellings_reader_and_nofollow_identity(self):
        with tempfile.TemporaryDirectory(prefix="rmlui-root-") as directory:
            root = Path(directory).resolve(strict=True)
            w = M.Workspace(root / "build", specification())
            w.initialize()
            other = root / "other"
            other.mkdir()
            for stored in (str(other), str(w.root) + os.sep, str(root / "missing")):
                with self.subTest(stored=stored):
                    value = json.loads(w.owner_path.read_bytes())
                    value["root"] = stored
                    raw = M.encoded(value)
                    w.owner_path.write_bytes(raw)
                    output = io.StringIO()
                    with contextlib.redirect_stderr(output):
                        self.assertEqual(M.main(["preflight", "--root", str(w.root)]), 1)
                    self.assertIn("workspace ownership root mismatch: ", output.getvalue())
                    details = json.loads(output.getvalue().split("workspace ownership root mismatch: ", 1)[1])
                    self.assertEqual(details["expected_root"], str(w.root))
                    self.assertEqual(details["stored_root"], stored)
                    self.assertEqual(details["interpreter"], sys.executable)
                    self.assertEqual(details["platform"], sys.platform)
                    self.assertEqual(details["os_name"], os.name)
                    info = os.lstat(w.root)
                    self.assertEqual(details["expected_identity"]["inode"], info.st_ino)
                    self.assertEqual(details["expected_identity"]["device"], info.st_dev)
                    self.assertEqual(w.owner_path.read_bytes(), raw)
                    self.assertEqual(set(p.name for p in w.root.iterdir()), {".rmlui-owner.json"})
                    self.assertNotIn(value["nonce"], output.getvalue())
                    self.assertNotIn("stored_identity", details)
                    if stored == str(w.root) + os.sep:
                        self.assertEqual(os.lstat(stored).st_ino, info.st_ino)

    def test_root_observations_preserve_refusal_when_metadata_is_unavailable(self):
        with tempfile.TemporaryDirectory(prefix="rmlui-root-") as directory:
            w = M.Workspace(Path(directory).resolve(strict=True) / "build", specification())
            w.initialize()
            for stored in (None, "", "private-field", "bad\0path", str(w.root.parent / "other")):
                with self.subTest(stored=stored):
                    value = json.loads(w.owner_path.read_bytes())
                    value["root"] = stored
                    raw = M.encoded(value)
                    w.owner_path.write_bytes(raw)
                    real_lstat = M.os.lstat
                    def lstat(path):
                        if path in (w.root, stored):
                            raise PermissionError(13, "private metadata detail")
                        return real_lstat(path)
                    with mock.patch.object(M.os, "lstat", side_effect=lstat):
                        with self.assertRaisesRegex(M.Refusal, "root mismatch: ") as caught:
                            w.owner()
                    details = json.loads(str(caught.exception).split("root mismatch: ", 1)[1])
                    self.assertEqual(details["expected_identity"], {"unavailable": "PermissionError", "errno": 13})
                    self.assertNotIn("stored_identity", details)
                    if not isinstance(stored, str) or not Path(stored).is_absolute():
                        self.assertEqual(details["stored_root"], "<invalid absolute root>")
                    self.assertNotIn("private", str(caught.exception))
                    self.assertEqual(w.owner_path.read_bytes(), raw)


class ConfigureCallerBoundaries(unittest.TestCase):
    sites = (("run-coverage.ps1", "coverage", "$buildDir", "coverage"),
             ("validate-engine-frontier.ps1", "debug-asan", "$asanBuildDir", "debug-asan"),
             ("validate-engine-frontier.ps1", "debug-simo0", "$parityDir", "$parityPreset"))

    def test_caller_changes_select_the_registered_source_contract_suite(self):
        loader = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(loader)
        loader.loader.exec_module(paths)
        for name in ("CMakePresets.json", "tools/gates/run-coverage.ps1",
                     "tools/gates/validate-engine-frontier.ps1", "README.md", "CONTRIBUTING.md",
                     "docs/development.md", "docs/static-morph-assets.md", "docs/performance.md",
                     "docs/index.md", "docs/known-limitations.md", "docs/static-preview.md",
                     "docs/dependency-source.md"):
            with self.subTest(path=name):
                self.assertTrue(paths.needs_python(name))
        self.assertIn("tools/ci/test_rmlui_source.py", paths.PYTHON_TESTS)

    def test_prefab_recipe_enrolls_a_fresh_root_and_binds_all_consumers(self):
        loader = importlib.util.spec_from_file_location("recipe_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(loader)
        loader.loader.exec_module(paths)
        name = "tools/prefab_runtime/README.md"
        self.assertTrue(paths.needs_python(name), name)
        self.assertIn("tools/ci/test_rmlui_source.py", paths.PYTHON_TESTS)
        source = (ROOT / name).read_text(encoding="utf-8", errors="strict")
        recipe = re.search(r"```sh\n(.*?)\n```", source, re.DOTALL)
        self.assertIsNotNone(recipe)
        self.assertEqual(recipe[1].splitlines(), [
            "python3 -I -B tools/ci/rmlui_source.py init --root build/release-prefab || exit",
            "python3 -I -B tools/ci/rmlui_source.py preflight --root build/release-prefab || exit",
            'cmake --preset release -B build/release-prefab '
            '"-DPython3_EXECUTABLE=$(python3 -I -B -c \'import sys; print(sys.executable)\')" '
            '-DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON',
            "cmake --build build/release-prefab --target luminumbra_prefab_inspect prefab_runtime_test --parallel 2",
            "ctest --test-dir build/release-prefab -R '^Prefab(Digest|RuntimeTest)\\.' "
            "--no-tests=error --output-on-failure",
            "cmake --install build/release-prefab --prefix /your/install --component PrefabRuntime",
        ])
        presets = json.loads((ROOT / "CMakePresets.json").read_bytes())["configurePresets"]
        self.assertIn("release", {preset["name"] for preset in presets})

    def test_manual_preset_examples_enroll_only_absent_matching_roots(self):
        paths = ("README.md", "CONTRIBUTING.md", "docs/development.md", "docs/static-morph-assets.md",
                 "docs/performance.md", "docs/index.md", "docs/known-limitations.md", "docs/static-preview.md")
        for name in paths:
            source = (ROOT / name).read_text(encoding="utf-8")
            for configure in re.finditer(r"(?m)^( *)cmake --preset ([a-z-]+)", source):
                root = "build/" + configure[2]
                before = source[:configure.start()]
                self.assertTrue(before.endswith(f"preflight --root {root} || exit\n"))
                self.assertIn(f"if [ ! -e {root} ]; then", before)
                self.assertIn(f"python3 -I -B tools/ci/rmlui_source.py init --root {root} || exit", before)

    def test_preset_roots_and_absent_only_initializer_before_every_gate_configure(self):
        presets = {p["name"]: p for p in json.loads((ROOT / "CMakePresets.json").read_bytes())["configurePresets"]}
        for file, preset, variable, argument in self.sites:
            with self.subTest(preset=preset):
                node = presets[preset]
                for _ in range(len(presets)):
                    if "binaryDir" in node:
                        break
                    node = presets[node["inherits"]]
                self.assertEqual(node["binaryDir"], "${sourceDir}/build/${presetName}")
                source = (ROOT / "tools/gates" / file).read_text(encoding="utf-8")
                call = "& cmake --preset " + argument
                self.assertEqual(source.count(call), 1)
                before = source.split(call)[0]
                self.assertTrue("        # Enroll only" in before, "configure caller lacks enrollment guard")
                fragment = before[before.rindex("        # Enroll only"):].strip()
                expected = (
                    f"if (-not (Test-Path -LiteralPath {variable})) {{",
                    f"& python -I -B tools/ci/rmlui_source.py init --root {variable}",
                    'if ($LASTEXITCODE -ne 0) { throw "RmlUi workspace initialization failed ($LASTEXITCODE)" }',
                    f"& python -I -B tools/ci/rmlui_source.py preflight --root {variable}",
                    'if ($LASTEXITCODE -ne 0) { throw "RmlUi workspace preflight failed ($LASTEXITCODE)" }',
                )
                for line in expected:
                    self.assertIn(line, fragment)
                self.assertLess(fragment.index(expected[0]), fragment.index(expected[1]))
                self.assertLess(fragment.index(expected[1]), fragment.index(expected[2]))
                self.assertLess(fragment.index(expected[2]), fragment.index(expected[3]))
                self.assertLess(fragment.index(expected[3]), fragment.index(expected[4]))
                with tempfile.TemporaryDirectory(prefix="rmlui-configure-") as directory:
                    root = Path(directory).resolve(strict=True) / "build" / preset
                    # Boundary model follows the verified guard; only the real
                    # helper runs. No CMake or native gate commands execute.
                    def boundary():
                        if not os.path.lexists(root):
                            init = subprocess.run([sys.executable, "-I", "-B", str(WRAPPER),
                                                   "init", "--root", str(root)], capture_output=True, check=False)
                            if init.returncode:
                                return init
                        return subprocess.run([sys.executable, "-I", "-B", str(WRAPPER),
                                               "preflight", "--root", str(root)], capture_output=True, check=False)
                    result = boundary()
                    self.assertEqual(result.returncode, 0, result.stderr)
                    owner = (root / ".rmlui-owner.json").read_bytes()
                    self.assertEqual(boundary().returncode, 0)
                    self.assertEqual((root / ".rmlui-owner.json").read_bytes(), owner)
                    (root / ".rmlui-owner.json").unlink()
                    (root / "foreign").write_bytes(b"foreign")
                    self.assertNotEqual(boundary().returncode, 0)
                    self.assertEqual((root / "foreign").read_bytes(), b"foreign")
                    self.assertFalse((root / ".rmlui-owner.json").exists())
                    (root / "foreign").unlink()
                    root.rmdir()
                    root.parent.rmdir()
                    root.parent.write_bytes(b"occupied parent")
                    self.assertNotEqual(boundary().returncode, 0)
                    self.assertEqual(root.parent.read_bytes(), b"occupied parent")


class SymlinkCapabilityGate(unittest.TestCase):
    REAL_CASES = (
        (DeliveryRefusals, "test_git_live_scan_skips_transient_git_symlink_probe_real_symlink"),
        (DeliveryRefusals, "test_git_post_exit_inventory_refuses_git_symlink_real_symlink"),
        (DeliveryRefusals, "test_git_live_scan_still_refuses_symlink_outside_git_real_symlink"),
        (DeliveryRefusals, "test_inventory_live_skips_real_git_symlink_without_following_or_counting_it"),
    )
    PORTABLE_CASES = (
        "test_git_live_scan_skips_transient_git_symlink_probe",
        "test_git_post_exit_inventory_refuses_git_symlink",
        "test_git_live_scan_still_refuses_symlink_outside_git",
        "test_inventory_live_skips_git_symlink_without_following_or_counting_it",
    )

    def setUp(self):
        symlink_denial.cache_clear()
        self.addCleanup(symlink_denial.cache_clear)

    def run_case(self, case_type, name):
        result = unittest.TestResult()
        case_type(name).run(result)
        return result

    def test_every_symlink_creation_in_this_suite_is_capability_gated(self):
        self.assertEqual(ungated_symlink_calls(MODULE_PATH.read_text(encoding="utf-8")), [])

    def test_detector_flags_ungated_creation_and_accepts_gated_or_mocked_calls(self):
        ungated = textwrap.dedent("""
            import os
            def test_a(self):
                os.symlink("target", "link")
            def test_b(self):
                (root / "x").symlink_to("target", target_is_directory=True)
        """)
        gated = textwrap.dedent("""
            import os
            def make_symlink(link, target):
                os.symlink(target, link)
            def test_a(self):
                make_symlink("link", "target")
                with mock.patch.object(os, "symlink", side_effect=PermissionError("denied")):
                    os.symlink("target", "link")
        """)
        self.assertEqual(ungated_symlink_calls(ungated), [4, 6])
        self.assertEqual(ungated_symlink_calls(gated), [])

    def test_real_symlink_cases_run_where_links_can_be_created(self):
        if os.name != "posix":
            self.skipTest("Windows link privilege is account dependent")
        # The gate must not turn the Linux run into a silent skip.
        self.assertIsNone(symlink_denial())
        for case_type, name in self.REAL_CASES:
            with self.subTest(case=name):
                result = self.run_case(case_type, name)
                self.assertTrue(result.wasSuccessful(), str(result.errors) + str(result.failures))
                self.assertEqual(result.skipped, [])
                self.assertEqual(result.testsRun, 1)

    def test_real_symlink_cases_skip_cleanly_without_link_privilege(self):
        for failure in (OSError(1314, "A required privilege is not held by the client"),
                        PermissionError(1, "Operation not permitted"), NotImplementedError("symlink")):
            with self.subTest(failure=type(failure).__name__), \
                    mock.patch.object(os, "symlink", side_effect=failure):
                symlink_denial.cache_clear()
                self.assertIn("symlink creation unavailable", symlink_denial())
                for case_type, name in self.REAL_CASES:
                    result = self.run_case(case_type, name)
                    self.assertEqual((result.errors, result.failures), ([], []), name)
                    self.assertEqual(len(result.skipped), 1, name)
                    self.assertIn("symlink creation unavailable", result.skipped[0][1])

    def test_portable_cases_still_pass_without_link_privilege(self):
        with mock.patch.object(os, "symlink", side_effect=OSError(1314, "privilege not held")):
            symlink_denial.cache_clear()
            for name in self.PORTABLE_CASES:
                with self.subTest(case=name):
                    result = self.run_case(DeliveryRefusals, name)
                    self.assertTrue(result.wasSuccessful(), str(result.errors) + str(result.failures))
                    self.assertEqual(result.skipped, [])
                    self.assertEqual(result.testsRun, 1)

    def test_probe_runs_once_per_process(self):
        with mock.patch.object(os, "symlink") as create:
            for _ in range(3):
                self.assertIsNone(symlink_denial())
            self.assertEqual(create.call_count, 1)


class Utf8SourceReads(unittest.TestCase):
    def test_existing_workflow_and_registration_cases_ignore_cp1252_default(self):
        read = Path.read_text
        def cp1252(path, *args, **kwargs):
            kwargs.setdefault("encoding", "cp1252")
            kwargs.setdefault("errors", "strict")
            return read(path, *args, **kwargs)
        cases = [DeliveryRefusals("test_cmake_and_ci_registration_preserve_population_and_verification_order"),
                 PairedWorkflowInitialization("test_distinct_revisions_initialize_with_their_own_helpers")]
        with mock.patch.object(Path, "read_text", cp1252):
            for case in cases:
                result = unittest.TestResult()
                case.run(result)
                self.assertTrue(result.wasSuccessful(), str(result.errors) + str(result.failures))


class FixtureCleanupCustody(unittest.TestCase):
    def test_missing_or_invalid_fixture_is_named_unavailable_before_unittest_setup(self):
        for state in ("missing", "empty", "partial"):
            with self.subTest(state=state), tempfile.TemporaryDirectory() as directory:
                original = Path(directory).resolve(strict=True) / "input"
                if state != "missing":
                    original.mkdir()
                    if state == "partial":
                        (original / ".appveyor.yml").write_bytes(b"partial input\n")
                    identity, seal = file_identity(original), BorrowedSource.snapshot(original)
                environment = dict(os.environ, TMPDIR=directory,
                                   LUMINUMBRA_RMLUI_TEST_SOURCE=str(original))
                for script, case in (
                    ("test_rmlui_source.py", "SourceFiles.test_full_pin_publication_and_readonly_repeat"),
                    ("test_local_rmlui_recipe.py",
                     "LocalSourceRecipe.test_documented_local_recipe_requires_both_owned_disconnected_sources")):
                    with self.subTest(script=script):
                        result = subprocess.run(
                            [sys.executable, "-I", "-B", str(MODULE_PATH.with_name(script)), case],
                            env=environment, stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD)
                        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                        self.assertIn("UNAVAILABLE: RmlUiFixture:", result.stderr)
                        self.assertNotIn("ERROR: setUpClass", result.stderr)
                        # Windows may report the temporary directory by its 8.3 short name.
                        self.assertEqual(list(Path(directory).resolve(strict=True).iterdir()),
                                         [] if state == "missing" else [original])
                        if state != "missing":
                            self.assertEqual(file_identity(original), identity)
                            self.assertEqual(BorrowedSource.snapshot(original), seal)

    def test_fixture_acquisition_refusals_preserve_failure_and_clean_owned_storage(self):
        class Fixture(unittest.TestCase):
            setUpClass = classmethod(SourceFiles.setUpClass.__func__)
            def test_contract(self):
                raise AssertionError("unavailable fixture reached a test")

        for error in (M.Refusal("transport refused"), M.Refusal("unknown Git metadata"),
                      PermissionError("unreadable"), TimeoutError("deadline expired"),
                      AssertionError("fixture invariant"), RuntimeError("recovery failed")):
            with self.subTest(error=error), tempfile.TemporaryDirectory() as directory:
                environment = dict(os.environ)
                environment.pop("LUMINUMBRA_RMLUI_TEST_SOURCE", None)
                environment.pop("LUMINUMBRA_RMLUI_TEST_BUILD_ROOT", None)
                with mock.patch.dict(os.environ, environment, clear=True), \
                        mock.patch.object(tempfile, "tempdir", directory), \
                        mock.patch.object(M.Workspace, "download", side_effect=error):
                    runner = SourceFixtureRunner(stream=io.StringIO())
                    expected = FixtureUnavailable if isinstance(error, (OSError, M.Refusal)) else type(error)
                    with self.assertRaisesRegex(expected, str(error)) as raised:
                        runner.run(unittest.TestSuite([Fixture("test_contract")]))
                if expected is FixtureUnavailable:
                    self.assertIs(raised.exception.__cause__, error)
                else:
                    self.assertIs(raised.exception, error)
                self.assertEqual(list(Path(directory).iterdir()), [])

    def test_empty_and_independent_suites_do_not_acquire_fixture(self):
        calls = []
        class Independent(unittest.TestCase):
            def test_contract(self):
                calls.append("contract")

        for cases in ([], [Independent("test_contract")]):
            with self.subTest(count=len(cases)), \
                    mock.patch.object(M.Workspace, "download", side_effect=AssertionError("unexpected fetch")):
                result = SourceFixtureRunner(stream=io.StringIO()).run(unittest.TestSuite(cases))
                self.assertTrue(result.wasSuccessful(), result.errors)
                self.assertEqual(result.testsRun, len(cases))
                self.assertEqual(calls, ["contract"] * len(cases))

    def test_vanished_cleanup_entries_are_absent_and_custody_stays_strict(self):
        for boundary in ("inventory", "file", "directory", "root", "replacement", "custody", "outside",
                         "permission", "unreadable"):
            with self.subTest(boundary=boundary), tempfile.TemporaryDirectory() as directory:
                base = Path(directory).resolve(strict=True)
                root = base / "fixture"
                admin = root / ".git"
                admin.mkdir(parents=True)
                path = admin / "object"
                path.write_bytes(b"owned object")
                identity = file_identity(root)
                rmtree = shutil.rmtree
                inventory = M.inventory
                def enroll(candidate, *args, **kwargs):
                    result = inventory(candidate, *args, **kwargs)
                    if boundary == "inventory":
                        path.unlink()
                    return result
                def remove(candidate, onerror=None):
                    self.assertEqual(candidate, root)
                    if boundary == "root":
                        rmtree(root)
                        vanished = root
                    elif boundary == "directory":
                        rmtree(admin)
                        vanished = admin
                    else:
                        if boundary != "inventory":
                            path.unlink()
                        vanished = path
                        if boundary == "replacement":
                            path.write_bytes(b"foreign")
                        elif boundary == "custody":
                            root.rename(base / "displaced")
                            root.mkdir()
                        elif boundary == "outside":
                            vanished = base / "outside"
                    error = PermissionError("unreadable") if boundary == "permission" else FileNotFoundError("vanished")
                    with contextlib.ExitStack() as stack:
                        if boundary == "unreadable":
                            stack.enter_context(mock.patch.object(os, "lstat", side_effect=PermissionError("unreadable")))
                        onerror(os.unlink if vanished == path else os.rmdir, str(vanished), (type(error), error, None))
                    if root.exists():
                        rmtree(root)
                with mock.patch.object(shutil, "rmtree", side_effect=remove), \
                        mock.patch.object(M, "inventory", side_effect=enroll):
                    if boundary in ("inventory", "file", "directory", "root"):
                        remove_source_fixture(root, identity, ())
                        self.assertFalse(root.exists())
                    else:
                        with self.assertRaises((FileNotFoundError, PermissionError, AssertionError)):
                            remove_source_fixture(root, identity, ())
                        self.assertTrue(root.exists())
                        if boundary == "replacement":
                            self.assertEqual(path.read_bytes(), b"foreign")

    def test_readonly_object_retry_requires_exact_custody_attributes_and_unlink(self):
        for name, attributes, winerror, allowed in (
                ("objects/pack/pack-" + "a" * 40 + ".idx", 1, 5, True),
                ("objects/pack/pack-" + "a" * 40 + ".idx", 0, 5, False),
                ("objects/pack/pack-" + "a" * 40 + ".idx", M.REPARSE | 1, 5, False),
                ("objects/pack/pack-" + "a" * 40 + ".idx", 1, 32, False),
                ("config", 1, 5, False)):
            with self.subTest(name=name, attributes=attributes, winerror=winerror):
                with tempfile.TemporaryDirectory(prefix="rmlui-cleanup-") as directory:
                    root = Path(directory).resolve(strict=True)
                    source = root / "build" / "source"
                    path = source / ".git" / name
                    path.parent.mkdir(parents=True)
                    path.write_bytes(b"owned object")
                    identity = file_identity(root)
                    real_stat = os.lstat
                    def lstat(candidate, *args, **kwargs):
                        info = real_stat(candidate, *args, **kwargs)
                        return StatFields(info, st_file_attributes=attributes) if same_path(candidate, path) else info
                    error = PermissionError("controlled Windows removal refusal")
                    error.winerror = winerror
                    def rmtree(candidate, onerror=None):
                        self.assertEqual(candidate, root)
                        if onerror is None:
                            raise error
                        onerror(os.unlink, str(path), (PermissionError, error, None))
                    # Inventory must also reject reparse entries before deletion.
                    with mock.patch.object(os, "lstat", side_effect=lstat),                             mock.patch.object(shutil, "rmtree", side_effect=rmtree),                             mock.patch(__name__ + ".clear_fixture_readonly") as clear:
                        if allowed:
                            remove_source_fixture(root, identity, (source,))
                            clear.assert_called_once_with(path, mock.ANY)
                            self.assertFalse(path.exists())
                        else:
                            with self.assertRaises((PermissionError, M.Refusal)):
                                remove_source_fixture(root, identity, (source,))
                            clear.assert_not_called()
                            self.assertEqual(path.read_bytes(), b"owned object")
                    with self.assertRaisesRegex(AssertionError, "custody"):
                        remove_source_fixture(root, (-1, -1), (source,))

    def test_windows_readonly_pack_removal_and_live_handle_refusal(self):
        # The portable model above always runs. Windows additionally exercises
        # the actual attribute and exclusive-handle APIs on its own allocation.
        if os.name == "nt":
            with tempfile.TemporaryDirectory(prefix="rmlui-readonly-") as directory:
                root = Path(directory).resolve(strict=True) / "fixture"
                source = root / "source"
                path = source / ".git/objects/pack" / ("pack-" + "a" * 40 + ".idx")
                path.parent.mkdir(parents=True)
                path.write_bytes(b"owned readonly pack index")
                path.chmod(stat.S_IREAD)
                identity = file_identity(root)
                with path.open("rb") as live:
                    self.assertEqual(live.read(5), b"owned")
                    with self.assertRaises(PermissionError):
                        remove_source_fixture(root, identity, (source,))
                    self.assertTrue(os.lstat(path).st_file_attributes & stat.FILE_ATTRIBUTE_READONLY)
                remove_source_fixture(root, identity, (source,))
                self.assertFalse(root.exists())
        else:
            self.test_readonly_object_retry_requires_exact_custody_attributes_and_unlink()

    def test_teardown_fixture_retries_only_transient_winerror_32(self):
        busy = PermissionError("transient sharing violation")
        busy.winerror = 32
        denied = PermissionError("access denied")
        denied.winerror = 5
        calls = []
        sleeps = []

        def recover(*args):
            calls.append(args)
            if len(calls) < 3:
                raise busy

        with mock.patch(__name__ + ".remove_source_fixture", side_effect=recover), \
                mock.patch.object(time, "sleep", side_effect=sleeps.append):
            remove_teardown_fixture(Path("root"), (1, 2), (), retries=4, delay=0.05)
        self.assertEqual(len(calls), 3)
        self.assertEqual(sleeps, [0.05, 0.1])

        calls.clear()
        sleeps.clear()
        with mock.patch(__name__ + ".remove_source_fixture", side_effect=denied), \
                mock.patch.object(time, "sleep", side_effect=sleeps.append):
            with self.assertRaises(PermissionError):
                remove_teardown_fixture(Path("root"), (1, 2), (), retries=4, delay=0.05)
        self.assertEqual(sleeps, [])

        sleeps.clear()
        with mock.patch(__name__ + ".remove_source_fixture", side_effect=busy), \
                mock.patch.object(time, "sleep", side_effect=sleeps.append):
            with self.assertRaises(PermissionError):
                remove_teardown_fixture(Path("root"), (1, 2), (), retries=2, delay=0.05)
        self.assertEqual(sleeps, [0.05, 0.1])



COMMAND_PARTITIONS = 12


def command_cases(suite):
    for case in suite:
        if isinstance(case, unittest.TestSuite):
            yield from command_cases(case)
        elif type(case) not in (SourceFiles, BorrowedFixtureRecovery):
            yield case


def command_partition(suite, partition):
    if partition not in range(COMMAND_PARTITIONS):
        raise ValueError("unknown RmlUi command partition")
    return unittest.TestSuite(case for index, case in enumerate(command_cases(suite))
                              if index % COMMAND_PARTITIONS == partition)


class FixtureWorkContracts(unittest.TestCase):
    def test_proc_paths_are_not_constructed_inside_functions(self):
        # The child-exit tests patch os.name to "posix" to drive the /proc branch.
        # A Path built at call time then becomes a PosixPath, which Windows refuses
        # (UnsupportedOperation), so the branch could only run on POSIX hosts.
        tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
        late = []

        def is_proc_path(node):
            return (isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
                    and node.func.id in ("Path", "PurePath") and node.args
                    and isinstance(node.args[0], ast.Constant)
                    and isinstance(node.args[0].value, str)
                    and node.args[0].value.startswith("/proc"))

        for function in ast.walk(tree):
            if isinstance(function, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
                body = function.body if isinstance(function.body, list) else [function.body]
                late += [node.lineno for statement in body for node in ast.walk(statement)
                         if is_proc_path(node)]
        self.assertEqual(sorted(set(late)), [], "build /proc paths from a module-level Path")

    def test_child_exit_observation_handles_missing_invalid_and_expired_status(self):
        self.root = Path("fixture")
        cases = ((FileNotFoundError(), None, ""),
                 (PermissionError("denied"), PermissionError, "denied"),
                 ("", AssertionError, "invalid process status"),
                 ("123 (child) ", AssertionError, "invalid process status"),
                 ("123 (child) R", AssertionError, "descendant did not stop"),
                 ("123 (nested ) child) Z", None, ""))
        for record, error, message in cases:
            with self.subTest(record=record), \
                    mock.patch.object(os, "name", "posix"), \
                    mock.patch.object(Path, "stat", return_value=mock.Mock(st_size=1)), \
                    mock.patch.object(Path, "exists", return_value=True), \
                    mock.patch.object(Path, "read_text", side_effect=["123", record]), \
                    mock.patch.object(time, "monotonic", side_effect=[0, HANG_GUARD]), \
                    mock.patch.object(time, "sleep"), \
                    (self.assertRaisesRegex(error, message) if error else contextlib.nullcontext()):
                OwnedCommandLifetime.assert_child_stopped(self)

    def test_windows_child_exit_observation_uses_a_bounded_wait(self):
        import ctypes
        self.root = Path("fixture")
        for handle, status, last_error, fails in ((1, 0, 0, False), (1, 258, 0, True),
                                                  (0, 0, 87, False), (0, 0, 5, True)):
            api = mock.Mock()
            api.OpenProcess.return_value = handle
            api.WaitForSingleObject.return_value = status
            with self.subTest(handle=handle, status=status, last_error=last_error), \
                    mock.patch.object(os, "name", "nt"), \
                    mock.patch.object(Path, "stat", return_value=mock.Mock(st_size=1)), \
                    mock.patch.object(Path, "read_text", return_value="123"), \
                    mock.patch.object(time, "sleep"), \
                    mock.patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                    mock.patch.object(ctypes, "get_last_error", return_value=last_error, create=True), \
                    (self.assertRaises(AssertionError) if fails else contextlib.nullcontext()):
                OwnedCommandLifetime.assert_child_stopped(self)
            if handle:
                api.WaitForSingleObject.assert_called_once_with(1, HANG_GUARD * 1000)
                api.CloseHandle.assert_called_once_with(1)
            else:
                api.WaitForSingleObject.assert_not_called()
                api.CloseHandle.assert_not_called()

    def test_child_exit_observation_waits_through_running_state(self):
        owner = self
        owner.root = Path("fixture")
        # A stopped writer may still be runnable before the kernel publishes Z.
        with mock.patch.object(os, "name", "posix"), \
                mock.patch.object(Path, "stat", return_value=mock.Mock(st_size=1)), \
                mock.patch.object(Path, "exists", return_value=True), \
                mock.patch.object(Path, "read_text", side_effect=["123", "123 (child) R", "123 (child) Z"]) as read, \
                mock.patch.object(time, "sleep"):
            OwnedCommandLifetime.assert_child_stopped(owner)
        self.assertEqual(read.call_count, 3)

    def test_configured_fixture_refuses_missing_receipt_without_download(self):
        class Fixture(SourceFiles):
            pass

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve(strict=True) / "configured"
            M.Workspace(root, specification()).initialize()
            with mock.patch.dict(os.environ, LUMINUMBRA_RMLUI_TEST_SOURCE="",
                                 LUMINUMBRA_RMLUI_TEST_BUILD_ROOT=str(root)), \
                    mock.patch.object(M.Workspace, "download", side_effect=AssertionError("download")):
                with self.assertRaises(FileNotFoundError) as missing:
                    Fixture.setUpClass()
                self.assertEqual(Path(missing.exception.filename), root / ".rmlui-ready.json")
                self.assertFalse(Fixture.directory.exists())

    def test_single_class_runner_has_no_outer_acquisition(self):
        for failure in (None, KeyboardInterrupt(), RuntimeError("runner failed")):
            suite = unittest.TestSuite([SourceFiles("test_full_pin_publication_and_readonly_repeat")])
            acquisitions = []
            def acquire(cls):
                acquisitions.append(cls)
            with self.subTest(failure=failure), \
                    mock.patch.object(SourceFiles, "setUpClass", classmethod(acquire)), \
                    mock.patch.object(SourceFiles, "tearDownClass") as release, \
                    mock.patch.object(unittest.TextTestRunner, "run", return_value="result", side_effect=failure) as run:
                if failure is None:
                    self.assertEqual(SourceFixtureRunner().run(suite), "result")
                else:
                    with self.assertRaises(type(failure)):
                        SourceFixtureRunner().run(suite)
            self.assertEqual(acquisitions, [SourceFiles])
            run.assert_called_once_with(suite)
            release.assert_called_once_with()

    def test_recovery_states_are_partitioned_exactly_once(self):
        for prefix, helper, expected in (
                ("test_borrowed_archive_without_git_returns_its_original_metadata", "exercise_borrowed_archive",
                 [("prepared",), ("unprepared",), ("partial",)]),
                ("test_teardown_refusal_preserves_ancestor_and_can_retry_both_locations", "exercise_teardown_refusal",
                 [(False,), (True,)])):
            with self.subTest(helper=helper), mock.patch.object(BorrowedFixtureRecovery, helper) as exercise:
                names = [name for name in unittest.defaultTestLoader.getTestCaseNames(BorrowedFixtureRecovery)
                         if name.startswith(prefix)]
                for name in names:
                    case = BorrowedFixtureRecovery(name)
                    getattr(case, name)()
                self.assertCountEqual([call.args[0] for call in exercise.call_args_list], expected)

    def test_command_partitions_are_exhaustive_disjoint_and_registered(self):
        module = sys.modules[__name__]
        loader = unittest.TestLoader()
        complete = [case.id() for case in command_cases(loader.loadTestsFromModule(module))]
        selected = []
        for partition in range(COMMAND_PARTITIONS):
            cases = list(command_partition(loader.loadTestsFromModule(module), partition))
            self.assertTrue(cases)
            selected.extend(case.id() for case in cases)
        self.assertEqual(len(selected), len(set(selected)))
        self.assertCountEqual(selected, complete)
        with self.assertRaises(ValueError):
            command_partition(loader.loadTestsFromModule(module), COMMAND_PARTITIONS)
        registration = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertEqual(registration.count("--command-partition "), COMMAND_PARTITIONS)
        for partition in range(COMMAND_PARTITIONS):
            self.assertIn(f"--command-partition {partition})", registration)
        evidence = json.loads((ROOT / "tools/ci/acceptance/rows/dependency.rmlui-source.json").read_text(encoding="utf-8"))
        self.assertEqual({item["ref"] for item in evidence["evidence"]
                          if item["ref"].startswith("RmlUiSourceCommandContract")},
                         {"RmlUiSourceCommandContract"} |
                         {f"RmlUiSourceCommandContractPart{part}" for part in range(1, COMMAND_PARTITIONS)})

class FixtureUnavailable(Exception):
    """The complete verified input could not be acquired; coverage is unavailable."""


class SourceFixtureRunner(unittest.TextTestRunner):
    @classmethod
    def fixture_classes(cls, suite):
        result = set()
        for test in suite:
            if isinstance(test, unittest.TestSuite):
                result.update(cls.fixture_classes(test))
            elif getattr(type(test).setUpClass, "__func__", None) is SourceFiles.setUpClass.__func__:
                result.add(type(test))
        return result

    def run(self, suite):
        classes = self.fixture_classes(suite)
        if not classes:
            return super().run(suite)
        if len(classes) == 1:
            # Acquire the consumer itself before unittest so unavailable input
            # keeps its named error/exit status. The runner retains teardown
            # custody even if unittest is interrupted before class cleanup.
            fixture = next(iter(classes))
            try:
                fixture.setUpClass()
            except (OSError, M.Refusal) as error:
                raise FixtureUnavailable(str(error)) from error
            release = fixture.tearDownClass
            try:
                with mock.patch.object(fixture, "setUpClass", classmethod(lambda cls: None)), \
                        mock.patch.object(fixture, "tearDownClass", classmethod(lambda cls: None)):
                    return super().run(suite)
            finally:
                release()

        class Fixture:
            pass

        # Acquire once before unittest enters any class. Each consumer still
        # enrolls, verifies and restores the full input under exclusive custody.
        # Acquisition failure is a nonzero unavailable result, never a test skip.
        try:
            SourceFiles.setUpClass.__func__(Fixture)
        except (OSError, M.Refusal) as error:
            raise FixtureUnavailable(str(error)) from error
        try:
            with mock.patch.dict(os.environ, TMPDIR=str(Fixture.workspace.stage.parent),
                                 LUMINUMBRA_RMLUI_TEST_SOURCE=str(Fixture.workspace.stage)):
                return super().run(suite)
        finally:
            SourceFiles.tearDownClass.__func__(Fixture)


class ShellDocuments(unittest.TestCase):
    def test_pages_and_bindings(self):
        ui = ROOT / "data/ui"
        modules = ROOT / "src/luminumbra_client/app/GameScreens.h"
        self.assertTrue(modules.is_file(), "Missing screen registry")
        registrations = modules.read_text(encoding="utf-8")
        for path in sorted(ui.glob("*.rml")):
            markup = re.sub(r"<!--.*?-->", "", path.read_text(encoding="utf-8"), flags=re.S)
            with self.subTest(path=path.name):
                self.assertIn(f'"{path.name}"', registrations)
                self.assertRegex(markup, rf'<body\b[^>]*id="{path.stem}"')
                ids = re.findall(r'\sid="([^"]+)"', markup)
                self.assertEqual(len(ids), len(set(ids)))
                for sheet in re.findall(r'href="([^"]+\.rcss)"', markup):
                    self.assertTrue((ui / sheet).is_file(), sheet)
                for target in re.findall(r'\sfor="([^"]+)"', markup):
                    self.assertIn(target, ids)
                for target in re.findall(r'data-screen="([^"]+)"', markup):
                    self.assertIn(f'"{target}"', registrations)
                for action in re.findall(r'data-action="([^"]+)"', markup):
                    self.assertIn(f"kb_{action}", ids)

    def test_preview_uses_authored_seed(self):
        client = ROOT / "src/luminumbra_client"
        menu = (client / "app/MenuScreens.cpp").read_text(encoding="utf-8")
        key, render = menu.split("void RenderMenuScreens(", 1)
        self.assertRegex(key, r"pv\.seed\.empty\(\)\s*\?\s*4242\s*:")
        self.assertRegex(key, r"ResolveWorldSeed\(\s*pv\.seed,\s*Luminumbra::world::kSeedConversionVersion")
        self.assertRegex(key, r"sig\s*\+=.*seedVal")
        self.assertIn("return {std::move(sig), seedVal};", key)
        self.assertIn("const auto [sig, seedVal] = PreviewCandidateKey(pv);", render)
        self.assertLess(render.index("if (sig != previewState.lastSig)"),
                        render.index("set_candidate(resolved, data_root, seedVal)"))

    def test_module_coverage(self):
        client = ROOT / "src/luminumbra_client"
        source = (client / "main_client.cpp").read_text(encoding="utf-8")
        registry = (client / "debug/DeveloperWidgetRegistry.cpp").read_text(encoding="utf-8")
        adapters = set(re.findall(r'widgetServices\["([^"]+)"\]', source))
        builtins = set(re.findall(r'add\(\s*"([^"]+)"', registry))
        self.assertIn("assets.animations", builtins)
        self.assertEqual(adapters | {"shader.reload", "console.help"}, builtins)
        self.assertNotIn("ImGui::Begin(", (client / "app/DebugOverlays.cpp").read_text(encoding="utf-8"))


def run_tests():
    try:
        # The running script (sys.modules["__main__"]) owns the suite, also when imported by a sibling recipe test.
        if "--command-partition" in sys.argv:
            index = sys.argv.index("--command-partition")
            partition = int(sys.argv[index + 1])
            del sys.argv[index:index + 2]
            suite = command_partition(unittest.defaultTestLoader.loadTestsFromModule(sys.modules["__main__"]), partition)
            result = SourceFixtureRunner().run(suite)
            raise SystemExit(not result.wasSuccessful())
        unittest.main(module="__main__", testRunner=SourceFixtureRunner)
    except FixtureUnavailable as error:
        print(f"UNAVAILABLE: RmlUiFixture: {error}", file=sys.stderr)
        raise SystemExit(2) from error


if __name__ == "__main__":
    run_tests()
