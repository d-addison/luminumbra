#!/usr/bin/env python3
"""Fast capture regressions using only synthetic files and an in-process runner."""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import struct
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import capture_active_regions as capture
import check_active_regions as check
from test_fixture_hash import directory_link, remove_directory_link

HASH = "0123456789abcdef"
EFFECTIVE = {"active_regions": True, "plant_growth": True, "future_gate": True,
             "finite_hydrology": True, "weather_rain": True}
LOADER_SOURCES = ("binary", "dump_binary", "library")
LOADER_MATRIX_METHODS = (
    "test_linux_runpath_refusals_precede_invocations_and_publication",
    "test_linux_interpreter_refusals_precede_invocations_and_publication",
)


def encoded(value):
    return (json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n").encode()


def elf(*, tags=(), dependency=None, runpaths=(), interpreters=(), dynamic=True, wide=True, endian="<"):
    """Minimal ELF metadata for loader checks; never executed by these tests."""
    header_format = endian + ("HHIQQQIHHHHHH" if wide else "HHIIIIIHHHHHH")
    ph_format = endian + ("IIQQQQQQ" if wide else "IIIIIIII")
    dyn_format = endian + ("qQ" if wide else "iI")
    header_size = 16 + struct.calcsize(header_format)
    ph_size = struct.calcsize(ph_format)
    count = 1 + int(dynamic) + len(interpreters)
    start = header_size + count * ph_size
    strings = (dependency + b"\0") if dependency is not None else b""
    dynamic_tags = list(tags)
    if dependency is not None:
        dynamic_tags.append((1, 0))
    for runpath in runpaths:
        dynamic_tags.append((29, len(strings)))
        strings += runpath + b"\0"
    if strings:
        dynamic_tags += [(5, 4096 + start), (10, len(strings))]
    table_bytes = b"".join(struct.pack(dyn_format, *tag) for tag in dynamic_tags + [(0, 0)]) if dynamic else b""
    size = start + len(strings) + len(table_bytes) + sum(map(len, interpreters))
    ident = b"\x7fELF" + bytes([2 if wide else 1, 1 if endian == "<" else 2, 1]) + bytes(9)
    header = struct.pack(header_format, 2, 62 if wide else 3, 1, 0, header_size,
                         0, 0, header_size, ph_size, count, 0, 0, 0)
    segments = [(1, 0, 4096, size)]
    if dynamic:
        segments.append((2, start + len(strings), 0, len(table_bytes)))
    offset = start + len(strings) + len(table_bytes)
    for interpreter in interpreters:
        segments.append((3, offset, 0, len(interpreter)))
        offset += len(interpreter)
    headers = []
    for kind, offset, address, length in segments:
        row = ((kind, 4, offset, address, 0, length, length, 1) if wide
               else (kind, offset, address, 0, length, length, 4, 1))
        headers.append(struct.pack(ph_format, *row))
    return ident + header + b"".join(headers) + strings + table_bytes + b"".join(interpreters)


def invalid_interpreter_elfs(*, wide=True, endian="<"):
    approved = b"/lib64/ld-linux-x86-64.so.2\0"
    cases = {
        "custom": elf(interpreters=[b"/opt/custom/ld.so\0"], wide=wide, endian=endian),
        "custom-without-dynamic": elf(interpreters=[b"/opt/custom/ld.so\0"], dynamic=False,
                                      wide=wide, endian=endian),
        "duplicate": elf(interpreters=[approved, approved], wide=wide, endian=endian),
        "unterminated": elf(interpreters=[approved[:-1]], wide=wide, endian=endian),
        "empty-segment": elf(interpreters=[b""], wide=wide, endian=endian),
        "empty-path": elf(interpreters=[b"\0"], wide=wide, endian=endian),
        "beyond-read-bound": elf(interpreters=[b"x" * 4096 + b"\0"], wide=wide, endian=endian),
    }
    raw = elf(interpreters=[approved], wide=wide, endian=endian)
    header_size, ph_size = (64, 56) if wide else (52, 32)
    # PT_INTERP follows PT_LOAD and PT_DYNAMIC. Mutate its file range fields.
    for name, field, value in (("outside-file", 8 if wide else 4, len(raw) + 1),
                                ("segment-past-eof", 32 if wide else 16, len(approved) + 1),
                                ("nul-outside-segment", 32 if wide else 16, len(approved) - 1)):
        changed = bytearray(raw)
        struct.pack_into(endian + ("Q" if wide else "I"), changed, header_size + 2 * ph_size + field, value)
        cases[name] = bytes(changed)
    return cases


def trace(ticks=2):
    value = {"schema": "luminumbra.region_schedule_trace.v1",
             "ticks": [{"tick": tick, "digest": HASH} for tick in range(1, ticks + 1)]}
    checksum = 14695981039346656037
    for byte in json.dumps(value, sort_keys=True, separators=(",", ":")).encode():
        checksum = ((checksum ^ byte) * 1099511628211) % 2**64
    return dict(value, checksum=f"{checksum:016x}")


def region(payload=b"edit", *, block=None, others=()):
    # Literal-only LZ4 blocks keep fixtures independent of external codecs.
    def literal(raw):
        size = len(raw)
        extra = size - 15
        prefix = bytes([min(size, 15) << 4])
        if size >= 15:
            prefix += b"\xff" * (extra // 255) + bytes([extra % 255])
        return prefix + raw
    records = [(7, payload, literal(payload) if block is None else block)]
    records.extend((identity, raw, literal(raw)) for identity, raw in others)
    headers = b"".join(struct.pack("<QBBII", identity, 0, 0, len(raw), len(compressed))
                       for identity, raw, compressed in records)
    return (b"LMR1" + struct.pack("<HH", 2, len(records)) + headers
            + b"".join(compressed for _, _, compressed in records))


def receipt(ledger, member=None):
    member = region() if member is None else member
    files = [{"path": "chunks/edited.bin", "size": len(member), "sha256": hashlib.sha256(member).hexdigest()},
             {"path": "chunks/region/active-regions.arl", "size": len(ledger),
              "sha256": hashlib.sha256(ledger).hexdigest()}]
    lines = "".join(f"{row['path']}\0{row['size']}\0{row['sha256']}\n" for row in files)
    return {"schema": "luminumbra.save_receipt.v1", "files": files, "file_count": len(files),
            "total_bytes": sum(row["size"] for row in files),
            "tree_digest": hashlib.sha256(lines.encode()).hexdigest()}


class FakeRunner:
    def __init__(self, dump):
        self.dump = dump
        self.calls = []
        self.fail = None
        self.omit = None
        self.dirty = False
        self.hook = None

    def __call__(self, argv, **kwargs):
        self.calls.append((argv, kwargs))
        if argv[0] == "git":
            stdout = ("a" * 40 + "\n") if argv[1] == "rev-parse" else (" M source\n" if self.dirty else "")
            return subprocess.CompletedProcess(argv, 0, stdout=stdout)
        if self.hook:
            self.hook(argv, kwargs)
        if len(argv) == 2:
            kwargs["stdout"].write(encoded(self.dump))
            return subprocess.CompletedProcess(argv, 0)
        mode = next(name for name, flag in (("record", "--record"), ("replay", "--replay"),
                                            ("moving", "--smoke-moving")) if flag in argv)
        if self.fail == mode:
            return subprocess.CompletedProcess(argv, 3)
        def option(name):
            return argv[argv.index(name) + 1]
        worker = kwargs["env"]["LUMINUMBRA_JOB_WORKERS"]
        kwargs["stdout"].write(f"JobSystem started with {worker} threads.\r\n".encode())
        ticks = int(option("--ticks")) if mode != "replay" else self.ticks
        if mode == "record":
            self.ticks = ticks
            replay = Path(option("--record"))
            if self.omit != "recording":
                replay.write_bytes(b"LREC1synthetic")
            if self.omit != "trace":
                Path(str(replay) + ".regions.json").write_bytes(encoded(trace(ticks)))
            if self.omit != "completion":
                kwargs["stdout"].write(f"record: wrote stream ({ticks} ticks, {ticks} input records, "
                                       f"{(ticks + 29) // 30} checkpoints, end_hash={HASH})\r\n".encode())
        elif mode == "replay":
            artifact = {"schema": "luminumbra.replay_roundtrip.v1", "passed": True, "diverged": False,
                        "engine_version": "1", "replayed_engine_version": "1",
                        "start_world_hash_match": True, "end_hash_match": True,
                        "preset": "default", "seed": "1337", "tick_count": ticks,
                        "ticks_replayed": ticks, "input_records": ticks,
                        "checkpoints_verified": (ticks + 29) // 30,
                        "start_world_hash": HASH, "end_world_hash": HASH}
            if self.omit != "replay":
                Path(option("--artifact")).write_bytes(encoded(artifact))
        else:
            sub = dict.fromkeys(("terrain", "water", "entities", "wind", "weather", "aether",
                                 "aether_state", "scents", "ecology", "plants"), HASH)
            sub["water"] = HASH + "|waterSimCursor:v1:" + HASH
            for key in ("aether_state", "scents", "plants"):
                sub[key] = ""
            runs = [{"ok": True, "ticks_executed": ticks, "world_hash": HASH, "sub_hashes": sub}] * 2
            artifact = {"schema": "luminumbra.server_tick.v1", "passed": True, "deterministic": True,
                        "sub_hashes_match": True, "world_hash": HASH, "world_hash_replay": HASH,
                        "effective_simulation": EFFECTIVE, "preset": "default", "seed": "1337",
                        "surface_radius": 1, "collision_radius": 1, "ticks_requested": ticks, "runs": runs,
                        "availability_trace_match": False,
                        "availability_trace": [{"tick": tick, "avail": f"{int(worker):016x}"}
                                               for tick in range(1, ticks + 1)]}
            if self.omit != "moving":
                Path(option("--artifact")).write_bytes(encoded(artifact))
        return subprocess.CompletedProcess(argv, 0)


def fixture(base):
    repository, root = base / "repository", base / "runtime root"
    repository.mkdir()
    (root / "data/common").mkdir(parents=True)
    (root / "worlds/atlas/presets").mkdir(parents=True)
    systems = {"sim": {key: {"enabled": True} for key in ("active_regions", "plant_growth", "future_gate")}}
    (root / "data/common/systems.json").write_bytes(encoded(systems))
    for preset in ("default", "mountains", "archipelago"):
        (root / "worlds/atlas/presets" / (preset + ".json")).write_bytes(b"{}\n")
    binary, dump_binary = base / "server", base / "exporter"
    binary.write_bytes(elf())
    dump_binary.write_bytes(elf())
    ledger = b"synthetic ledger"
    dump = {"schema": "luminumbra.active_regions_dump.v1", "source_version": 3,
            "source_bytes": len(ledger), "tick": 2, "header_tick": 2,
            "config": {"work_limit": 2**64 - 1, "hold_ticks": 30, "reduced_shift": 1},
            "records": [{"edited": True}]}
    runner = FakeRunner(dump)
    args = argparse.Namespace(repository=repository, root=root, binary=binary, dump_binary=dump_binary,
                              evidence_dir=base / "evidence", tour=base / "tour/tour.json",
                              preset="default", seed="1337", ticks=2)
    with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
        identity = capture.identities(repository, root, binary, dump_binary, "default", runner)
    args.tour.parent.mkdir()
    tour = {"schema": "luminumbra.active_region_tour.v2", "identity": identity,
            "save_root": (base / "saved-world").as_posix(),
            "effective_simulation": EFFECTIVE, "worker_count": 1,
            "configuration": {"preset": "default", "seed": "1337", "ticks": 2,
                              "surface_radius": 1, "collision_radius": 1, "autosave_ticks": 30},
            "edited_payload": {"path": "chunks/edited.bin", "record_id": 7, "size": 4,
                               "sha256": hashlib.sha256(b"edit").hexdigest()},
            "stages": [], "ledger": "ledger.arl", "ledger_dump": "dump.json"}
    for name in check.TOUR_STAGES:
        stage = {"name": name, "identity": identity, "worker_count": 1, "verified": True,
                 "payload_sha256": tour["edited_payload"]["sha256"], "command": ["tour-driver", name],
                 "returncode": 0, "environment": {"LUMINUMBRA_JOB_WORKERS": "1", "LUMINUMBRA_JOB_THROTTLE": "0"},
                 "log": name + ".log"}
        (args.tour.parent / stage["log"]).write_bytes(b"verified boundary\n")
        if name in check.TOUR_STAGES[2:]:
            stage["receipt"] = name + ".json"
            stage["saved_member"] = name + ".bin"
            stage["payload_offset"] = 0
            stage["saved_member_sha256"] = hashlib.sha256(region()).hexdigest()
            (args.tour.parent / stage["saved_member"]).write_bytes(region())
            (args.tour.parent / stage["receipt"]).write_bytes(encoded(receipt(ledger)))
        tour["stages"].append(stage)
    (args.tour.parent / "ledger.arl").write_bytes(ledger)
    (args.tour.parent / "dump.json").write_bytes(encoded(dump))
    args.tour.write_bytes(encoded(tour))
    runner.calls.clear()
    return args, runner


def run_capture(args, runner):
    with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
        return capture.capture(args, runner)


class ActiveRegionCaptureContract(unittest.TestCase):
    def test_source_identities_refuse_oversized_content_before_capture(self):
        with tempfile.TemporaryDirectory() as temp:
            args, runner = fixture(Path(temp))
            (args.root / "data/common/large.bin").write_bytes(b"x" * 257)
            with mock.patch("fixture_hash.MAX_FIXTURE_FILE_BYTES", 256, create=True), \
                    self.assertRaisesRegex(ValueError, "oversized fixture file"):
                capture.capture(args, runner)
            self.assertFalse(args.evidence_dir.exists())
            self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    def test_each_invocation_isolates_inherited_loader_environment(self):
        with tempfile.TemporaryDirectory() as temp:
            args, runner = fixture(Path(temp))
            inherited = {"LD_LIBRARY_PATH": "/inherited/sdk", "LD_PRELOAD": "inherited.so",
                         "LD_AUDIT": "audit.so", "DYLD_LIBRARY_PATH": "/inherited/mac",
                         "DYLD_INSERT_LIBRARIES": "inherited.dylib", "DYLD_FRAMEWORK_PATH": "/frameworks"}
            with mock.patch.dict(os.environ, inherited):
                before = dict(os.environ)
                self.assertTrue(run_capture(args, runner)["passed"])
                self.assertEqual(dict(os.environ), before)
            native = [(argv, kw) for argv, kw in runner.calls if argv[0] != "git"]
            self.assertEqual(len(native), 10)
            for argv, kwargs in native:
                env = kwargs["env"]
                if os.name == "nt":
                    self.assertEqual({key: env[key] for key in inherited}, inherited)
                else:
                    for key in inherited.keys() - {"LD_LIBRARY_PATH"}:
                        self.assertNotIn(key, env)
                    if sys.platform.startswith("linux"):
                        self.assertEqual(env["LD_LIBRARY_PATH"], str(Path(argv[0]).parent))
                    else:
                        self.assertNotIn("LD_LIBRARY_PATH", env)

    def test_loader_platform_and_directory_refusals(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            binary.write_bytes(elf())
            (binary.parent / "library.so").write_bytes(elf())
            windows = types.SimpleNamespace(**(vars(os) | {"name": "nt"}))
            with mock.patch.object(capture, "os", windows):
                self.assertEqual(capture.loader_environment(binary), {})
            posix = types.SimpleNamespace(**(vars(os) | {"name": "posix"}))
            with mock.patch.object(capture, "os", posix):
                for platform in ("darwin", "freebsd"):
                    with self.subTest(platform=platform), mock.patch.object(capture.sys, "platform", platform):
                        with self.assertRaisesRegex(ValueError, "cannot isolate staged libraries"):
                            capture.loader_environment(binary)
                if sys.platform.startswith("linux"):
                    with mock.patch.object(capture.sys, "platform", "linux"):
                        for delimiter in (":", ";", "$"):
                            unsafe = binary.parent / ("unsafe" + delimiter) / binary.name
                            with self.subTest(delimiter=delimiter), \
                                    self.assertRaisesRegex(ValueError, "unsafe staged library directory"):
                                capture.loader_environment(unsafe)
                        (binary.parent / "library.so").write_bytes(b"unknown library format")
                        with self.assertRaisesRegex(ValueError, "unsupported executable/library format"):
                            capture.loader_environment(binary)
                        alias = binary.parent / "library.so.1"
                        shared = elf(dependency=b"library.so.1", tags=[(14, 0)])
                        (binary.parent / "library.so").write_bytes(shared)
                        with self.assertRaisesRegex(ValueError, "SONAME missing from staged set"):
                            capture.loader_environment(binary)
                        alias.write_bytes(shared)
                        self.assertEqual(capture.loader_environment(binary), {"LD_LIBRARY_PATH": str(binary.parent)})
                        alias.unlink()
                (binary.parent / "library.so").unlink()
                with mock.patch.object(capture.sys, "platform", "darwin"):
                    self.assertEqual(capture.loader_environment(binary), {})

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires native Linux staging paths")
    def test_linux_loader_checks_both_executables_and_libraries_before_publication(self):
        posix = types.SimpleNamespace(**(vars(os) | {"name": "posix"}))
        for selected in ("binary", "dump_binary", "library"):
            with self.subTest(selected=selected), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                source = args.binary.parent / "libnetwork.so" if selected == "library" else getattr(args, selected)
                source.write_bytes(elf(tags=[(15, 0)]))
                tour = check.parse(args.tour.read_bytes())
                with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
                    identity = capture.identities(args.repository, args.root, args.binary, args.dump_binary,
                                                  "default", runner)
                tour["identity"] = identity
                args.tour.write_bytes(encoded(tour))
                with mock.patch.object(capture, "os", posix), \
                        mock.patch.object(capture.sys, "platform", "linux"), \
                        self.assertRaisesRegex(ValueError, "cannot isolate Linux dependencies"):
                    run_capture(args, runner)
                self.assertFalse(args.evidence_dir.exists())
                self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    def assert_loader_refusal_before_publication(self, args, runner, message, retained_inputs,
                                                 *, snapshot_directory=None):
        tour = check.parse(args.tour.read_bytes())
        with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
            tour["identity"] = capture.identities(args.repository, args.root, args.binary,
                                                  args.dump_binary, "default", runner)
        for stage in tour["stages"]:
            stage["identity"] = tour["identity"]
        args.tour.write_bytes(encoded(tour))
        original_read = check.read

        def read(root, name, *, limit=check.MAX_FILE):
            # The matrix mutates only executable/ELF bytes. Its thirteen retained
            # tour artifacts are immutable and were admitted once by the owning reader.
            if root == args.tour.parent and name in retained_inputs:
                raw = retained_inputs[name]
                self.assertLessEqual(len(raw), limit)
                return raw
            return original_read(root, name, limit=limit)

        with mock.patch.object(check, "read", side_effect=read), self.assertRaisesRegex(ValueError, message):
            if snapshot_directory is None:
                run_capture(args, runner)
            else:
                with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
                    capture.capture_snapshot(args, runner, snapshot_directory)
        self.assertFalse(args.evidence_dir.exists())
        self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires native Linux staging paths")
    def test_linux_runpath_refusals_precede_invocations_and_publication(self):
        cases = {
            "absolute-empty-sdk": [b"/sdk"], "origin-parent": [b"$ORIGIN/../sdk"],
            "braced-origin-parent": [b"${ORIGIN}/../sdk"], "origin-dot": [b"$ORIGIN/."],
            "search-list": [b"$ORIGIN:/sdk"], "semicolon-list": [b"/sdk/a;/sdk/b"],
            "empty": [b""], "leading-empty": [b":$ORIGIN"], "trailing-empty": [b"$ORIGIN:"],
            "middle-empty": [b"$ORIGIN::$ORIGIN"], "semicolon-empty": [b"$ORIGIN;:$ORIGIN"],
            "relative": [b"sdk"], "origin-relative": [b"sdk/$ORIGIN"], "lib-token": [b"$LIB"],
            "platform-token": [b"/${PLATFORM}"], "unknown-token": [b"/$UNKNOWN"],
            "origin-suffix-token": [b"/$ORIGIN_suffix"], "double-slash": [b"$ORIGIN//"],
            "duplicate": [b"$ORIGIN", b"${ORIGIN}"], "staged-parent-detour": None,
        }
        for selected in getattr(self, "loader_sources", LOADER_SOURCES):
            with tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                retained_inputs = {path.name: check.read(args.tour.parent, path.name)
                                   for path in args.tour.parent.iterdir() if path != args.tour}
                source = args.binary.parent / "libouter.so" if selected == "library" else getattr(args, selected)
                for case, runpaths in cases.items():
                    with self.subTest(selected=selected, case=case):
                        runner.calls.clear()
                        args.evidence_dir = Path(temp) / ("evidence-" + case)
                        snapshot = None
                        if case == "staged-parent-detour":
                            snapshot = Path(temp) / "snapshot"
                            snapshot.mkdir()
                            name = b"exporter" if selected == "dump_binary" else b"server"
                            staged = os.fsencode(snapshot) + b"/" + name
                            runpaths = [staged + b"/../" + name]
                        # No dependency candidates are needed for a strict refusal.
                        dependency = None if case == "absolute-empty-sdk" else b"libnetwork.so"
                        source.write_bytes(elf(dependency=dependency, runpaths=runpaths))
                        message = "ambiguous RUNPATH" if case == "duplicate" else "RUNPATH outside staged directory"
                        self.assert_loader_refusal_before_publication(args, runner, message, retained_inputs,
                                                                      snapshot_directory=snapshot)

    def test_linux_runpath_allows_only_literal_staged_directory(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            # Absolute POSIX staged paths are tested on Linux; native drive-letter
            # paths are not ELF directory spellings on Windows.
            runpaths = [b"$ORIGIN", b"${ORIGIN}", b"$ORIGIN/", b"${ORIGIN}/", b"$ORIGIN:${ORIGIN}/"]
            if sys.platform.startswith("linux"):
                runpaths += [os.fsencode(binary.parent), os.fsencode(binary.parent) + b"/"]
            for runpath in runpaths:
                for dependency in (None, b"libnetwork.so"):
                    with self.subTest(runpath=runpath, dependency=dependency):
                        binary.write_bytes(elf(dependency=dependency, runpaths=[runpath]))
                        capture.check_linux_loader(binary)
                        capture.check_linux_loader(binary, library_names={b"server", b"libnetwork.so"})
            if sys.platform.startswith("linux"):
                staged = os.fsencode(binary.parent)
                for runpath in (staged + b"/../" + os.fsencode(binary.parent.name), staged + b"/.",
                                staged + b"//"):
                    binary.write_bytes(elf(runpaths=[runpath]))
                    with self.subTest(runpath=runpath), \
                            self.assertRaisesRegex(ValueError, "RUNPATH outside staged directory"):
                        capture.check_linux_loader(binary)
            # A terminator at byte 4095 is readable, but does not make an external path safe.
            binary.write_bytes(elf(runpaths=[b"/" * 4095]))
            with self.assertRaisesRegex(ValueError, "RUNPATH outside staged directory"):
                capture.check_linux_loader(binary, library_names=set())

    def test_linux_runpath_checks_both_elf_classes_endians_and_tag_orders(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            dependency = b"libnetwork.so"
            runpath = b"/sdk"
            for wide in (False, True):
                for endian in ("<", ">"):
                    for runpath_first in (False, True):
                        raw = bytearray(elf(wide=wide, endian=endian, dependency=dependency, runpaths=[runpath]))
                        if runpath_first:
                            header_size, ph_size, stride = (64, 56, 16) if wide else (52, 32, 8)
                            start = header_size + 2 * ph_size + len(dependency) + len(runpath) + 2
                            first, second = raw[start:start + stride], raw[start + stride:start + 2 * stride]
                            raw[start:start + 2 * stride] = second + first
                        binary.write_bytes(raw)
                        with self.subTest(wide=wide, endian=endian, runpath_first=runpath_first), \
                                self.assertRaisesRegex(ValueError, "RUNPATH outside staged directory"):
                            capture.check_linux_loader(binary)

    def test_linux_runpath_metadata_reads_are_bounded_and_fail_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            for raw in (elf(tags=[(29, 0)]), elf(tags=[(29, 4096)], dependency=b"lib.so"),
                        elf(runpaths=[b"$ORIGIN"], tags=[(5, 0)]),
                        elf(runpaths=[b"/" + b"x" * 4095]),
                        elf(runpaths=[b"relative"]), elf(runpaths=[b"$LIB"]),
                        elf(runpaths=[b"$ORIGIN", b"$ORIGIN"])):
                binary.write_bytes(raw)
                with self.subTest(raw=raw[-40:]), self.assertRaisesRegex(ValueError, "cannot isolate Linux"):
                    capture.check_linux_loader(binary)
            binary.write_bytes(elf(runpaths=[b"$ORIGIN"]))
            reader = capture.open_regular
            for failure in ("partial", "unreadable"):
                @contextlib.contextmanager
                def failing_string(root, path):
                    with reader(root, path) as stream:
                        wrapped = mock.Mock(wraps=stream)

                        def read(count):
                            self.assertLessEqual(count, 4096)
                            if stream.tell() == 176:  # ELF64 header and two program headers.
                                if failure == "unreadable":
                                    raise PermissionError("unreadable RUNPATH")
                                return stream.read(count)[:-1]
                            return stream.read(count)

                        wrapped.read.side_effect = read
                        yield wrapped

                with self.subTest(failure=failure), mock.patch.object(capture, "open_regular", failing_string), \
                        self.assertRaises((ValueError, PermissionError)):
                    capture.check_linux_loader(binary)

    def test_linux_runpath_refuses_external_paths_without_probing(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            binary.write_bytes(elf(dependency=b"libnetwork.so", runpaths=[b"/sdk"]))
            original = os.lstat

            def no_external_probe(path, *args, **kwargs):
                self.assertNotEqual(os.fsencode(path).split(b"/")[1:2], [b"sdk"])
                return original(path, *args, **kwargs)

            with mock.patch.object(capture.os, "lstat", no_external_probe):
                for names in ({b"server"}, {b"server", b"libnetwork.so"}):
                    with self.subTest(names=names), \
                            self.assertRaisesRegex(ValueError, "RUNPATH outside staged directory"):
                        capture.check_linux_loader(binary, library_names=names)

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires native Linux staging paths")
    def test_linux_interpreter_refusals_precede_invocations_and_publication(self):
        for selected in getattr(self, "loader_sources", LOADER_SOURCES):
            with tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                retained_inputs = {path.name: check.read(args.tour.parent, path.name)
                                   for path in args.tour.parent.iterdir() if path != args.tour}
                source = args.binary.parent / "libouter.so" if selected == "library" else getattr(args, selected)
                for case, raw in invalid_interpreter_elfs().items():
                    with self.subTest(selected=selected, case=case):
                        runner.calls.clear()
                        args.evidence_dir = Path(temp) / ("evidence-" + case)
                        source.write_bytes(raw)
                        self.assert_loader_refusal_before_publication(args, runner, "cannot isolate Linux dependencies",
                                                                      retained_inputs)

    def test_linux_interpreters_and_static_objects_in_both_elf_classes_and_byte_orders(self):
        approved = (b"/lib64/ld-linux-x86-64.so.2", b"/lib/ld-linux-aarch64.so.1",
                    b"/lib/ld-linux-armhf.so.3", b"/lib/ld-linux.so.2")
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            for wide in (False, True):
                for endian in ("<", ">"):
                    for dynamic in (False, True):
                        for interpreter in (None, *approved):
                            with self.subTest(wide=wide, endian=endian, dynamic=dynamic, interpreter=interpreter):
                                binary.write_bytes(elf(wide=wide, endian=endian, dynamic=dynamic,
                                                       interpreters=[] if interpreter is None else [interpreter + b"\0"]))
                                capture.check_linux_loader(binary)
                    for case, raw in invalid_interpreter_elfs(wide=wide, endian=endian).items():
                        binary.write_bytes(raw)
                        message = ("invalid ELF interpreter range" if case in (
                            "empty-segment", "outside-file", "segment-past-eof") else "unsupported program interpreter")
                        with self.subTest(wide=wide, endian=endian, case=case), self.assertRaisesRegex(ValueError, message):
                            capture.check_linux_loader(binary)

    def test_linux_interpreter_reads_are_bounded_and_fail_closed(self):
        approved = b"/lib64/ld-linux-x86-64.so.2\0"
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            binary.write_bytes(elf(interpreters=[approved + b"x" * 4096]))
            reader = capture.open_regular
            for failure in (None, "partial", "unreadable"):
                @contextlib.contextmanager
                def interpreter_reader(root, path):
                    with reader(root, path) as stream:
                        wrapped = mock.Mock(wraps=stream)

                        def read(count):
                            self.assertLessEqual(count, 4096)
                            if stream.tell() == 248:  # ELF64 header, three headers, DT_NULL.
                                self.assertEqual(count, 4096)
                                if failure == "unreadable":
                                    raise PermissionError("unreadable interpreter")
                                if failure == "partial":
                                    return stream.read(count)[:-1]
                            return stream.read(count)

                        wrapped.read.side_effect = read
                        yield wrapped

                with self.subTest(failure=failure), mock.patch.object(capture, "open_regular", interpreter_reader):
                    if failure is None:
                        capture.check_linux_loader(binary)
                    else:
                        with self.assertRaises((ValueError, PermissionError)):
                            capture.check_linux_loader(binary)

    def test_linux_loader_metadata_and_import_refusals(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "server"
            for wide in (False, True):
                for endian in ("<", ">"):
                    for dependency in (None, b"libnetwork.so"):
                        for runpath in (b"$ORIGIN", b"${ORIGIN}/"):
                            binary.write_bytes(elf(wide=wide, endian=endian, dependency=dependency,
                                                   runpaths=[runpath]))
                            capture.check_linux_loader(binary)
            for tag in (15, 0x6FFFFEFB, 0x6FFFFEFC, 0x7FFFFFFD, 0x7FFFFFFF):
                binary.write_bytes(elf(tags=[(tag, 0)]))
                with self.subTest(tag=tag), self.assertRaisesRegex(ValueError, "RPATH/audit/filter"):
                    capture.check_linux_loader(binary)
            for name in (b"/sdk/lib.so", b"../lib.so", b"$ORIGIN", b"", b"x" * 4096):
                binary.write_bytes(elf(dependency=name))
                with self.subTest(name=name[:20]), self.assertRaisesRegex(ValueError, "invalid import"):
                    capture.check_linux_loader(binary)
            for raw in (b"", b"unknown format" * 3, elf()[:30], elf()[:-1],
                        elf(tags=[(1, 0)]), elf(dependency=b"lib.so", tags=[(5, 0)]),
                        elf(tags=[(1, 0), (5, 0), (10, 1)]),
                        elf(tags=[(1, 100), (5, 4096), (10, 1)]),
                        elf(tags=[(1, 0), (5, 4096), (10, 2**32)])):
                binary.write_bytes(raw)
                with self.subTest(raw=raw[:20]), self.assertRaisesRegex(ValueError, "cannot isolate Linux"):
                    capture.check_linux_loader(binary)
            malformed = []
            for offset, fmt, value in ((54, "H", 0), (56, "H", 4097),
                                       (64, "I", 2), (152, "Q", 15),
                                       (152, "Q", 4097 * 16), (176, "q", 1)):
                raw = bytearray(elf())
                struct.pack_into("<" + fmt, raw, offset, value)
                malformed.append(raw)
            for raw in malformed:
                binary.write_bytes(raw)
                with self.subTest(metadata=bytes(raw)), \
                        self.assertRaisesRegex(ValueError, "cannot isolate Linux"):
                    capture.check_linux_loader(binary)
            static = bytearray(elf()[:64])
            struct.pack_into("<H", static, 56, 0)
            binary.write_bytes(static)
            capture.check_linux_loader(binary)
            binary.write_bytes(elf())
            with mock.patch.object(capture, "open_regular", side_effect=PermissionError("denied")), \
                    self.assertRaises(PermissionError):
                capture.check_linux_loader(binary)
            reader = capture.open_regular

            @contextlib.contextmanager
            def partial(root, path):
                with reader(root, path) as stream:
                    wrapped = mock.Mock(wraps=stream)
                    wrapped.read.side_effect = lambda count: stream.read(count)[:-1]
                    yield wrapped

            with mock.patch.object(capture, "open_regular", partial), \
                    self.assertRaisesRegex(ValueError, "truncated ELF"):
                capture.check_linux_loader(binary)

    def test_staged_libraries_are_copied_and_bound_for_both_executables(self):
        for filename in ("network.DLL", "libnetwork.so", "libnetwork.so.1", "libnetwork.dylib"):
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as temp:
                args, _ = fixture(Path(temp))
                library = args.binary.parent / filename
                library.write_bytes(b"original library")
                (args.binary.parent / "ignored.txt").write_bytes(b"not a library")
                target = Path(temp) / "snapshot"
                target.mkdir()
                _, binary, exporter = capture.snapshot_inputs(args.root, args.binary, args.dump_binary, target)
                for executable in (binary, exporter):
                    staged = executable.parent / filename
                    self.assertEqual(staged.read_bytes(), b"original library")
                    self.assertNotEqual(staged, library)
                    self.assertFalse((staged.parent / "ignored.txt").exists())
                    self.assertEqual(capture.library_identity(executable), capture.library_identity(args.binary))

    def test_changed_source_or_snapshot_libraries_refuse_publication(self):
        for changed in ("source", "snapshot"):
            with self.subTest(changed=changed), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                library = args.binary.parent / "network.dll"
                library.write_bytes(elf())
                tour = check.parse(args.tour.read_bytes())
                with mock.patch.object(capture, "resolved_fixture_hash", return_value="b" * 64):
                    identity = capture.identities(args.repository, args.root, args.binary, args.dump_binary,
                                                  "default", runner)
                tour["identity"] = identity
                for stage in tour["stages"]:
                    stage["identity"] = identity
                args.tour.write_bytes(encoded(tour))

                def change_library(argv, kwargs):
                    if len(argv) != 2:
                        return
                    target = library if changed != "snapshot" else Path(argv[0]).parent / library.name
                    target.chmod(0o600)
                    target.write_bytes(b"replaced")
                runner.hook = change_library
                with self.assertRaisesRegex(ValueError, "identity changed"):
                    run_capture(args, runner)
                self.assertFalse((args.evidence_dir / "capture.json").exists())

    def test_library_identity_binds_names_empty_sets_and_additions(self):
        with tempfile.TemporaryDirectory() as temp:
            args, _ = fixture(Path(temp))
            empty = capture.library_identity(args.binary)
            library = args.binary.parent / "network.dll"
            library.write_bytes(b"library")
            added = capture.library_identity(args.binary)
            self.assertNotEqual(added, empty)
            library.rename(library.with_name("renamed.dll"))
            self.assertNotEqual(capture.library_identity(args.binary), added)
            library.with_name("renamed.dll").unlink()
            self.assertEqual(capture.library_identity(args.binary), empty)
            library.write_bytes(b"1234")
            library.with_name("second.dll").write_bytes(b"5678")
            with mock.patch.object(check, "MAX_TOTAL", 7), self.assertRaisesRegex(ValueError, "oversized"):
                capture.library_identity(args.binary)

    def test_optional_placement_defaults_and_escape_in_runtime_snapshot(self):
        for state in ("missing", "escape", "required"):
            with self.subTest(state=state), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                name = "pieces.json" if state == "required" else "placement.json"
                placement = args.root / "data/common/structures/tree" / name
                placement.parent.mkdir(parents=True)
                destination = (Path(temp) / "missing" if state == "escape"
                               else placement.parent / "missing")
                directory_link(placement, destination)
                try:
                    if state == "missing":
                        self.assertTrue(run_capture(args, runner)["passed"])
                    else:
                        with self.assertRaises((OSError, ValueError)):
                            run_capture(args, runner)
                        self.assertFalse((args.evidence_dir / "capture.json").exists())
                finally:
                    remove_directory_link(placement)

    def test_library_and_content_scans_share_entry_and_byte_bounds(self):
        for failure in ("entries", "depth", "bytes", "directory", "unreadable", "partial"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                args, _ = fixture(Path(temp))
                library = args.binary.parent / "network.dll"
                library.mkdir() if failure == "directory" else library.write_bytes(b"library")
                target = Path(temp) / "snapshot"
                target.mkdir()
                if failure == "entries":
                    # Runtime alone fits; both sibling scans must share its budget.
                    runtime_work = 2 + len(list(capture.fixture_entries(args.root)))
                    patch = mock.patch("fixture_hash.MAX_FIXTURE_ENTRIES", runtime_work)
                elif failure == "depth":
                    deep = args.root / "data/a/b/c/d"
                    deep.mkdir(parents=True)
                    patch = mock.patch("fixture_hash.MAX_FIXTURE_DEPTH", 4)
                elif failure == "bytes":
                    # Content and executables fit, but two library copies do not.
                    size = sum(path.stat().st_size for path in args.root.rglob("*") if path.is_file())
                    size += args.binary.stat().st_size + args.dump_binary.stat().st_size
                    patch = mock.patch.object(check, "MAX_TOTAL", size)
                else:
                    reader = capture.open_regular
                    @contextlib.contextmanager
                    def read_library(root, path):
                        if path != library:
                            with reader(root, path) as stream:
                                yield stream
                        elif failure == "unreadable":
                            raise PermissionError("denied")
                        else:
                            with reader(root, path) as stream:
                                wrapped = mock.Mock(wraps=stream)
                                wrapped.read.return_value = b""
                                yield wrapped
                    patch = mock.patch.object(capture, "open_regular", side_effect=read_library)
                with patch, self.assertRaises((OSError, ValueError)):
                    capture.snapshot_inputs(args.root, args.binary, args.dump_binary, target)

    def test_replaced_and_restored_sources_never_change_executed_snapshots(self):
        with tempfile.TemporaryDirectory() as temp:
            args, runner = fixture(Path(temp))
            # Include a referenced data file outside data/common in the identity.
            dependency = args.root / "data/biomes.json"
            dependency.write_bytes(b"{}\n")
            preset = args.root / "worlds/atlas/presets/default.json"
            preset.write_bytes(encoded({"generation_params": {"biomes": {"table": "biomes.json"}}}))
            tour = check.parse(args.tour.read_bytes())
            identity = capture.identities(args.repository, args.root, args.binary, args.dump_binary,
                                          "default", runner)
            tour["identity"] = identity
            for stage in tour["stages"]:
                stage["identity"] = identity
            args.tour.write_bytes(encoded(tour))
            sources = [args.binary, args.dump_binary, dependency, preset,
                       args.root / "data/common/systems.json"]
            originals = {path: path.read_bytes() for path in sources}
            snapshots = set()

            def replace_sources(argv, kwargs):
                for path in sources:
                    path.write_bytes(b"concurrent replacement")
                try:
                    executable = Path(argv[0])
                    source = args.dump_binary if len(argv) == 2 else args.binary
                    self.assertNotEqual(executable, source)
                    self.assertEqual(executable.read_bytes(), originals[source])
                    snapshots.add(executable.parent.parent)
                    if len(argv) != 2:
                        runtime = Path(argv[argv.index("--root") + 1])
                        self.assertNotEqual(runtime, args.root)
                        for path in sources[2:]:
                            self.assertEqual((runtime / path.relative_to(args.root)).read_bytes(), originals[path])
                finally:
                    for path, raw in originals.items():
                        path.write_bytes(raw)

            runner.hook = replace_sources
            # This race regression uses real resolved content hashes throughout.
            self.assertTrue(capture.capture(args, runner)["passed"])
            self.assertEqual(len(snapshots), 1)
            self.assertTrue(all(not path.exists() for path in snapshots))

    def test_snapshot_refuses_partial_unreadable_oversized_and_changed_inputs(self):
        for failure in ("partial", "growing", "unreadable", "oversized", "changed", "short", "flush", "entries"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                if failure == "unreadable":
                    patch = mock.patch.object(capture, "open_regular", side_effect=PermissionError("denied"))
                elif failure in ("partial", "growing", "oversized", "short", "flush"):
                    if failure in ("partial", "growing"):
                        reader = capture.open_regular
                        @contextlib.contextmanager
                        def changed_stream(root, path):
                            with reader(root, path) as stream:
                                wrapped = mock.Mock(wraps=stream)
                                wrapped.read.return_value = b"" if failure == "partial" else b"x" * 1024
                                yield wrapped
                        patch = mock.patch.object(capture, "open_regular", side_effect=changed_stream)
                    elif failure == "oversized":
                        patch = mock.patch.object(check, "MAX_TOTAL", 1)
                    else:
                        output = mock.MagicMock()
                        output.__enter__.return_value = output
                        output.write.side_effect = lambda block: len(block) - (failure == "short")
                        if failure == "flush":
                            output.flush.side_effect = OSError("flush refused")
                        patch = mock.patch.object(Path, "open", return_value=output)
                elif failure == "entries":
                    patch = mock.patch.object(capture, "fixture_entries", side_effect=ValueError("entry budget"))
                else:
                    original = capture.snapshot_inputs
                    def change_snapshot(*arguments):
                        runtime, binary, exporter = original(*arguments)
                        binary.chmod(0o700)
                        binary.write_bytes(b"changed copy")
                        return runtime, binary, exporter
                    patch = mock.patch.object(capture, "snapshot_inputs", side_effect=change_snapshot)
                with patch:
                    if failure in ("short", "flush", "partial", "growing", "oversized", "unreadable", "entries"):
                        target = Path(temp) / "snapshot"
                        target.mkdir()
                        # Exercise the copy itself so writer mocks do not intercept
                        # source identity reads or cross a subprocess boundary.
                        with mock.patch.object(check, "MAX_TOTAL", 4096 if failure == "growing" else check.MAX_TOTAL):
                            with self.assertRaises((OSError, ValueError)):
                                capture.snapshot_inputs(args.root, args.binary, args.dump_binary, target)
                    else:
                        with self.assertRaisesRegex(ValueError, "snapshot identity mismatch"):
                            run_capture(args, runner)
                self.assertFalse((args.evidence_dir / "capture.json").exists())
                self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    def test_commands_cover_enabled_record_replay_and_moving_flags(self):
        config = {"preset": "mountains", "seed": "seed with spaces", "ticks": 31}
        commands = capture.commands("C:/Program Files/server.exe", "D:/runtime", "D:/evidence/w2", config)
        for argv in commands.values():
            self.assertEqual(argv[0], "C:/Program Files/server.exe")
            self.assertIn("--systems-config", argv)
            self.assertIn("D:/runtime/worlds/atlas/presets/mountains.json", argv)
            self.assertIn("--no-audio", argv)
            self.assertNotIn("--sim-budget-profile", argv)
        self.assertEqual(commands["record"][-2:], ["--record", "D:/evidence/w2/session.lrec"])
        self.assertIn("seed with spaces", commands["record"])
        self.assertNotIn("--ticks", commands["replay"])
        self.assertIn("--smoke-moving", commands["moving"])
        self.assertIn("--avail-trace", commands["moving"])
        self.assertEqual(commands["moving"][commands["moving"].index("--autosave-ticks") + 1], "30")

    def test_capture_complete_and_environment_unchanged(self):
        with tempfile.TemporaryDirectory() as temp:
            args, runner = fixture(Path(temp))
            with mock.patch.dict(os.environ, {"LUMINUMBRA_JOB_WORKERS": "7", "LUMINUMBRA_JOB_THROTTLE": "9",
                                              "LUMINUMBRA_UNKNOWN_OVERRIDE": "1"}):
                before = dict(os.environ)
                result = run_capture(args, runner)
                self.assertTrue(before == dict(os.environ), "capture mutated caller environment")
            self.assertTrue(result["passed"])
            native = [(argv, kw) for argv, kw in runner.calls if argv[0] != "git"]
            self.assertEqual(len(native), 10)
            for argv, kw in native:
                self.assertNotIn("LUMINUMBRA_UNKNOWN_OVERRIDE", kw["env"])
            manifest = check.parse((args.evidence_dir / "capture.json").read_bytes())
            self.assertEqual(check.validate(args.evidence_dir, manifest), result)
            self.assertEqual((args.tour.parent / "ledger.arl").read_bytes(), b"synthetic ledger")
            for _, kw in native:
                self.assertTrue(kw["stdout"].closed)

    def test_failed_and_incomplete_captures_never_publish_manifest(self):
        self.assert_failed_captures(("record", "replay", "moving", "recording"))

    def test_incomplete_artifact_captures_never_publish_manifest(self):
        self.assert_failed_captures(("trace", "completion", "replay-output", "moving-output"))

    def assert_failed_captures(self, failures):
        # All failures consume the same read-only source inputs. Each capture
        # still owns a fresh evidence leaf and a fresh synthetic runner.
        with tempfile.TemporaryDirectory() as temp:
            args, template = fixture(Path(temp))
            for failure in failures:
                with self.subTest(failure=failure):
                    runner = FakeRunner(template.dump)
                    args.evidence_dir = Path(temp) / ("evidence-" + failure)
                    if failure in ("record", "replay", "moving"):
                        runner.fail = failure
                    else:
                        runner.omit = failure.replace("-output", "")
                    before = dict(os.environ)
                    with self.assertRaises((OSError, ValueError)):
                        run_capture(args, runner)
                    self.assertTrue(before == dict(os.environ), "failed capture mutated caller environment")
                    self.assertFalse((args.evidence_dir / "capture.json").exists())
                    flag = {"record": "--record", "recording": "--record", "trace": "--record",
                            "completion": "--record", "replay": "--replay", "replay-output": "--replay",
                            "moving": "--smoke-moving", "moving-output": "--smoke-moving"}[failure]
                    self.assertTrue(any(flag in command for command, _ in runner.calls),
                                    "capture refused before reaching the injected failure")

    def test_refuses_timeout_dirty_source_changed_identity_and_export_mismatch(self):
        for failure in ("timeout", "dirty", "identity", "dump"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                if failure == "dirty":
                    runner.dirty = True
                elif failure == "dump":
                    runner.dump = dict(runner.dump, tick=3)
                else:
                    def hook(argv, kwargs):
                        if len(argv) == 2:
                            return
                        if failure == "timeout":
                            raise subprocess.TimeoutExpired(argv, 600)
                        args.binary.write_bytes(b"changed executable")
                    runner.hook = hook
                with self.assertRaises((ValueError, subprocess.TimeoutExpired)):
                    run_capture(args, runner)
                self.assertFalse((args.evidence_dir / "capture.json").exists())

    def test_destinations_and_existing_evidence_refused(self):
        for destination in ("repository", "runtime", "existing", "runtime-parent", "tour-source", "tour-save"):
            with self.subTest(destination=destination), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                if destination == "repository":
                    args.evidence_dir = args.repository / "evidence"
                elif destination == "runtime":
                    args.evidence_dir = args.root / "evidence"
                elif destination == "runtime-parent":
                    args.evidence_dir = args.root.parent
                elif destination == "tour-source":
                    args.evidence_dir = args.tour.parent / "evidence"
                elif destination == "tour-save":
                    args.evidence_dir = Path(temp) / "saved-world/evidence"
                else:
                    args.evidence_dir.mkdir()
                    (args.evidence_dir / "keep").write_bytes(b"keep")
                with self.assertRaises((OSError, ValueError)):
                    run_capture(args, runner)
                self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    def test_missing_and_mixed_tour_stages_refused(self):
        for failure in ("schema", "missing", "mixed", "unverified", "payload", "receipt", "ledger"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                args, runner = fixture(Path(temp))
                tour = check.parse(args.tour.read_bytes())
                if failure == "schema":
                    tour["schema"] = "luminumbra.active_region_tour.v1"
                elif failure == "missing":
                    tour["stages"].pop()
                elif failure == "mixed":
                    tour["stages"][1]["identity"] = dict(tour["identity"], revision="c" * 40)
                elif failure == "unverified":
                    tour["stages"][0]["verified"] = False
                elif failure == "payload":
                    tour["stages"][2]["payload_sha256"] = "c" * 64
                elif failure == "receipt":
                    (args.tour.parent / "saved.json").unlink()
                else:
                    (args.tour.parent / "ledger.arl").write_bytes(b"different")
                args.tour.write_bytes(encoded(tour))
                with self.assertRaises((OSError, ValueError)):
                    run_capture(args, runner)
                self.assertFalse((args.evidence_dir / "capture.json").exists())
                self.assertFalse(any("--record" in argv for argv, _ in runner.calls))
                if failure == "schema":
                    self.assertFalse(any(argv[0] != "git" for argv, _ in runner.calls))

    def test_final_publication_failure_keeps_only_diagnostic_pending_file(self):
        with tempfile.TemporaryDirectory() as temp:
            args, runner = fixture(Path(temp))
            with mock.patch.object(Path, "replace", side_effect=PermissionError("publication refused")):
                with self.assertRaises(PermissionError):
                    run_capture(args, runner)
            self.assertFalse((args.evidence_dir / "capture.json").exists())
            self.assertTrue((args.evidence_dir / "capture.pending").is_file())

    def test_write_and_flush_failure_do_not_publish_manifest(self):
        for failure in ("short", "flush"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                stream = mock.MagicMock()
                stream.__enter__.return_value = stream
                stream.write.return_value = 1 if failure == "short" else 4
                if failure == "flush":
                    stream.flush.side_effect = OSError("flush refused")
                with mock.patch.object(Path, "open", return_value=stream):
                    with self.assertRaises((OSError, ValueError)):
                        capture.write_new(root, "capture.pending", b"data")
                self.assertFalse((root / "capture.json").exists())

    def test_suite_is_registered_for_ctest_and_standalone_ci(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "test/CMakeLists.txt").read_text(encoding="utf-8")
        standalone = (root / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        for name, filename in (("ActiveRegionCaptureContract", "test_capture_active_regions.py"),
                               ("ActiveRegionEvidenceContract", "test_check_active_regions.py"),
                               ("ActiveRegionRecordEvidenceContract", "test_check_active_region_records.py")):
            arguments = ("\n        ActiveRegionCaptureContract.test_capture_complete_and_environment_unchanged"
                         if name == "ActiveRegionCaptureContract" else
                         "\n        " + ("ActiveRegionEvidenceContract.test_valid_deterministic_output_and_convergent_availability"
                                         if name == "ActiveRegionEvidenceContract" else
                                         "ActiveRegionRecordEvidenceContract.test_edit_survives_other_chunk_and_water_changes_at_each_boundary"))
            self.assertIn(f'add_test(NAME {name}\n    COMMAND "${{Python3_EXECUTABLE}}" -I -B '
                          f'"${{CMAKE_SOURCE_DIR}}/tools/perf/{filename}"{arguments})', cmake)
            self.assertIn(f'"tools/perf/{filename}",', standalone.split("PYTHON_MODULES =", 1)[0])
        roster = re.search(r"foreach\(active_region_capture_case IN ITEMS\s+(.*?)\)\n(.*?)endforeach\(\)",
                           cmake, re.S)
        self.assertIsNotNone(roster)
        cases = roster[1].split()
        expected = {name.removeprefix("test_") for name in
                    unittest.defaultTestLoader.getTestCaseNames(type(self))}
        expected.remove("capture_complete_and_environment_unchanged")
        matrix_methods = {name.removeprefix("test_") for name in LOADER_MATRIX_METHODS}
        expected -= matrix_methods
        self.assertEqual(set(cases), expected)
        self.assertEqual(len(cases), len(expected))
        self.assertIn('NAME ActiveRegionCaptureContract_${active_region_capture_case}', roster[2])
        self.assertIn('ActiveRegionCaptureContract.test_${active_region_capture_case}', roster[2])
        self.assertIn('PROPERTIES LABELS "simulation;tools" TIMEOUT 30', roster[2])
        sources = re.search(r"foreach\(active_region_loader_source IN ITEMS (.*?)\)", cmake)
        matrix = re.search(r"foreach\(active_region_loader_case IN ITEMS\s+(.*?)\)\n(.*?)endforeach\(\)",
                           cmake, re.S)
        self.assertIsNotNone(sources)
        self.assertIsNotNone(matrix)
        self.assertEqual(sources[1].split(), list(LOADER_SOURCES))
        self.assertEqual(sorted(matrix[1].split()), sorted(matrix_methods))
        self.assertIn('--loader-source ${active_region_loader_source}', matrix[2])
        self.assertIn('ActiveRegionCaptureContract.test_${active_region_loader_case}', matrix[2])
        self.assertIn('NAME ActiveRegionCaptureContract_${active_region_loader_case}_${active_region_loader_source}',
                      matrix[2])
        self.assertIn('PROPERTIES LABELS "simulation;tools" TIMEOUT 30', matrix[2])

        # A cell is selectable only together with its one matrix method. A plain
        # invocation and unittest discovery must still cover the complete suite.
        for source in LOADER_SOURCES:
            for method in LOADER_MATRIX_METHODS:
                for success in (False, True):
                    case = unittest.FunctionTestCase(lambda: None)
                    suite = unittest.TestSuite([case])
                    with mock.patch.object(unittest.defaultTestLoader, "loadTestsFromName", return_value=suite), \
                            mock.patch.object(unittest, "TextTestRunner") as runner:
                        runner.return_value.run.return_value.wasSuccessful.return_value = success
                        self.assertEqual(capture_contract_main([
                            "--loader-source", source, "ActiveRegionCaptureContract." + method]), int(not success))
                    self.assertEqual(case.loader_sources, (source,))
        with mock.patch.object(unittest, "main") as main:
            main.return_value.result.wasSuccessful.return_value = True
            self.assertEqual(capture_contract_main([]), 0)
            self.assertEqual(main.call_args.kwargs["argv"], [sys.argv[0]])
        for argv in (("--loader-source",), ("--loader-source", "unknown"),
                     ("--loader-source", "binary"), ("--loader-source", "binary", "unknown"),
                     ("--loader-source", "binary", "ActiveRegionCaptureContract"),
                     ("--loader-source", "binary", "--unknown"),
                     ("--loader-source", "binary", "--loader-source", "library",
                      "ActiveRegionCaptureContract." + LOADER_MATRIX_METHODS[0])):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), \
                    self.assertRaises(SystemExit) as error:
                capture_contract_main(list(argv))
            self.assertEqual(error.exception.code, 2)


def capture_contract_main(argv=None):
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--loader-source", choices=LOADER_SOURCES, action="append")
    options, selection = parser.parse_known_args(sys.argv[1:] if argv is None else argv)
    if options.loader_source is None:
        result = unittest.main(module=__name__, argv=[sys.argv[0], *selection], exit=False).result
    else:
        methods = {"ActiveRegionCaptureContract." + name for name in LOADER_MATRIX_METHODS}
        if len(options.loader_source) != 1 or len(selection) != 1 or selection[0] not in methods:
            parser.error("--loader-source requires exactly one loader matrix method")
        suite = unittest.defaultTestLoader.loadTestsFromName(selection[0], module=sys.modules[__name__])
        for case in suite:
            case.loader_sources = tuple(options.loader_source)
        result = unittest.TextTestRunner().run(suite)
    return int(not result.wasSuccessful())


if __name__ == "__main__":
    raise SystemExit(capture_contract_main())
