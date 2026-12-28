#!/usr/bin/env python3
"""Select changed translation units, then compile or lint them without linking.

Selection uses fresh ordinary and analyzer dependency scans. Local selection
is exhaustive. CI can stop a header scan early and report partial coverage.
"""

from __future__ import annotations

import argparse
from collections import Counter
import fnmatch
import functools
import hashlib
import importlib.util
import json
import math
import ntpath
import os
from os import walk as walk_header_directories
from pathlib import Path
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
_SPEC = importlib.util.spec_from_file_location("_changed_tus_deps", ROOT / "scripts/tidy_cache.py")
_DEPS = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(_DEPS)
_PATH_SPEC = importlib.util.spec_from_file_location("_changed_tus_paths", ROOT / "tools/ci/ci_paths.py")
_PATHS = importlib.util.module_from_spec(_PATH_SPEC)
_PATH_SPEC.loader.exec_module(_PATHS)
_TIDY_SPEC = importlib.util.spec_from_file_location("_changed_tus_tidy", ROOT / "tools/ci/check_tidy_suppressions.py")
_TIDY = importlib.util.module_from_spec(_TIDY_SPEC)
_TIDY_SPEC.loader.exec_module(_TIDY)
TIDY_POLICY_FILES = (".clang-tidy", "scripts/tidy.sh", "tools/ci/check_tidy_suppressions.py")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".inc"}
# Total GCC + Clang variants after union/target expansion. At 60 CPU-s per
# GCC compile and 90 per tidy configuration (two per Clang variant), five
# variants take at most seven replay minutes on two workers, including
# partially occupied batches: a nonempty union has at least one variant in
# each compiler database.
CI_REPLAY_VARIANT_BUDGET = 5
CI_COMPILE_SECONDS = 60
CI_TIDY_SECONDS = 2 * 90
# Allow for command admission, scratch setup and publishing the result.
CI_REPLAY_MARGIN_SECONDS = 15
# Wall-clock budget for the whole `ci` command (dependency scans, replay and
# tidy). The fast-compile job has timeout-minutes 35 (CI_JOB_TIMEOUT_SECONDS,
# pinned to the workflow by a test) and spends an unpredictable time on
# checkout, dependency restore and two CMake configures before this command
# starts. The workflow therefore passes the job start time, and the command
# shortens its own budget so it stops CI_JOB_RESERVE_SECONDS before the job
# timeout: when it runs out the command stops, publishes its evidence and fails
# with a named result instead of being cancelled with nothing recorded.
CI_TIME_BUDGET_SECONDS = 1200
# Dependency scans are preprocessing only and hold little memory, so they use every
# runner CPU up to this many; replay stays at --jobs. At two workers the 3004 scans of
# a full selection took about 990s of the budget above (2026-12-25, 1502 units).
CI_SCAN_JOBS = 4
CI_JOB_TIMEOUT_SECONDS = 35 * 60
CI_JOB_RESERVE_SECONDS = 180
CI_BUDGET_RESULT = "budget_exceeded"
CI_BUDGET_EXIT_STATUS = 3
# A tidy unit whose recorded time cannot fit the budget left after the scans and
# compiles is named and left unjudged up front instead of burning the budget and
# ending the whole job `budget_exceeded` (#1816). Like a `deferred` selection it
# is never a pass: the full required clang-tidy shards still judge the unit.
CI_UNJUDGED_RESULT = "unjudged"
CI_UNJUDGED_EXIT_STATUS = 0
# Recorded fast-lane tidy time per source file, in seconds. Maintained from the
# `progress.unit_seconds.tidy` evidence of finished runs; see docs/ci/local-checks.md.
CI_TIDY_TIMINGS_FILE = "tools/ci/fast_tidy_timings.json"
_EXECUTE_TIMEOUT_SECONDS = 1800
INPUT_VALUE_OPTIONS = {"-I", "-isystem", "-iquote", "-idirafter", "-include", "-imacros",
                       "-isysroot", "--sysroot", "-D", "-U", "-x", "-target", "--target"}
# Arity and replay policy are shared by cleaning and source identification.
# Recognize unsafe pass-through/PCH and MSVC-style value options explicitly.
# Bounded PCH normalization happens before parsing; other forms stay refused.
VALUE_OPTIONS = {
    **{option: "keep" for option in INPUT_VALUE_OPTIONS},
    **{option: "drop" for option in ("-o", "-MF", "-MT", "-MQ", "-MJ")},
    **{option: "refuse" for option in (
        "-include-pch", "-include-pth", "-Xclang", "-Xpreprocessor", "-Xassembler",
        "-Xlinker", "-B", "-iprefix", "-iwithprefix", "-iwithprefixbefore",
        "-iframework", "-F", "-resource-dir", "-gcc-toolchain", "--gcc-toolchain",
        "-serialize-diagnostics", "--serialize-diagnostics",
        "/Fo", "/Fi", "/FI", "/Fd", "/Fp", "/Fa", "/Fe", "/I", "/D", "/U",
        "/Tc", "/Tp", "/external:I", "/imsvc", "/clang",
    )},
}

# Ordered MSVC /W4 approximation, deliberately separate from target policy.
# Repeated flags are deduplicated in this order. These are broader than MSVC;
# calibration records exact diagnostics rather than disabling a whole category.
MSVC_APPROX = (
    {"warning": "C4456", "gcc": ("-Wshadow",), "clang": ("-Wshadow-all",),
     "rationale": "A local declaration hides another local declaration."},
    {"warning": "C4457", "gcc": ("-Wshadow",), "clang": ("-Wshadow-all",),
     "rationale": "A local declaration hides a function parameter."},
    {"warning": "C4458", "gcc": ("-Wshadow",), "clang": ("-Wshadow-all",),
     "rationale": "A declaration hides a class member, including inherited members."},
    {"warning": "C4459", "gcc": ("-Wshadow",), "clang": ("-Wshadow-all",),
     "rationale": "A declaration hides a global declaration."},
    {"warning": "C4244", "gcc": ("-Wconversion", "-Wnarrowing"),
     "clang": ("-Wconversion", "-Wnarrowing"),
     "rationale": "Conversions can lose value or precision; narrowing covers C++ list initialization."},
    {"warning": "C4267", "gcc": ("-Wconversion", "-Wsign-conversion"),
     "clang": ("-Wconversion", "-Wsign-conversion"),
     "rationale": "size_t conversions can lose width or change signedness."},
)


class SelectionError(ValueError):
    pass


class StaleCompileDatabase(SelectionError):
    """CMake must regenerate the build before either selector can use it."""


class BudgetExceeded(SelectionError):
    """The `ci` command ran out of its own wall-clock budget."""


def unit_name(root: Path, entry: dict, index: int) -> str:
    try:
        label = Path(entry["file"]).relative_to(root).as_posix()
    except ValueError:
        label = str(entry["file"])
    return f"{label} [variant {index}]"


class CiBudget:
    """Wall-clock budget plus visible per-unit progress for the `ci` command.

    Units run through `map`. A unit that starts after the deadline is skipped,
    and external tools are killed at the deadline (see `execute`), so the
    command always reaches its own named result before the job timeout. The
    unfinished units are kept for the evidence file.
    """

    def __init__(self, seconds: float, started: float):
        self.seconds = seconds
        self.started = started
        self.deadline = started + seconds
        self.lock = threading.Lock()
        self.phases: dict[str, dict] = {}
        self.unit_seconds: dict[str, dict[str, float]] = {}
        self.exceeded: str | None = None

    def remaining(self) -> float:
        return self.deadline - time.monotonic()

    def log(self, message: str) -> None:
        print(f"fast checks: {message}", file=sys.stderr, flush=True)

    def note_exceeded(self, phase: str) -> None:
        with self.lock:
            if self.exceeded is None:
                self.exceeded = f"time budget of {self.seconds:g}s exhausted during {phase}"

    def unfinished(self) -> dict[str, list[str]]:
        with self.lock:
            return {phase: [n for n in state["names"] if n not in state["finished"]]
                    for phase, state in self.phases.items()
                    if len(state["finished"]) < len(state["names"])}

    def snapshot(self) -> dict:
        with self.lock:
            return {"budget_seconds": self.seconds,
                    "elapsed_seconds": round(max(0.0, time.monotonic() - self.started), 3),
                    "phases": {phase: {"total": len(state["names"]), "finished": len(state["finished"])}
                               for phase, state in self.phases.items()},
                    "unit_seconds": {phase: dict(units) for phase, units in self.unit_seconds.items()}}

    def map(self, phase: str, function, items, jobs: int, name, *, stop_after=None):
        """Optionally check for an early stop after each worker-sized batch."""
        items = list(items)
        names = [name(index, item) for index, item in enumerate(items)]
        state = {"names": names, "finished": set()}
        with self.lock:
            self.phases[phase] = state
        self.log(f"{phase}: {len(items)} units, {jobs} jobs, {max(0.0, self.remaining()):.0f}s of budget left")
        counter = {"done": 0}

        def unit(pair):
            index, item = pair
            if self.remaining() <= 0:
                self.note_exceeded(phase)
                return None
            began = time.monotonic()
            try:
                result = function(item)
            except BudgetExceeded:
                self.note_exceeded(phase)
                return None
            took = time.monotonic() - began
            with self.lock:
                state["finished"].add(names[index])
                self.unit_seconds.setdefault(phase, {})[names[index]] = round(took, 1)
                counter["done"] += 1
                done = counter["done"]
            self.log(f"{phase} {done}/{len(items)} finished {names[index]} in "
                     f"{took:.1f}s ({time.monotonic() - self.started:.0f}s of "
                     f"{self.seconds:g}s budget used)")
            return result

        pairs = list(enumerate(items))
        if stop_after is None:
            results = parallel(unit, pairs, jobs)
        else:
            # Never queue the rest of the database. Decide in input order once
            # the workers have drained, independent of their completion order.
            results = []
            for offset in range(0, len(items), jobs):
                batch = parallel(unit, pairs[offset:offset + jobs], jobs)
                results.extend(batch)
                if self.remaining() <= 0:
                    self.note_exceeded(phase)
                if self.exceeded or stop_after(items[offset:offset + jobs], batch):
                    break
        if self.exceeded is not None:
            left = [n for n in names if n not in state["finished"]]
            raise BudgetExceeded(f"{self.exceeded}: {len(left)} of {len(names)} units unfinished")
        return results


def reject_reparse_points(path):
    try:
        _DEPS.reject_reparse_points(path)
    except OSError as error:
        raise SelectionError(str(error)) from error


def checked_resolve(path):
    reject_reparse_points(path)
    return path.resolve()


# Compiler installations/search lists are stable during one invocation. PCH
# scan results also record directory identities and timestamps: adding a cache
# after database validation must still invalidate a successful scan.
_HEADER_SEARCH_LOCK = threading.RLock()
_PCH_SEARCH_CACHE: dict[tuple, tuple[dict, Path | None, int]] = {}


_CONFIGURATION_ONLY_SOURCES = frozenset({
    "src/luminumbra_client/rendering/rhi/Device.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/ComputeStore.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/DeviceVk.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/FrameProfiler.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/NativeWindow.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/Window.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/FullscreenDevice.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/GpuTimestamps.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/GlslShader.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/ShaderModules.cpp",
    "tools/rendering/vulkan_modules.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/ImageStore.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/LineDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/GBufferDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/SceneDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/SceneMesh.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/ShadowDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/StaticDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/StaticImages.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/DecalBoxDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/FarDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/PixelRead.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/Readback.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/DeviceFeatures.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/DeviceLoss.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/PassStorage.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/RegionDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/TerrainDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/TerrainOcclusion.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/TriangleCounts.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/Ground.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/GlassDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/ParticleDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/AtlasBake.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/FoliageDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/WaterDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/WaterfallDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/UiDraw.cpp",
    "src/luminumbra_client/rendering/rhi/diligent/VulkanClient.cpp",
    "test/core/profiler_enabled_compile.cpp",
    "test/rendering/dual_backend_diligent.cpp",
    "test/rendering/matlib_render_test.cpp",
    "test/rendering/rhi_device_bringup_test.cpp",
    "test/rendering/rhi_pilot_flip_test.cpp",
    "test/rendering/rhi_vulkan_capture_test.cpp",
    "test/rendering/rhi_vulkan_client_test.cpp",
    "test/rendering/rhi_vulkan_compute_test.cpp",
    "test/rendering/rhi_vulkan_device_test.cpp",
    "test/rendering/rhi_vulkan_diagnostic_test.cpp",
    "test/rendering/rhi_vulkan_pass_test.cpp",
    "test/rendering/rhi_vulkan_profiling_test.cpp",
    "test/rendering/rhi_vulkan_scene_test.cpp",
    "test/rendering/rhi_vulkan_particle_test.cpp",
    "test/rendering/rhi_vulkan_atlas_test.cpp",
    "test/rendering/rhi_vulkan_foliage_test.cpp",
    "test/rendering/rhi_vulkan_water_test.cpp",
    "test/rendering/rhi_vulkan_far_test.cpp",
    "test/rendering/rhi_vulkan_lighting_test.cpp",
    "test/rendering/rhi_vulkan_post_test.cpp",
    "test/rendering/rhi_vulkan_window_test.cpp",
    "test/rendering/rhi_vulkan_loss_test.cpp",
    "test/rendering/rhi_vulkan_storage_test.cpp",
    "test/rendering/rhi_vulkan_program_test.cpp",
    "test/rendering/rhi_vulkan_contents_test.cpp",
    "test/rendering/rhi_vulkan_scene_texture_test.cpp",
    "test/rendering/rhi_vulkan_atmosphere_test.cpp",
    "test/rendering/rhi_vulkan_ground_test.cpp",
    "test/rendering/rhi_vulkan_registry_test.cpp",
    "test/rendering/rhi_vulkan_module_test.cpp",
    "test/rendering/rhi_vulkan_gbuffer_test.cpp",
    "test/rendering/rhi_vulkan_scene_draw_test.cpp",
    "test/rendering/rhi_vulkan_scene_mesh_test.cpp",
    "test/rendering/rhi_vulkan_shadow_test.cpp",
    "test/rendering/rhi_vulkan_static_test.cpp",
    "test/rendering/rhi_vulkan_streams_test.cpp",
    "test/rendering/rhi_vulkan_decal_test.cpp",
    "test/rendering/rhi_vulkan_glass_test.cpp",
    "test/rendering/rhi_vulkan_waterfall_test.cpp",
    "test/rendering/rhi_vulkan_ui_test.cpp",
    "test/rendering/shader_scene_render_test.cpp",
    "test/rendering/shaderball_render_test.cpp",
    "test/rendering/static_preview_render_test.cpp",
    "test/static_preview/viewport_protocol_test.cpp",
    "test/static_scene/static_scene_test.cpp",
    "tools/perf/profkit/selftest/marker_writer.cpp",
    "tools/perf/profkit/selftest/planted.cpp",
    "tools/persistence/powerloss_shim.c",
    "tools/static_preview/ViewportProtocol.cpp",
    "tools/static_preview/ViewportServe.cpp",
    "tools/static_preview/main.cpp",
})


def first_party(relative: Path, *, configured: bool = False) -> bool:
    # Tracy, Diligent, static preview and shader scenes are configuration dependent.
    # The profiling self-tests and recovery runner compile their own fixtures.
    # An absent optional source forces full selection. When a command exists,
    # keep it in the database and check the source like any other unit.
    return (relative.parts[0] in {"src", "include", "test", "tools"}
            and relative.parts[:4] != ("src", "luminumbra_client", "ui", "gl3")
            and (configured or relative.as_posix() not in _CONFIGURATION_ONLY_SOURCES))


def changed_paths(root: Path, base_ref: str, worktree=True, include_untracked=True) -> set[Path]:
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=root,
                                       env={**os.environ, "GIT_OPTIONAL_LOCKS": "0"})

    base = git("merge-base", "--", base_ref, "HEAD").decode("ascii").strip()
    if not re.fullmatch(r"[0-9a-f]{40,64}", base):
        raise SelectionError("no local merge base; provision local history and base ref")
    commands = [("diff", "--name-only", "--no-renames", "-z", base, "HEAD", "--")]
    if worktree:
        commands += [("diff", "--name-only", "--no-renames", "-z", "HEAD", "--"),
                     ("diff", "--name-only", "--no-renames", "-z", "--cached", "HEAD", "--")]
    if include_untracked:
        commands.append(("ls-files", "--others", "--exclude-standard", "-z"))
    paths = set()
    for command in commands:
        for raw in git(*command).split(b"\0"):
            if raw:
                path = root / os.fsdecode(raw)
                if not checked_resolve(path).is_relative_to(root):
                    raise SelectionError(f"changed path escapes checkout: {os.fsdecode(raw)}")
                paths.add(path)
    return paths


def ninja_needs_cmake(build_dir: Path) -> bool | None:
    """Ask Ninja about its actual configure inputs without running any build rules."""
    env = diagnostic_environment()
    env["NINJA_STATUS"] = ""
    try:
        result = run_bounded(["ninja", "-n", "build.ninja"], build_dir, env)
    except (OSError, subprocess.SubprocessError):
        return None
    # CONFIGURE_DEPENDS globs (including static preview in CI) always schedule
    # verification. A dry run cannot see that its stamp would stay unchanged,
    # so it prints "Re-running CMake" even in a freshly configured directory.
    if result.returncode or "Re-checking globbed directories" in result.stdout:
        return None
    if "Re-running CMake" in result.stdout:
        return True
    if "ninja: no work to do." in result.stdout:
        return False
    return None


def check_database_freshness(root: Path, build_dir: Path) -> None:
    manifest = build_dir / "build.ninja"
    if not manifest.is_file():
        return  # Standalone compile databases have no Ninja regeneration rule or timestamp.
    stale = ninja_needs_cmake(build_dir)
    if stale is None:
        # When Ninja is unavailable or inconclusive, compare tracked CMake
        # inputs only. CMake can leave an unchanged compile_commands.json
        # untouched on reconfigure, so use the generated manifest's timestamp.
        tracked = subprocess.check_output(
            ["git", "ls-files", "-z", "--", "CMakeLists.txt", "*/CMakeLists.txt", "*.cmake"], cwd=root)
        inputs = (root / os.fsdecode(name) for name in tracked.split(b"\0") if name)
        configured = manifest.stat().st_mtime_ns
        stale = any(path.stat().st_mtime_ns > configured for path in inputs if path.is_file())
    if stale:
        command = shlex.join(["cmake", "-S", str(root), "-B", str(build_dir)])
        raise StaleCompileDatabase(f"stale compile database in {build_dir}, run {command}")


def read_database(root: Path, build_dir: Path) -> list[dict]:
    check_database_freshness(root, build_dir)
    data = json.loads((build_dir / "compile_commands.json").read_text(encoding="utf-8"))
    if not isinstance(data, list):
        raise SelectionError("compile database must be an array")
    entries = []
    for raw in data:
        if not isinstance(raw, dict) or not isinstance(raw.get("file"), str):
            raise SelectionError("malformed compile database entry")
        directory = Path(raw.get("directory", ""))
        if not directory.is_absolute() or not directory.is_dir():
            raise SelectionError("compile database needs existing absolute working directories")
        source = checked_resolve(directory / raw["file"])
        if not source.is_relative_to(root) or not first_party(source.relative_to(root), configured=True):
            continue
        if source.suffix.lower() not in SOURCE_SUFFIXES:
            continue
        if not checked_resolve(directory).is_relative_to(root):
            raise SelectionError(f"working directory escapes checkout: {source}")
        try:
            if "arguments" in raw and (not isinstance(raw["arguments"], list)
                    or not all(isinstance(a, str) for a in raw["arguments"])):
                raise SelectionError("malformed compiler arguments")
            args = normalise_pch_arguments(_DEPS.entry_arguments(raw), directory, build_dir)
            # Reject unsupported arguments and wrong source operands before probing.
            cleaned, operands = parse_arguments(args)
            if len(operands) != 1 or checked_resolve(directory / operands[0]) != source:
                raise SelectionError(f"command must compile exactly one database source: {source}")
            first_party_warning_policy({"arguments": args})
            validate_textual_includes(cleaned, directory)
        except BudgetExceeded:
            raise
        except (_DEPS.CacheMiss, ValueError, TypeError) as error:
            raise SelectionError(str(error)) from error
        entries.append({"file": source, "directory": directory, "arguments": args})
    return entries


def normalise_pch_arguments(arguments: list[str], directory: Path, build_dir: Path) -> list[str]:
    """Replay CMake's textual includes without requiring prebuilt Clang PCHs.

    Only the paired cc1 include forms are recognized, never arbitrary -Xclang.
    A binary PCH may be omitted only with its matching textual include present.
    Dependency PCH generation entries are outside the first-party source scope.
    """
    result, headers, binaries = [], set(), []
    index = 0
    while index < len(arguments):
        arg = arguments[index]
        if arg == "-Xclang":
            if (index + 3 >= len(arguments)
                    or arguments[index + 1] not in {"-include", "-include-pch"}
                    or arguments[index + 2] != "-Xclang"):
                raise SelectionError("unsupported compiler option: -Xclang")
            option, value = arguments[index + 1], arguments[index + 3]
            index += 4
        elif arg in {"-include", "-include-pch"}:
            if index + 1 >= len(arguments):
                raise SelectionError(f"missing value after {arg}")
            option, value = arg, arguments[index + 1]
            index += 2
            if arg == "-include" and Path(value).name not in {"cmake_pch.h", "cmake_pch.hxx"}:
                # Ordinary forced includes retain the existing input policy.
                # They can also provide the textual counterpart of a PCH.
                path = checked_resolve(directory / value)
                if path.is_relative_to(checked_resolve(build_dir)) and path.is_file():
                    headers.add(path)
                result.extend([arg, value])
                continue
        else:
            result.append(arg)
            index += 1
            # Do not reinterpret option values as pass-through options.
            if arg in VALUE_OPTIONS and index < len(arguments):
                result.append(arguments[index])
                index += 1
            continue
        if not value or value.startswith(("-", "@")):
            raise SelectionError(f"missing value after {option}")
        path = checked_resolve(directory / value)
        if not path.is_relative_to(checked_resolve(build_dir)):
            raise SelectionError("PCH reference escapes build tree")
        if option == "-include":
            if not path.is_file():
                raise SelectionError("missing textual PCH header")
            headers.add(path)
            result.extend(["-include", str(path)])
        else:
            binaries.append(path)
    for path in binaries:
        if path.suffix != ".pch" or path.with_suffix("") not in headers:
            raise SelectionError("binary PCH requires matching textual include")
    return result


def clean_arguments(arguments: list[str]) -> list[str]:
    return parse_arguments(arguments)[0]


def compiler_header_roots(arguments: list[str], directory: Path) -> tuple[Path, ...]:
    """Query effective GCC/Clang roots with the variant's target and sysroot.

    Preprocess empty stdin, never a header or TU, so the probe cannot consume
    a PCH. Fail closed if the compiler is unavailable or its list is unknown.
    Memoize equivalent probes for this process; macros and TU paths do not
    affect the driver's search list. Directory contents are checked separately.
    """
    command, operands = parse_arguments(arguments)
    language = "c++" if "++" in executable_name(command[0]) or Path(operands[0]).suffix != ".c" else "c"
    probe = command[:1]
    source_seen = False
    index = 1
    while index < len(command):
        option = command[index]
        if option == "-x":
            # -x affects only later operands; flags after the TU cannot
            # change its language (other search flags remain global).
            if not source_seen:
                language = command[index + 1]
        elif option in VALUE_OPTIONS:
            if option not in {"-include", "-imacros", "-D", "-U"}:
                probe.extend(command[index:index + 2])
        elif option.startswith("-"):
            if not option.startswith(("-D", "-U")):
                probe.append(option)
        else:
            source_seen = True
        index += 2 if option in VALUE_OPTIONS else 1
    probe.extend(["-E", "-v", "-x", language, "-"])
    environment = tuple(sorted(diagnostic_environment().items()))
    # Serialize misses too, so parallel TU variants cannot duplicate a probe.
    with _HEADER_SEARCH_LOCK:
        return _compiler_header_roots(tuple(probe), checked_resolve(directory), environment)


@functools.lru_cache(maxsize=None)
def _compiler_header_roots(probe: tuple[str, ...], directory: Path,
                           environment: tuple[tuple[str, str], ...]) -> tuple[Path, ...]:
    try:
        # Replay admission probes count against the `ci` time budget too.
        result = run_bounded(list(probe), directory, dict(environment))
    except BudgetExceeded:
        raise
    except (OSError, subprocess.SubprocessError) as error:
        raise SelectionError(f"cannot query compiler header search paths: {error}") from error
    roots, scanning, complete = [], False, False
    for line in result.stderr.splitlines():
        line = line.strip()
        if line in {'#include "..." search starts here:', '#include <...> search starts here:'}:
            scanning = True
        elif scanning and line == "End of search list.":
            complete = True
            break
        elif scanning:
            roots.append(directory / line.removesuffix(" (framework directory)"))
    if result.returncode or not complete:
        raise SelectionError("cannot establish compiler header search paths; refusing replay")
    # Forced includes follow the driver's quote/system search order.
    return tuple(dict.fromkeys(roots))


def directory_stamp(path: Path) -> tuple | None:
    """Use stat, not DirEntry's incomplete Windows identity fields."""
    reject_reparse_points(path)
    try:
        info = path.stat()
    except FileNotFoundError:
        return None
    return (info.st_dev, info.st_ino, info.st_mode, info.st_size,
            info.st_mtime_ns, info.st_ctime_ns)


def directory_entries(path: Path, names=None) -> tuple:
    """Record entry kinds and identities without following symlink targets.

    Use lstat because Windows DirEntry.stat omits device and inode identity.
    Target changes, including dangling links, have separate directory stamps.
    """
    reject_reparse_points(path)
    entries = []
    for name in sorted(os.listdir(path) if names is None else names):
        reject_reparse_points(path / name)
        info = os.lstat(path / name)
        entries.append((name, stat.S_IFMT(info.st_mode), info.st_dev, info.st_ino))
    return tuple(entries)


def check_pch_search_roots(compiler: str, search: set[Path]) -> None:
    """Reuse directory walks until a directory's identity or contents change.

    Retain both successes and refusals per compiler/root set for this process.
    Stat the visited directories on reuse, including links and missing roots;
    newly added nested .gch entries or retargeted links require another walk.
    Track dangling links too, so creating their targets invalidates reuse.
    """
    def fail(error):
        raise SelectionError(f"cannot check binary PCH search directory: {error}") from error

    def unchanged(stamps, checked_at):
        for path, (stamp, entries) in stamps.items():
            if directory_stamp(path) != stamp:
                return False
            # Directory timestamps can have DOS's two-second granularity.
            # A snapshot captured within that tick remains suspect even when
            # replay happens later. Check membership until an observation
            # after the tick closes confirms the recorded entry identities.
            if (entries is not None and stamp is not None
                    and stamp[4] + 2_000_000_000 > checked_at
                    and directory_entries(path) != entries):
                return False
        return True

    with _HEADER_SEARCH_LOCK:
        try:
            # Resolve before deduplication and keying: Windows handles expand
            # short names, and Path equality folds native case/separators.
            roots = tuple(sorted({checked_resolve(path) for path in search}))
            # Compiler spellings are case/separator insensitive on Windows.
            # Keep the launch argument intact; only the scan identity changes.
            compiler_key = ntpath.normcase(ntpath.normpath(compiler)) if os.name == "nt" else compiler
            key = (compiler_key, roots)
            # Sample before walking or checking membership, so crossing a
            # timestamp tick during either operation cannot confer trust.
            checked_at = time.time_ns()
            cached = _PCH_SEARCH_CACHE.get(key)
            if cached is not None and unchanged(cached[0], cached[2]):
                stamps, binary = cached[:2]
            else:
                stamps, seen, binary = {}, set(), None
                for root in roots:
                    stamps[root] = (directory_stamp(root), None)
                    if stamps[root][0] is None:
                        continue  # Compilers ignore nonexistent include directories.
                    for current, children, files in walk_header_directories(root, followlinks=True, onerror=fail):
                        path = Path(current)
                        # Capture each directory before os.walk enumerates it,
                        # so a concurrent insertion cannot acquire a cached
                        # timestamp newer than the membership we checked.
                        entries = directory_entries(path, children + files)
                        stamps[path] = (stamps[path][0], entries)
                        directories = set(children)
                        for name, kind, _, _ in entries:
                            child = path / name
                            if name in directories or kind == stat.S_IFLNK:
                                # Track targets even for links classified as files;
                                # dangling targets may become traversable later.
                                child_stamp = directory_stamp(child)
                                stamps[child] = (child_stamp, None)
                                if kind == stat.S_IFLNK:
                                    kind = stat.S_IFMT(child_stamp[2]) if child_stamp else None
                            if (kind == stat.S_IFDIR) != (name in directories):
                                raise SelectionError(
                                    f"header search entry changed type during scan: {child}")
                        resolved = checked_resolve(path)
                        if resolved in seen:
                            children[:] = []
                            continue
                        seen.add(resolved)
                        children.sort()
                        for name in sorted(children + files):
                            if name.lower().endswith(".gch"):
                                binary = path / name
                                break
                        if binary is not None:
                            break
                    if binary is not None:
                        break
            _PCH_SEARCH_CACHE[key] = (stamps, binary, checked_at)
        except OSError as error:
            fail(error)
        if binary is not None:
            raise SelectionError(f"binary PCH cache in header search path: {binary}; "
                                 "remove the cache before replaying textual headers")


def validate_textual_includes(arguments: list[str], directory: Path, *, compiler_roots=False) -> None:
    """Refuse implicit binary PCH lookup for forced and ordinary includes.

    Check both the spelled and resolved names: a header symlink can have a
    cache beside either name. Directories and dangling cache links also count.
    Locate forced headers in the working directory, then in the driver's
    ordered quote/system search paths. Conservatively scan all explicit
    search roots, environment roots and source/forced-header directories,
    including subdirectories and directory links. Before replay also query
    compiler defaults/system roots; never guess platform-specific locations.
    GCC may silently use a stale .gch without diagnostics;
    rejecting the cache is safer than relying on invalid-PCH warnings. Call
    again at replay in case a build populated it after database validation.
    """
    search, forced = set(), []
    for variable in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH"):
        if variable in os.environ:
            # An empty component means the compiler's working directory.
            search.update(directory / value for value in os.environ[variable].split(os.pathsep))
    index = 1
    while index < len(arguments):
        option = arguments[index]
        if option in {"-include", "-imacros"}:
            forced.append(arguments[index + 1])
        elif option in {"-I", "-iquote", "-isystem", "-idirafter"}:
            search.add(directory / arguments[index + 1])
        elif option.startswith("-I"):
            search.add(directory / option[2:])
        elif option not in VALUE_OPTIONS and not option.startswith("-"):
            source = directory / option
            search.update((source.parent, checked_resolve(source).parent))
        index += 2 if option in VALUE_OPTIONS else 1

    roots = None
    for value in forced:
        candidates = [directory / value]
        index = 0
        while index < len(candidates):
            header = candidates[index]
            for path in (header, checked_resolve(header)):
                for suffix in (".gch", ".pch"):
                    binary = Path(str(path) + suffix)
                    if os.path.lexists(binary):
                        raise SelectionError(f"binary PCH cache beside forced include: {binary}; "
                                             "remove the cache before replaying textual headers")
            if header.is_file():
                search.update((header.parent, checked_resolve(header).parent))
                break
            if index == 0 and not Path(value).is_absolute():
                if roots is None:
                    roots = compiler_header_roots(arguments, directory)
                candidates.extend(root / value for root in roots)
            index += 1
        else:
            raise SelectionError(f"cannot locate textual forced include: {value}")

    if compiler_roots and roots is None:
        roots = compiler_header_roots(arguments, directory)
    search.update(roots or ())
    check_pch_search_roots(arguments[0], search)


def replay_arguments(entry: dict) -> list[str]:
    arguments = clean_arguments(entry["arguments"])
    validate_textual_includes(arguments, entry["directory"], compiler_roots=True)
    return arguments


def executable_name(executable: str) -> str:
    """Identify native and Windows drivers without rewriting their launch path."""
    name = ntpath.basename(executable)
    # Also recognize Windows command spellings when inspecting a database on
    # POSIX. Keep case-sensitive POSIX driver names otherwise.
    if os.name == "nt" or name.lower().endswith(".exe"):
        name = name.casefold()
    return name.removesuffix(".exe")


def parse_arguments(arguments: list[str]) -> tuple[list[str], list[str]]:
    """Allow only supported input/configuration flags; discard rewritten outputs.

    Unknown options fail before any process is started. In particular, broad
    -f*, -m* and driver pass-through prefixes are deliberately not accepted.
    """
    if not arguments or not all(isinstance(a, str) for a in arguments):
        raise SelectionError("malformed compiler arguments")
    args = list(arguments)
    if executable_name(args[0]) in {"ccache", "sccache"}:
        args.pop(0)
    if not args or not re.fullmatch(r"(?:[\w.+-]*-)?(?:gcc|g\+\+|cc|c\+\+|clang|clang\+\+)(?:-[0-9.]+)?", executable_name(args[0])):
        raise SelectionError("unsupported compiler or command wrapper")
    result, operands = [args[0]], []
    rewritten_values = {option for option, policy in VALUE_OPTIONS.items() if policy == "drop"}
    rewritten_alone = {"-c", "-MD", "-MMD", "-MP"}
    safe_exact = {
        "-pipe", "-pthread", "-ansi", "-pedantic", "-pedantic-errors", "-w", "-W",
        "-fPIC", "-fpic", "-fPIE", "-fpie", "-fno-omit-frame-pointer",
        "-fomit-frame-pointer", "-fno-exceptions", "-fexceptions", "-fno-rtti", "-frtti",
        "-fno-strict-aliasing", "-fstrict-aliasing", "-fno-math-errno", "-ffast-math",
        "-fno-fast-math", "-fno-common", "-fcommon", "-fwrapv", "-fno-wrapv",
        "-fvisibility-inlines-hidden", "-fno-stack-protector", "-fno-fat-lto-objects",
        "-flto", "-fno-lto", "-fpch-instantiate-templates", "-m32", "-m64", "-Wa,-mbig-obj",
    }
    # Explicit x86 features, including their disable forms; no driver/path options.
    x86_features = {"avx", "avx2", "avx512dq", "avx512f", "bmi", "bmi2", "f16c", "fma",
                    "lzcnt", "movbe", "popcnt", "sse", "sse2", "sse3", "ssse3", "sse4.1", "sse4.2"}
    safe_exact.update(f"-m{prefix}{feature}" for prefix in ("", "no-") for feature in x86_features)
    safe_pattern = re.compile(
        r"(?:-O(?:[0-3gsz]|fast)?|-g(?:[0-3]|gdb[0-3]?|dwarf-[2-5])?"
        r"|-std=(?:gnu|c)(?:\+\+)?[a-z0-9]+|-W[a-zA-Z][a-zA-Z0-9-]*(?:=[a-zA-Z0-9,+-]+)?"
        r"|-ffp-contract=(?:off|on|fast)|-fvisibility=(?:default|hidden|protected)"
        r"|-ffp-model=(?:precise)|-flto=(?:auto|thin)"
        r"|-fsanitize=(?:address|undefined|thread)(?:,(?:address|undefined|thread))*"
        r"|-mfpmath=(?:sse|387)|-m(?:arch|tune)=[a-zA-Z0-9_+-]+)"
    )
    index = 1
    while index < len(args):
        arg = args[index]
        if arg in VALUE_OPTIONS:
            policy = VALUE_OPTIONS[arg]
            if policy == "refuse":
                raise SelectionError(f"unsupported compiler option: {arg}")
            if index + 1 >= len(args) or not args[index + 1] or args[index + 1].startswith(("-", "@")):
                raise SelectionError(f"missing value after {arg}")
            if policy == "keep":
                if arg == "-x" and args[index + 1] not in {"c", "c++"}:
                    raise SelectionError(f"unsupported compiler language: {args[index + 1]}")
                result.extend(args[index:index + 2])
            index += 2
            continue
        if arg in rewritten_alone or any(arg.startswith(p) and len(arg) > len(p)
                                        for p in rewritten_values):
            index += 1
            continue
        if not (arg in safe_exact or safe_pattern.fullmatch(arg)
                or (arg.startswith(("-I", "-D", "-U")) and len(arg) > 2)
                or arg.startswith(("--sysroot=", "--target="))
                or (not arg.startswith(("-", "@")) and Path(arg).suffix.lower() in SOURCE_SUFFIXES)):
            raise SelectionError(f"unsupported compiler option: {arg}")
        result.append(arg)
        if not arg.startswith("-"):
            operands.append(arg)
        index += 1
    return result, operands


def diagnostic_environment() -> dict[str, str]:
    """Keep parsed tool output in English without changing the caller locale."""
    return {**os.environ, "LC_ALL": "C", "LANG": "C", "LANGUAGE": "C"}


# The `ci` command installs its budget here so every external tool it starts is
# bounded by the time left, not only by the per-tool timeout.
_ACTIVE_BUDGET: CiBudget | None = None


def run_bounded(command, directory: Path, env) -> subprocess.CompletedProcess:
    """Run one external tool, never past the active `ci` time budget."""
    timeout, limited = _EXECUTE_TIMEOUT_SECONDS, False
    if _ACTIVE_BUDGET is not None:
        remaining = _ACTIVE_BUDGET.remaining()
        if remaining <= 0:
            raise BudgetExceeded(f"time budget of {_ACTIVE_BUDGET.seconds:g}s exhausted before "
                                 f"starting {shlex.join(map(str, command))}")
        if remaining < timeout:
            timeout, limited = remaining, True
    try:
        return _DEPS.run_process(command, cwd=directory, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                 text=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired as error:
        if limited:
            raise BudgetExceeded(f"time budget of {_ACTIVE_BUDGET.seconds:g}s exhausted while running "
                                 f"{shlex.join(map(str, command))}") from error
        raise


def execute(command, directory: Path, check=True):
    completed = run_bounded(command, directory, diagnostic_environment())
    if check and completed.returncode:
        raise SelectionError(f"command failed ({completed.returncode}): {shlex.join(map(str, command))}\n"
                             + completed.stdout + completed.stderr)
    return completed


def dependencies(entry: dict) -> set[Path]:
    command = replay_arguments(entry)
    found = set()
    for analyzer in (False, True):
        args = command[:1] + (["-D__clang_analyzer__"] if analyzer else []) + command[1:]
        output = execute([*args, "-M", "-MT", "selected-tu"], entry["directory"]).stdout
        try:
            paths = _DEPS.parse_make_deps(output)
        except _DEPS.CacheMiss as error:
            raise SelectionError(str(error)) from error
        resolved = {checked_resolve(entry["directory"] / p) for p in paths}
        if entry["file"] not in resolved or any(not p.is_file() for p in resolved):
            raise SelectionError(f"incomplete dependency scan: {entry['file']}")
        found.update(resolved)
    return found


def parallel(function, items, jobs: int):
    try:
        return _DEPS.parallel_map(function, items, jobs, collect_errors=(
            ValueError, OSError, subprocess.SubprocessError))
    except ValueError as error:
        raise SelectionError(str(error)) from error


def cannot_change_a_unit(relative: Path) -> bool:
    """CI inputs that no configure, preprocess, compile or lint step reads (#2999).

    Python test suites of the CI tools run in their own steps and lanes, and
    only ci.yml describes this job; the other workflows cannot reach it.
    """
    name = relative.as_posix()
    if name in _PATHS.NATIVE_PYTHON_INPUTS:
        return False
    if name.startswith(("tools/ci/", "tools/gates/", "tools/qualify/")):
        return relative.name.startswith("test_") and relative.suffix == ".py"
    return (name.startswith(".github/workflows/") and relative.suffix in {".yml", ".yaml"}
            and name != ".github/workflows/ci.yml")


def requires_full_selection(relative: Path) -> bool:
    if relative.suffix.lower() in SOURCE_SUFFIXES | HEADER_SUFFIXES or cannot_change_a_unit(relative):
        return False
    # Only known non-native edits can avoid selection. Unknown inputs invalidate
    # the graph, including flags, dependency pins, scripts and extensionless files.
    return _PATHS.needs_cpp(relative.as_posix())


def configured_header_inputs(root: Path, build_dir: Path) -> tuple[dict[Path, set[Path]], bool]:
    """Recover literal configure_file / file(COPY_FILE|COPY) relationships.

    This is not a CMake interpreter. Only resolved scalar paths are evidence;
    computed paths, directory copies and unsupported syntax stay unknown and
    require conservative selection for header edits. A script containing any
    control flow or unsupported command cannot establish mappings: assignments
    may never run, run repeatedly, or mutate variables outside this reader.
    """
    mappings, incomplete = {}, False
    for directory, children, files in os.walk(root):
        reject_reparse_points(directory)
        for name in children + files:
            reject_reparse_points(Path(directory) / name)
        children[:] = sorted(c for c in children if c not in {
            ".git", "scratch", "vendor", "third_party", "deps", "node_modules"
        } and not (Path(directory) / c).is_symlink()
            and not checked_resolve(Path(directory) / c).is_relative_to(build_dir))
        for name in sorted(files):
            if name != "CMakeLists.txt" and not name.endswith(".cmake"):
                continue
            script = Path(directory) / name
            variables = {"CMAKE_SOURCE_DIR": str(root), "CMAKE_BINARY_DIR": str(build_dir)}
            if name == "CMakeLists.txt" and script.parent == root:
                variables.update(CMAKE_CURRENT_SOURCE_DIR=str(root),
                                 CMAKE_CURRENT_BINARY_DIR=str(build_dir))
            try:
                text = script.read_text(encoding="utf-8")
            except UnicodeError:
                # An unreadable script cannot establish configure provenance.
                incomplete = True
                continue
            # Preserve quoted '#' while dropping comments. Bracket quoting is
            # outside this reader's grammar and cannot establish provenance.
            if re.search(r"\[=*\[", text):
                incomplete = True
                continue
            text = re.sub(r'"(?:\\.|[^"\\])*"|#[^\n]*',
                          lambda m: "" if m[0].startswith("#") else m[0], text)
            # Consume the entire script, not just recognized calls. Unknown
            # commands (including user functions) can change subsequent inputs.
            # Do not trust even earlier mappings from such a script.
            calls, offset = [], 0
            while text[offset:].strip():
                call = re.match(r"\s*([a-zA-Z_][a-zA-Z0-9_]*)\s*\(([^()]*)\)", text[offset:])
                if not call or call[1].lower() not in {"set", "configure_file", "file"}:
                    break
                tokens, position = [], 0
                body = call[2]
                while body[position:].strip():
                    token = re.match(r'''\s*("[^"\\]*"|[^\s"'\\()]+)(?=\s|$)''', body[position:])
                    if not token:
                        break
                    tokens.append(token[1][1:-1] if token[1].startswith('"') else token[1])
                    position += token.end()
                if body[position:].strip():
                    break
                calls.append((call[1].lower(), tokens))
                offset += call.end()
            if text[offset:].strip():
                incomplete = True
                continue
            script_mappings, script_incomplete = {}, False
            for kind, tokens in calls:
                def expand(token):
                    value = re.sub(r"\$\{([^}]+)\}", lambda m: variables.get(m[1], m[0]), token)
                    return None if any(c in value for c in "$;[]") else value
                if kind == "set":
                    if (len(tokens) == 2 and re.fullmatch(r"[a-zA-Z_][a-zA-Z0-9_]*", tokens[0])
                            and expand(tokens[1]) is not None
                            and expand(tokens[1]) not in {"PARENT_SCOPE", "CACHE", "FORCE"}):
                        variables[tokens[0]] = expand(tokens[1])
                    else:
                        script_incomplete = True
                    continue
                tokens = [expand(t) for t in tokens]
                relevant = kind == "configure_file" or (tokens and tokens[0] in {"COPY", "COPY_FILE"})
                if not relevant:
                    script_incomplete = True
                    continue
                pair = None
                if (kind == "configure_file" and len(tokens) in {2, 3}
                        and (len(tokens) == 2 or tokens[2] in {"@ONLY", "COPYONLY"})):
                    pair = tokens[:2]
                elif kind == "file" and tokens:
                    if tokens[0] == "COPY_FILE" and len(tokens) == 3:
                        pair = tokens[1:3]
                    elif tokens[0] == "COPY" and len(tokens) == 4 and tokens[2] == "DESTINATION":
                        if tokens[1] and tokens[3]:
                            pair = [tokens[1], str(Path(tokens[3]) / Path(tokens[1]).name)]
                if not pair or not all(pair):
                    script_incomplete = True
                    continue
                source, output = map(Path, pair)
                # Relative paths are unambiguous only in the top-level list.
                if (not source.is_absolute() or not output.is_absolute()) and script != root / "CMakeLists.txt":
                    script_incomplete = True
                    continue
                source, output = checked_resolve(root / source), checked_resolve(build_dir / output)
                if (source.is_file() and source.is_relative_to(root)
                        and output != source and not output.is_dir()):
                    script_mappings.setdefault(output, set()).add(source)
                else:
                    script_incomplete = True
            if script_incomplete:
                incomplete = True
            else:
                for output, sources in script_mappings.items():
                    mappings.setdefault(output, set()).update(sources)
    # Include/call scope cannot be inferred across scripts either. Never expose
    # partial provenance when another script could have changed its meaning.
    return ({}, True) if incomplete else (mappings, False)


def select(root: Path, entries: list[dict], changed: set[Path], jobs=2,
           build_dir: Path | None = None, scan_runner=None,
           scan_full=True) -> tuple[list[dict], dict]:
    """Select entries consuming a changed input.

    `scan_runner(function, items, jobs)` replaces the plain parallel map, so a
    caller can bound and log the scans. A full selection that proves nothing
    selects every entry regardless of scans. With `scan_full` false it skips
    them unless they still have something to prove: a deleted source or header,
    or a changed source with no command of its own. Skipping otherwise only
    drops included-source evidence (#2999).
    """
    by_file = {entry["file"] for entry in entries}
    sources, headers = set(), set()
    deleted_sources = set()
    full = False
    causes, unselecting = [], []
    for path in sorted(changed):
        relative = path.relative_to(root)
        suffix = path.suffix.lower()
        if suffix in SOURCE_SUFFIXES and first_party(relative, configured=path in by_file):
            if path.exists():
                resolved = checked_resolve(path)
                sources.add(resolved)
            else:
                # A removed TU has nothing to compile, but can invalidate targets
                # and may be included by other TUs, so the scans must still run.
                deleted_sources.add(path)
                full = True
                causes.append(relative.as_posix())
        elif suffix in HEADER_SUFFIXES:
            headers.add(checked_resolve(path))
            if not path.exists():
                full = True
                causes.append(relative.as_posix())
        elif suffix in SOURCE_SUFFIXES or requires_full_selection(relative):
            full = True
            causes.append(relative.as_posix())
        elif cannot_change_a_unit(relative):
            unselecting.append(relative.as_posix())
    if (full or headers) and not entries:
        raise SelectionError("incomplete selection: no first-party compile database entries")
    scans = []
    skip_scans = (full and not scan_full and not deleted_sources
                  and not sources - by_file and all(p.exists() for p in headers))
    if (full or headers or sources) and not skip_scans:
        scans = (scan_runner or parallel)(dependencies, entries, jobs)
    matched_sources = set().union(*scans) if scans else set()
    # A source without its own command is valid when a configured variant's
    # ordinary or analyzer dependency closure consumes it.
    included_sources = {p for p in matched_sources - by_file
                        if p.is_relative_to(root) and p.suffix.lower() in SOURCE_SUFFIXES
                        and first_party(p.relative_to(root))}
    missing_sources = sources - by_file - matched_sources
    if missing_sources:
        source = min(missing_sources)
        raise SelectionError("missing compile database entry (possibly disabled configuration): "
                             f"{source.relative_to(root)}")
    fallback = []
    if headers and not full:
        mappings, incomplete = configured_header_inputs(root, build_dir) if build_dir else ({}, True)
        expanded = []
        unknown_generated = set()
        for scan in scans:
            closure = set(scan)
            pending = list(scan)
            while pending:
                dependency = pending.pop()
                if dependency in mappings:
                    for source in mappings[dependency] - closure:
                        closure.add(source)
                        pending.append(source)
                elif (dependency.is_relative_to(root / "scratch")
                      or (build_dir and dependency.is_relative_to(build_dir))):
                    unknown_generated.add(dependency)
            expanded.append(closure)
        scans = expanded
        matched = set().union(*scans)
        if headers - matched:
            fallback.append("changed header has no proven dependency mapping")
        if unknown_generated:
            fallback.append("generated dependency has no proven input mapping")
        if incomplete:
            fallback.append("unresolved configure/copy relationships")
        full = bool(fallback)
    selected = []
    changed_inputs = sources | headers
    for index, entry in enumerate(entries):
        if full or (scans and scans[index] & changed_inputs):
            if not entry["file"].is_file():
                raise SelectionError(f"stale database entry for deleted TU: {entry['file']}")
            selected.append(entry)
    return selected, {"full_selection": full, "selection_fallback": fallback, "scan_variants": len(scans),
                      "full_selection_causes": causes, "cannot_change_a_unit": unselecting,
                      "scan_skipped": skip_scans,
                      "cache": "disabled; fresh dependency scans",
                      "included_sources": sorted(p.relative_to(root).as_posix() for p in included_sources)}


def warning_family(option: str) -> str | None:
    if "shadow" in option:
        return "shadow"
    if "conversion" in option or "narrowing" in option or "shorten-64-to-32" in option:
        return "conversion"
    return None


def profile_compiler(entry: dict) -> str:
    name = executable_name(clean_arguments(entry["arguments"])[0])
    if "clang" in name:
        return "clang"
    if "gcc" in name or "g++" in name:
        return "gcc"
    if "profile_compiler" not in entry:
        # cc/c++ may be either compiler (including non-symlink platform aliases).
        # Probe once per variant; no shell, compilation, or generated outputs.
        output = execute([clean_arguments(entry["arguments"])[0], "--version"], entry["directory"])
        version = output.stdout + output.stderr
        if re.search(r"\bclang\b", version, re.I):
            entry["profile_compiler"] = "clang"
        elif re.search(r"\b(?:gcc|Free Software Foundation)\b|g\+\+", version, re.I):
            entry["profile_compiler"] = "gcc"
        else:
            raise SelectionError("cannot identify GCC/Clang warning-profile compiler")
    return entry["profile_compiler"]


def profile_flags(entry: dict, profile: str) -> list[str]:
    if profile == "none":
        return []
    if profile != "msvc-approx":
        raise SelectionError(f"unknown warning profile: {profile}")
    command = clean_arguments(entry["arguments"])
    if "-w" in command or "-Wno-everything" in command:
        return []
    # Conservatively keep an entire explicitly configured family unchanged.
    # This preserves disables, demotions and narrower subgroup exceptions even
    # where GCC and Clang disagree about group specificity and option order.
    configured = {warning_family(arg) for arg in command if arg.startswith("-W")}
    compiler = profile_compiler(entry)
    cxx = entry["file"].suffix.lower() != ".c" or "++" in executable_name(command[0])
    index = 1
    while index < len(command):
        arg = command[index]
        if arg == "-x":
            cxx = command[index + 1] == "c++"
        if arg in INPUT_VALUE_OPTIONS:
            index += 2
            continue
        if not arg.startswith("-") and checked_resolve(entry["directory"] / arg) == entry["file"]:
            break
        index += 1
    flags = []
    for mapping in MSVC_APPROX:
        for flag in mapping[compiler]:
            if (flag not in flags and warning_family(flag) not in configured
                    and (flag != "-Wnarrowing" or cxx)):
                flags.append(flag)
    return flags


def check_arguments(entry: dict, profile="none") -> list[str]:
    command = replay_arguments(entry)
    if profile != "none":
        compiler = profile_compiler(entry)
        command += profile_flags(entry, profile) + [
            "-fdiagnostics-color=never", "-fdiagnostics-show-option", "-fmessage-length=0",
            "-fno-caret-diagnostics" if compiler == "clang" else "-fno-diagnostics-show-caret"]
    return command


def first_party_warning_policy(entry: dict, *, fatal=False) -> bool:
    """Read the CMake helper's private marker, never a source/target name.

    Walk option operands so a definition-looking include path cannot opt in.
    Unknown marker versions and undefines refuse rather than weaken policy.
    """
    marker = "LUMINUMBRA_FIRST_PARTY_WARNING_POLICY"
    command = clean_arguments(entry["arguments"])
    enabled, index = False, 1
    # One pass bounded by the validated compile command's argument count.
    while index < len(command):
        arg = command[index]
        if arg in {"-D", "-U"}:
            option, value = arg, command[index + 1]
        else:
            option, value = arg[:2], arg[2:]
        if option in {"-D", "-U"} and value.split("=", 1)[0] == marker:
            if option != "-D" or value != marker + "=1":
                raise SelectionError("unsupported first-party warning policy marker: " + option + value)
            enabled = True
        index += 2 if arg in INPUT_VALUE_OPTIONS else 1
    if enabled and fatal:
        # CI enforces the complete contract independently of the local profile,
        # which deliberately preserves target-family calibration exceptions.
        if "-w" in command or "-Wno-everything" in command:
            raise SelectionError("CI cannot validate a warning-disabled first-party command")
        # More-specific diagnostic options can override a group regardless of
        # order. Refuse per-diagnostic disables/demotions conservatively rather
        # than guessing the compiler version's subgroup membership. Global
        # -Wno-error is safe: the explicit category errors below take precedence.
        # The first-party CMake helper also emits -Wno-error=unused-parameter.
        # Its MSVC /W4 /WX policy has no C4100 exception, so explicitly restore
        # that subgroup after the database flags without changing local policy.
        for flag in command:
            if flag.startswith("-Wno-") and flag not in {
                    "-Wno-error", "-Wno-fatal-errors", "-Wno-error=unused-parameter"}:
                raise SelectionError(f"CI cannot enforce fatal warning categories with {flag}")
    return enabled


def compile_command(entry: dict, output: Path, ccache=False, warning_profile="none",
                    fatal_profile=False) -> list[str]:
    """Replay each variant exactly, then append the optional profile."""
    strict = fatal_profile and first_party_warning_policy(entry, fatal=True)
    # CI replays targets outside the helper with only their normal flags.
    # The explicit local approximation remains independent of target policy.
    command = check_arguments(entry, "none" if fatal_profile and not strict else warning_profile)
    if strict:
        command += ["-Wall", "-Wextra", "-Wpedantic", "-Wunused", "-Wmissing-field-initializers",
                    "-Werror=all", "-Werror=extra", "-Werror=pedantic", "-Werror=shadow=global",
                    "-Werror=conversion", "-Werror=sign-conversion", "-Werror=narrowing",
                    "-Werror=unused", "-Werror=unused-parameter", "-Werror=missing-field-initializers"]
    return (["ccache"] if ccache else []) + command + ["-c", "-o", str(output)]


def variant_key(entry: dict, profile: str) -> str:
    data = {"file": str(entry["file"]), "directory": str(entry["directory"]),
            "arguments": check_arguments(entry, profile)}
    return hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()


def clean_prefixes(root: Path, prefixes: list[Path]) -> tuple[Path, ...]:
    resolved = []
    for prefix in prefixes:
        path = checked_resolve(root / prefix)
        if prefix.is_absolute() or ".." in prefix.parts or not path.is_relative_to(root) or not path.is_dir():
            raise SelectionError("clean prefixes must be existing checkout-relative directories")
        resolved.append(path)
    return tuple(sorted(set(resolved)))


def read_warning_baseline(path: Path) -> list[dict]:
    data = json.loads(path.read_text(encoding="utf-8"))
    fields = {"variant", "file", "line", "column", "option", "message", "source_line"}
    if (not isinstance(data, dict) or set(data) != {"version", "diagnostics"}
            or type(data["version"]) is not int or data["version"] != 1
            or not isinstance(data["diagnostics"], list)):
        raise SelectionError("unsupported warning baseline")
    for record in data["diagnostics"]:
        if (not isinstance(record, dict) or set(record) != fields
                or any(not isinstance(record[f], str) for f in fields - {"line", "column"})
                or any(type(record[f]) is not int or record[f] < 1 for f in ("line", "column"))
                or not warning_family(record["option"])
                or not re.fullmatch(r"[0-9a-f]{64}", record["variant"])):
            raise SelectionError("malformed warning baseline diagnostic")
    return data["diagnostics"]


def profile_diagnostics(result, entry: dict, profile: str, root: Path,
                        prefixes: tuple[Path, ...]) -> tuple[list[dict], list[dict], bool]:
    """Recognize only added profile diagnostics; unknown errors fail closed.

    Diagnostics stay visible. A baseline changes only their blocking status.
    Source-line content prevents accepting an edited offending line at the same
    location. Variant identity includes the complete ordered replay and layer.
    """
    families = {warning_family(flag) for flag in profile_flags(entry, profile)}
    records, errors, unknown_error = [], [], False
    # An early-stop option can hide a later, new diagnostic behind a calibrated
    # error. Such a partial stream cannot establish a passing check.
    fatal_errors = False
    for flag in clean_arguments(entry["arguments"]):
        if flag in {"-Wfatal-errors", "-Wno-fatal-errors"}:
            fatal_errors = flag == "-Wfatal-errors"
    pattern = re.compile(r"^(.*?):([1-9][0-9]*):([1-9][0-9]*): (warning|error): "
                         r"(.*?) \[-W(?:error(?:=|,-W))?([a-zA-Z0-9_+.=-]+)\]$")
    for line in (result.stdout + "\n" + result.stderr).splitlines():
        match = pattern.fullmatch(line)
        if not match:
            unknown_error |= bool(re.search(r"\b(?:fatal )?error:", line))
            continue
        filename, lineno, column, severity, message, option = match.groups()
        path = checked_resolve(entry["directory"] / filename)
        family = warning_family(option)
        # Clean scopes cannot acquire conversion baseline exemptions, including
        # diagnostics in a baseline header included by a clean translation unit.
        clean = family == "conversion" and any(
            path.is_relative_to(p) or entry["file"].is_relative_to(p) for p in prefixes)
        if family not in families or clean or not path.is_relative_to(root) or not path.is_file():
            unknown_error |= severity == "error"
            continue
        lines = path.read_text(encoding="utf-8").splitlines()
        if int(lineno) > len(lines):
            unknown_error |= severity == "error"
            continue
        record = {"variant": variant_key(entry, profile), "file": path.relative_to(root).as_posix(),
                  "line": int(lineno), "column": int(column), "option": option,
                  "message": message, "source_line": lines[int(lineno) - 1]}
        records.append(record)
        if severity == "error":
            errors.append(record)
    return records, errors, unknown_error or (fatal_errors and bool(errors))


def gate_config(root: Path) -> dict:
    try:
        return _TIDY.gate_config(root)
    except ValueError as error:
        raise SelectionError("unsupported curated tidy configuration") from error


def ci_gate_file(root: Path, source: Path) -> bool:
    """Read the ordered literal shell case patterns used by the CI gate."""
    text = (root / "scripts/tidy.sh").read_text(encoding="utf-8")
    match = re.search(r'is_first_party_tu\(\) \{\s*case "\$1" in(.*?)esac\s*return 1\s*\}', text, re.S)
    if not match:
        raise SelectionError("cannot read curated tidy file filter")
    body = match[1].replace("\\\n", "")
    branches = re.findall(r"\s*([^()]+)\)\s*return ([01])\s*;;", body)
    remainder = re.sub(r"\s*([^()]+)\)\s*return ([01])\s*;;", "", body)
    if not branches or remainder.strip():
        raise SelectionError("unsupported curated tidy file filter")
    rules = []
    for patterns, status in branches:
        for pattern in patterns.split("|"):
            pattern = pattern.strip()
            if not re.fullmatch(r"[a-zA-Z0-9_./*+-]+", pattern):
                raise SelectionError("unsupported curated tidy file pattern")
            rules.append((pattern, status))
    relative = source.relative_to(root).as_posix()
    for pattern, status in rules:
        if fnmatch.fnmatchcase(relative, pattern):
            return status == "0"
    return False


def run_checks(args, root: Path, selected: list[dict], build_dir: Path) -> list[dict]:
    scratch = root / "scratch"
    if scratch.is_symlink() or not checked_resolve(scratch).is_relative_to(root):
        raise SelectionError("scratch escapes checkout")
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="local-checks-", dir=scratch) as temporary:
        work = Path(temporary)
        if args.command == "compile":
            if args.ccache and not shutil.which("ccache"):
                raise SelectionError("ccache not found")
            def compile_one(item):
                index, entry = item
                profile = args.warning_profile
                output = work / f"{index}.o"
                if args.write_warning_baseline or args.baseline_records:
                    # Calibration cannot excuse an error in the target's own
                    # policy. Verify that policy first, before adding warnings.
                    execute(compile_command(entry, output, args.ccache), entry["directory"])
                command = compile_command(entry, output, args.ccache, profile)
                if profile == "none":
                    result = execute(command, entry["directory"])
                    return result.stdout + result.stderr, []
                result = execute(command, entry["directory"], check=False)
                records, errors, unknown = profile_diagnostics(
                    result, entry, profile, root, args.clean_prefixes)
                allowed = records if args.write_warning_baseline else args.baseline_records
                if result.returncode and (result.returncode != 1 or unknown or not errors
                                          or any(record not in allowed for record in errors)):
                    raise SelectionError(f"command failed ({result.returncode}): {shlex.join(command)}\n"
                                         + result.stdout + result.stderr)
                accepted = f"Accepted {len(errors)} calibrated profile diagnostics.\n" if errors else ""
                return accepted + result.stdout + result.stderr, records
            diagnostics = []
            for output, records in parallel(compile_one, list(enumerate(selected)), args.jobs):
                print(output, end="")
                diagnostics.extend(records)
            return diagnostics
        else:
            tidy = shutil.which("clang-tidy-18") or shutil.which("clang-tidy")
            if not tidy:
                raise SelectionError("clang-tidy-18 or clang-tidy not found")
            config = checked_resolve(root / args.config_file)
            if not config.is_file():
                raise SelectionError(f"missing tidy configuration: {config}")
            def tidy_one(item):
                index, entry = item
                # One database per variant ensures clang-tidy does not silently
                # choose only the first target's flags for a duplicated TU.
                directory = work / str(index)
                directory.mkdir()
                (directory / "compile_commands.json").write_text(json.dumps([{
                    "file": str(entry["file"]), "directory": str(entry["directory"]),
                    "arguments": replay_arguments(entry) + ["-c", "-o", str(directory / "tidy.o")],
                }]), encoding="utf-8")
                commands = [[tidy, "-quiet", "-p", str(directory),
                             f"--config-file={config}", str(entry["file"])]]
                if args.also_ci_gate and ci_gate_file(root, entry["file"]):
                    commands.append([tidy, "-quiet", "-p", str(directory),
                                     "--config=" + json.dumps(gate_config(root)),
                                     str(entry["file"])])
                output = []
                for command in commands:
                    result = execute(command, root)
                    output.append(result.stdout + result.stderr)
                return "".join(output)
            for output in parallel(tidy_one, list(enumerate(selected)), args.jobs):
                print(output, end="")
    return []


def warning_baseline_destination(root: Path, destination: Path) -> Path:
    scratch = root / "scratch"
    if scratch.is_symlink() or destination.is_symlink():
        raise SelectionError("new warning baseline must be a fresh file under scratch")
    destination = checked_resolve(destination)
    if (destination.exists() or not destination.parent.is_dir()
            or not destination.is_relative_to(checked_resolve(scratch))):
        raise SelectionError("new warning baseline must be a fresh file under scratch")
    return destination


def publish_warning_baseline(root: Path, destination: Path, diagnostics: list[dict]) -> None:
    """Publish a new local baseline only after every variant passes calibration."""
    destination = warning_baseline_destination(root, destination)
    # Exclusive creation leaves an existing baseline untouched, including races.
    # Serialize before opening and remove incomplete writes on I/O failure.
    text = json.dumps({"version": 1, "diagnostics": diagnostics}, sort_keys=True, indent=2) + "\n"
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=destination.parent,
                                         prefix="warning-baseline-", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(text)
        os.link(temporary, destination)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def publish_ci_summary(destination: Path | None, report: dict) -> None:
    text = json.dumps(report, sort_keys=True, indent=2, ensure_ascii=True)
    print(text, flush=True)
    if destination:
        # Full argument vectors stay in the log. Compact identities let even a
        # tree-wide selection fit the hosted summary's size bound.
        summary = dict(report)
        summary["command_variants"] = {
            label: [{"file": record["file"], "directory": record["directory"],
                     "command_sha256": hashlib.sha256(
                         json.dumps(record, sort_keys=True).encode()).hexdigest()}
                    for record in records]
            for label, records in report.get("command_variants", {}).items()}
        text = json.dumps(summary, sort_keys=True, indent=2, ensure_ascii=True)
        with destination.open("a", encoding="utf-8") as stream:
            stream.write("\n### Fast compile / GCC + clang-tidy\n\n")
            if "header_coverage" in report:
                coverage = report["header_coverage"]
                done = coverage["compiled_count"]
                left = coverage["left_for_full_build_count"]
                stream.write(f"**{report['status']}**. "
                             f"Compiled {done} file{'s' if done != 1 else ''}. "
                             f"Left {left} file{'s' if left != 1 else ''} for the full build. "
                             "See `header_coverage` for both lists.\n\n")
            stream.write("<pre>" +
                         text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;") +
                         "</pre>\n")


def publish_ci_evidence(destination: Path | None, report: dict) -> None:
    """Replace evidence only after serialization, writing and closing succeed.

    The temporary file shares the destination filesystem and is closed before
    replacement, including on Windows. Failed writes preserve prior evidence.
    """
    if destination is None:
        return
    text = json.dumps(report, sort_keys=True, indent=2, ensure_ascii=True) + "\n"
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=destination.parent,
                                         prefix="fast-evidence-", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(text)
        os.replace(temporary, destination)
        temporary = None
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def scan_identity(root: Path, databases: dict[str, list[dict]]) -> str:
    """Bind the same-job handoff to every variant and the actual configured tree.

    HEAD alone misses generated headers and newly shadowing, untracked includes.
    Keep the handoff and CI reports outside the tree so writing them cannot change
    the digest. Compiler installations are fixed between steps of this job.
    """
    spec = importlib.util.spec_from_file_location("_scan_inputs", ROOT / "tools/ci/offline_deps.py")
    inputs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(inputs)
    identity = [root, inputs.source_digest(root), databases, _DEPS.environment_fingerprint(),
                os.environ.get("PATH"), os.environ.get("GITHUB_RUN_ID"), os.environ.get("GITHUB_RUN_ATTEMPT"),
                os.environ.get("GITHUB_JOB")]
    return hashlib.sha256(json.dumps(identity, sort_keys=True, default=str).encode()).hexdigest()


def publish_ci_scans(destination: Path, output: Path, identity: str, scans: dict) -> None:
    """Store raw dependency sets in database order, before any cross-compiler union."""
    # Intern repeated paths so large system include closures stay small.
    paths = {}
    rows = {label: [[paths.setdefault(path, len(paths)) for path in scan] for scan in variants]
            for label, variants in scans.items()}
    data = {"identity": identity, "paths": list(map(str, paths)), "scans": rows}
    publish_ci_evidence(destination, data)
    with output.open("a", encoding="utf-8") as stream:
        stream.write(f"scan_sha256={_DEPS.sha256_file(destination)}\n")


def ci_route(args, root: Path) -> int:
    """Only proven non-native changes avoid provisioning; uncertainty validates."""
    full, reason = args.full_selection, "configured native validation"
    try:
        changed = changed_paths(root, args.base_ref, False, False)
        if not changed:
            full = True
            reason = "empty diff; validate conservatively"
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        full, changed = True, set()
        reason = f"uncertain diff; validate conservatively: {error}"
    native = full or any(_PATHS.needs_cpp(p.relative_to(root).as_posix()) for p in changed)
    report = {"status": reason if native else "No native work: verified documentation/Python-only changes.",
              "native": native, "full_selection": full,
              "selected": [], "command_variants": {}, "unsupported_configurations": [],
              "selection_note": ("route only classifies native versus non-native work and never selects "
                                 "translation units, so selected is always empty here; the replay "
                                 "step computes and logs the real selection"),
              "scan_seconds": 0, "compile_seconds": 0, "tidy_seconds": 0}
    publish_ci_summary(args.summary_file, report)
    if args.output:
        with args.output.open("a", encoding="utf-8") as stream:
            stream.write(f"native={str(native).lower()}\nfull={str(full).lower()}\n")
    return 0


def ci_cache_key(root: Path, entries: list[dict], tracked: list[Path]) -> str:
    """Namespace ccache by tool identity, resolved policy and build inputs.

    ccache additionally hashes each compilation's preprocessed dependency content;
    this namespace never serves as evidence to skip a dependency scan or tidy.
    """
    compilers = sorted({clean_arguments(e["arguments"])[0] for e in entries})
    identity = []
    for compiler in compilers:
        result = execute([compiler, "--version"], root)
        identity.append([compiler, result.stdout, result.stderr])
    inputs = {}
    for path in sorted(tracked):
        relative = path.relative_to(root)
        if (path.name in {"CMakeLists.txt", "CMakePresets.json", ".clang-tidy"}
                or relative.as_posix() in TIDY_POLICY_FILES
                or path.suffix == ".cmake" or relative.parts[0] in {"cmake", "deps", "vcpkg"}
                or relative.as_posix() in {"tools/ci/changed_tus.py", "tools/ci/deps-lock.json",
                                           "scripts/tidy_cache.py"}):
            inputs[relative.as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
    data = {"configuration": "Linux Release; Diligent OFF; warnings ON",
            "warning_profile": "msvc-approx; fatal for helper targets; other targets use database flags; no calibration",
            "compiler_identity": identity, "build_inputs": inputs,
            "commands": [{"directory": str(e["directory"]),
                          "arguments": compile_command(e, Path("selected.o"),
                                                       warning_profile="msvc-approx", fatal_profile=True)}
                         for e in entries]}
    return "fast-compile-msvc-approx-" + hashlib.sha256(
        json.dumps(data, sort_keys=True).encode()).hexdigest()


def load_tidy_timings(root: Path) -> dict[str, float]:
    """Recorded fast-lane tidy seconds per source file; an absent file records nothing."""
    path = root / CI_TIDY_TIMINGS_FILE
    if not path.exists():
        return {}
    try:
        data = json.loads(checked_resolve(path).read_text(encoding="utf-8"))
    except json.JSONDecodeError as error:
        raise SelectionError(f"cannot read {CI_TIDY_TIMINGS_FILE}: {error}") from error
    units = data.get("tidy_seconds") if isinstance(data, dict) and data.get("version") == 1 else None
    if not isinstance(units, dict) or any(
            not isinstance(name, str) or isinstance(seconds, bool)
            or not isinstance(seconds, (int, float)) or not math.isfinite(seconds) or seconds <= 0
            for name, seconds in units.items()):
        raise SelectionError(f"unsupported {CI_TIDY_TIMINGS_FILE}: expected version 1 and a "
                             "tidy_seconds map of file to positive finite seconds")
    return {name: float(seconds) for name, seconds in units.items()}


def header_order(root: Path, files: set[Path], headers: set[Path]) -> dict[Path, int]:
    """Use literal includes only to order probes. Compiler scans prove consumption."""
    directories = {path.parent for path in headers}
    # Public include/luminumbra/<module> headers have implementations under
    # src/<library>/<module>. Private headers usually live beside their users.
    modules = {path.parent.name for path in headers if path.is_relative_to(root / "include")}
    names = {path.name for path in headers}
    include = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"]([^>"\r\n]+)[>"]', re.M)

    def priority(path):
        if not path.is_file():
            raise SelectionError(f"stale database entry for deleted TU: {path}")
        text = path.read_text(encoding="utf-8", errors="replace")
        direct = any(Path(match[1]).name in names for match in include.finditer(text))
        relative = path.relative_to(root)
        same_module = path.parent in directories or bool(modules.intersection(relative.parts[:-1]))
        return not direct, not same_module, relative.as_posix()

    return {path: rank for rank, path in enumerate(sorted(files, key=priority))}


class HeaderSelection:
    """Plan whole files across both databases, keeping unknown consumers visible."""

    def __init__(self, root: Path, databases: dict[str, list[dict]], headers: set[Path],
                 jobs: int, timings: dict[str, float]):
        self.root = root
        self.databases = databases
        self.jobs = jobs
        self.timings = timings
        self.headers = {checked_resolve(path) for path in headers}
        self.counts = {label: Counter(e["file"] for e in entries)
                       for label, entries in databases.items()}
        self.candidates = set(self.counts["gcc"]) | set(self.counts["clang"])
        self.order = header_order(root, self.candidates, self.headers)
        self.consumers: set[Path] = set()
        self.scanned = Counter()
        self.stop_reason: str | None = None
        self.replay: dict[str, list[dict]] = {}

    def fit(self, files: set[Path], remaining: float) -> tuple[list[Path], float]:
        """Keep all variants of each admitted file, including partly filled batches."""
        chosen = []
        gcc = clang = extra = cost = 0
        for path in sorted(files, key=lambda p: (p not in self.consumers, self.order[p])):
            next_gcc = gcc + self.counts["gcc"][path]
            next_clang = clang + self.counts["clang"][path]
            if next_gcc + next_clang > CI_REPLAY_VARIANT_BUDGET:
                continue
            recorded = self.timings.get(path.relative_to(self.root).as_posix(), 0)
            slow = extra + max(0, recorded - CI_TIDY_SECONDS) * (next_clang - clang)
            seconds = (math.ceil(next_gcc / self.jobs) * CI_COMPILE_SECONDS
                       + math.ceil(next_clang / self.jobs) * CI_TIDY_SECONDS + slow)
            if seconds + CI_REPLAY_MARGIN_SECONDS <= remaining:
                chosen.append(path)
                gcc, clang, extra, cost = next_gcc, next_clang, slow, seconds
        return chosen, cost

    def scan(self, budget: CiBudget) -> dict[str, list[set[Path]]]:
        """Return database-ordered scans only when both databases are complete."""
        tasks = [(label, index, entry) for label, entries in self.databases.items()
                 for index, entry in enumerate(entries)]
        tasks.sort(key=lambda task: self.order[task[2]["file"]])
        jobs = max(self.jobs, min(CI_SCAN_JOBS, os.cpu_count() or 1))

        def stop_after(batch, scans):
            for (label, _, entry), found in zip(batch, scans, strict=True):
                self.scanned[label] += 1
                if self.headers & found:
                    self.consumers.add(entry["file"])
            if sum(self.scanned.values()) == len(tasks):
                return False
            left = budget.remaining()
            fitting, cost = self.fit(self.consumers, left)
            # Leave room for at least one replay batch and a final scan batch.
            reserve = max(cost, CI_COMPILE_SECONDS + CI_TIDY_SECONDS)
            if fitting and len(fitting) < len(self.consumers):
                self.stop_reason = "confirmed consumers exceed the replay budget"
            elif left <= reserve + 2 * CI_REPLAY_MARGIN_SECONDS:
                self.stop_reason = "reserving time for replay"
            return self.stop_reason is not None

        scans = budget.map("scan-headers", lambda task: dependencies(task[2]), tasks, jobs,
                           lambda _, task: task[0] + ":" + unit_name(self.root, task[2], task[1]),
                           stop_after=stop_after)
        if self.stop_reason:
            budget.log(f"stopped after {len(scans)} of {len(tasks)} scans: {self.stop_reason}")
            return {}
        ordered = {label: [None] * len(entries) for label, entries in self.databases.items()}
        for (label, index, _), found in zip(tasks, scans, strict=True):
            ordered[label][index] = found
        return ordered

    def select_replay(self, candidates: set[Path], budget: CiBudget, report: dict) -> None:
        self.candidates = candidates
        # Deferring a file must not excuse a warning-policy violation. This
        # check uses the database flags without launching compiler probes.
        for entry in self.databases["gcc"]:
            if entry["file"] in candidates:
                first_party_warning_policy(entry, fatal=True)
        chosen, cost = self.fit(candidates, budget.remaining())
        rank = {path: index for index, path in enumerate(chosen)}
        for label, entries in self.databases.items():
            self.replay[label] = sorted((e for e in entries if e["file"] in rank),
                                        key=lambda e: rank[e["file"]])
        report["estimated_replay_seconds"] = cost
        if self.stop_reason:
            scope = (f"Dependency scans stopped early ({self.stop_reason}). "
                     "Every configured file remains a possible consumer.")
        elif any(report[label + "_selection"].get("full_selection") for label in self.databases):
            scope = "Scans finished but could not narrow the set of possible consumers."
        else:
            scope = "Scans finished in both databases."
        report["selection_explanation"] = (
            f"{scope} Header replay selected {len(chosen)} of {len(candidates)} candidate files. "
            "Confirmed consumers get priority, followed by other candidates in include and "
            "module order.")

    def coverage(self, report: dict) -> dict:
        """Count a file as compiled only after every GCC variant has succeeded."""
        finished = report["progress"]["unit_seconds"].get("compile", {})
        compiled = Counter(entry["file"] for index, entry in enumerate(self.replay.get("gcc", []))
                           if unit_name(self.root, entry, index) in finished)
        done, left = [], []
        for path in sorted(self.candidates):
            name = path.relative_to(self.root).as_posix()
            if compiled[path] and compiled[path] == self.counts["gcc"][path]:
                done.append(name)
            else:
                left.append(name)
        return {"compiled": done, "compiled_count": len(done),
                "left_for_full_build": left, "left_for_full_build_count": len(left),
                "confirmed_consumers": sorted(p.relative_to(self.root).as_posix()
                                              for p in self.consumers),
                "scan_complete": all(self.scanned[label] == len(entries)
                                     for label, entries in self.databases.items())}


def tidy_unjudged(root: Path, selected: list[dict], timings: dict[str, float],
                  remaining: float) -> dict[int, dict]:
    """Select the tidy units whose recorded time cannot fit the budget left.

    Only a recorded time can defer a unit; a unit with no record still runs and,
    if it overruns, ends the job with the budget result as before.
    """
    left = max(0.0, remaining)
    unjudged = {}
    for index, entry in enumerate(selected):
        relative = entry["file"].relative_to(root).as_posix()
        expected = timings.get(relative)
        if expected is not None and expected >= left:
            unjudged[index] = {"unit": unit_name(root, entry, index), "file": relative,
                               "recorded_tidy_seconds": expected, "remaining_seconds": round(left, 1)}
    return unjudged


def ci_tidy(root: Path, selected: list[dict], work: Path, jobs: int, runner=None,
            skip=frozenset()) -> None:
    tidy = shutil.which("clang-tidy-18") or shutil.which("clang-tidy")
    if not tidy:
        raise SelectionError("clang-tidy-18 or clang-tidy not found")
    config = checked_resolve(root / ".clang-tidy")
    def tidy_one(item):
        index, entry = item
        arguments = replay_arguments(entry)
        directory = work / f"tidy-{index}"
        directory.mkdir()
        (directory / "compile_commands.json").write_text(json.dumps([{
            "file": str(entry["file"]), "directory": str(entry["directory"]),
            "arguments": arguments + ["-c", "-o", str(directory / "tidy.o")],
        }]), encoding="utf-8")
        manifest = directory / "selected.files0"
        manifest.write_bytes(os.fsencode(entry["file"]) + b"\0")
        outputs = []
        commands = [
            [tidy, "-quiet", "-p", str(directory),
             "--config-file=" + str(config), str(entry["file"])],
            ["bash", str(root / "scripts/tidy.sh"), "--build-dir", str(directory.relative_to(root)),
             "--jobs", "1", "--files0-from", str(manifest)],
        ]
        # Run both configurations even if the advisory invocation fails parsing.
        errors = []
        for command in commands:
            try:
                result = execute(command, root)
                outputs.append(result.stdout + result.stderr)
            except BudgetExceeded:
                raise
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                errors.append(str(error))
        if errors:
            raise SelectionError("\n".join(errors))
        return "".join(outputs)
    # Skipped units keep their variant index so names stay the same in logs and evidence.
    items = [(index, entry) for index, entry in enumerate(selected) if index not in skip]
    outputs = (runner(tidy_one, items, jobs) if runner else parallel(tidy_one, items, jobs))
    for output in outputs:
        print(output, end="")


class _CiPublicationError(Exception):
    """Internal exit-status signal, including when publication overrides cancellation."""


def explain_selection(report: dict) -> str:
    """Say why the units were selected and whether dependencies were scanned."""
    details = [report[key] for key in ("gcc_selection", "clang_selection") if key in report]
    def names(key):
        found = sorted({name for detail in details for name in detail.get(key, ())})
        return ", ".join(found[:5]) + (f" and {len(found) - 5} more" if len(found) > 5 else "")
    causes, inert = names("full_selection_causes"), names("cannot_change_a_unit")
    fallback = sorted({why for detail in details for why in detail.get("selection_fallback", ())})
    if causes:
        text = f"Every unit selected because of: {causes}."
    elif fallback:
        text = f"Every unit selected because: {'; '.join(fallback)}."
    else:
        text = "Selected the units that consume a changed source or header."
    if inert:
        text += f" Selecting no unit by themselves (no build step reads them): {inert}."
    skipped = [detail.get("scan_skipped", False) for detail in details]
    if skipped and all(skipped):
        text += " Dependency scans skipped: they could not change this selection."
    elif any(skipped):
        text += " Dependency scans skipped for one compiler database."
    return text


def record_ci_selection(report: dict, root: Path, label: str, entries: list[dict]) -> None:
    report["selected"][label] = [e["file"].relative_to(root).as_posix() for e in entries]
    report["command_variants"][label] = [
        {"file": e["file"].relative_to(root).as_posix(), "directory": str(e["directory"]),
         "arguments": clean_arguments(e["arguments"])} for e in entries]


def ci_checks(args, root: Path) -> int:
    try:
        return _ci_checks(args, root)
    except _CiPublicationError:
        return 1
    finally:
        global _ACTIVE_BUDGET
        _ACTIVE_BUDGET = None


def _ci_checks(args, root: Path) -> int:
    report = {"status": "failed", "selected": {}, "command_variants": {},
              "scan_seconds": 0, "compile_seconds": 0, "tidy_seconds": 0,
              "warning_profile": "msvc-approx (fatal for helper targets; other targets use database flags; no calibration)",
              "unsupported_configurations": [
                  "Configured Linux Release only; Diligent OFF. Windows/MSVC, UCRT64, "
                  "ASan and optional backend coverage remain with existing full lanes."],
              "cache": "runner-local ccache only; 250 MB; no remote restore or save"}
    phase, started = "scan_seconds", time.monotonic()
    seconds = getattr(args, "time_budget_seconds", CI_TIME_BUDGET_SECONDS)
    job_started = getattr(args, "job_started_epoch", None)
    if job_started is not None:
        # Setup before this command (checkout, dependencies, configures) already
        # used part of the job timeout; never plan past it.
        job_elapsed = max(0.0, time.time() - job_started)
        seconds = max(0.0, min(seconds, CI_JOB_TIMEOUT_SECONDS - CI_JOB_RESERVE_SECONDS - job_elapsed))
    budget = CiBudget(seconds, started)
    global _ACTIVE_BUDGET
    _ACTIVE_BUDGET = budget
    namespace_before = os.environ.get("CCACHE_NAMESPACE")
    header_plan = None
    try:
        if job_started is not None:
            budget.log(f"{job_elapsed:.0f}s of the job already used; time budget {seconds:g}s")
            if seconds <= 0:
                raise BudgetExceeded("the job's own setup used the time left before its timeout; "
                                     "nothing was started")
        if not 1 <= args.jobs <= 4:
            raise SelectionError("CI --jobs must be between 1 and 4")
        if not args.build_dir or not args.clang_build_dir:
            raise SelectionError("CI requires GCC and Clang build directories")
        try:
            changed = changed_paths(root, args.base_ref, False, False)
        except (ValueError, OSError, subprocess.SubprocessError):
            if not args.full_selection:
                raise
            changed = set()
        if args.full_selection:
            reason = ("full selection requested by the route step (empty diff, uncertain diff or an "
                      "input that needs every translation unit)")
        elif not changed:
            reason = "no changed paths; falling back to full selection"
        else:
            reason = "selection by dependency scan of the changed paths"
        if args.full_selection or not changed:
            changed.add(root / "CMakeLists.txt")
        report["selection_reason"] = reason
        report["changed_count"] = len(changed)
        # Admit both databases before spending the scan budget on either one.
        builds, databases = {}, {}
        for label, directory in (("gcc", args.build_dir), ("clang", args.clang_build_dir)):
            builds[label] = checked_resolve(root / directory)
            databases[label] = read_database(root, builds[label])
            if not databases[label]:
                raise SelectionError(f"empty {label} first-party compile database")
        budget.log(f"{reason}; {len(changed)} changed paths"
                   + (": " + ", ".join(sorted(p.relative_to(root).as_posix() for p in changed)[:10])
                      if changed else "") + f"; time budget {budget.seconds:g}s")
        budget.log("the route step always reports selected [] because it never selects "
                   "translation units; the selection below is the real one")
        tracked = [root / os.fsdecode(p) for p in subprocess.check_output(
            ["git", "ls-files", "-z"], cwd=root).split(b"\0") if p]
        timings = load_tidy_timings(root)
        # Only a changed header or template could need these scans again.
        scan_id, raw_scans = None, {}
        if getattr(args, "scan_file", None) and args.output and any(
                p.suffix.lower() in HEADER_SUFFIXES or p.suffix.lower() == ".in" for p in changed):
            try:
                scan_id = scan_identity(root, databases)
            except (OSError, ValueError) as error:
                budget.log(f"cannot identify inputs for scan reuse: {error}")
        # Source changes need exhaustive proof in each compiler, even alongside
        # a header. Keep the existing full-selection route for build inputs.
        headers = {p for p in changed if p.suffix.lower() in HEADER_SUFFIXES}
        if headers and all(p.suffix.lower() not in SOURCE_SUFFIXES
                           and not requires_full_selection(p.relative_to(root))
                           for p in changed - headers):
            header_plan = HeaderSelection(root, databases, headers, args.jobs, timings)
            raw_scans = header_plan.scan(budget)
        selections = {}
        for label, entries in databases.items():
            build = builds[label]
            # Dependency scanning proves consumption of included sources as well
            # as standalone TUs. Its coverage refusal precedes expensive replay
            # and cannot be bypassed by the replay deferral budget.
            def scan_runner(function, items, jobs, label=label):
                if header_plan:
                    return raw_scans[label]
                jobs = max(jobs, min(CI_SCAN_JOBS, os.cpu_count() or 1))
                scans = budget.map("scan-" + label, function, items, jobs,
                                   lambda index, entry: unit_name(root, entry, index))
                if scan_id:
                    raw_scans[label] = scans
                return scans
            # A full selection that must prove nothing is deferred whenever this
            # database alone exceeds the replay budget, so scanning it is pure
            # delay (the 32-minute silent run): skip the scans in that case.
            if header_plan and header_plan.stop_reason:
                # A partial scan cannot rule out any indirect or generated
                # consumer. Keep every file as a candidate for the full build.
                selected = entries
                selection = {"full_selection": True, "scan_variants": header_plan.scanned[label],
                             "selection_fallback": [header_plan.stop_reason]}
            else:
                selected, selection = select(root, entries, changed, args.jobs, build,
                                             scan_runner=scan_runner,
                                             scan_full=len(entries) <= CI_REPLAY_VARIANT_BUDGET)
            action = "considering" if header_plan else "selected"
            budget.log(f"{label}: {action} {len(selected)} of {len(entries)} command variants "
                       f"(full_selection={selection.get('full_selection')}, "
                       f"scan_skipped={selection.get('scan_skipped', False)}, "
                       f"fallback={selection.get('selection_fallback') or 'none'})")
            selections[label] = selected
            report[label + "_selection"] = selection
            if not header_plan:
                # Keep the first selection visible if the other compiler fails.
                record_ci_selection(report, root, label, selected)
            if header_plan and header_plan.stop_reason:
                missing = "not evaluated: incomplete header dependency scans"
            elif selection.get("scan_skipped"):
                missing = "not evaluated: dependency scan skipped for a deferred full selection"
            else:
                configured = {e["file"] for e in entries}
                configured.update(root / p for p in selection.get("included_sources", []))
                missing = sorted(p.relative_to(root).as_posix() for p in tracked
                                 if p.suffix.lower() in SOURCE_SUFFIXES
                                 and first_party(p.relative_to(root))
                                 and checked_resolve(p) not in configured)
            report["unsupported_configurations"].append({label + "_unconfigured_sources": missing})
        # Union the dependency-expanded file selections across compiler contexts.
        # Replay every variant in each database; a cross-context missing TU fails.
        union = {e["file"] for selected in selections.values() for e in selected}
        for label, entries in databases.items():
            if union - {e["file"] for e in entries}:
                raise SelectionError(f"selected TU missing from {label} database")
        if header_plan:
            header_plan.select_replay(union, budget, report)
            selections = header_plan.replay
        else:
            report["selection_explanation"] = explain_selection(report)
            for label, entries in databases.items():
                selections[label] = [e for e in entries if e["file"] in union]
        for label, entries in selections.items():
            record_ci_selection(report, root, label, entries)
        gcc = selections["gcc"]
        # Admission and identity precede budget deferral. In particular, a
        # warning-policy refusal or unsafe Clang replay cannot become success.
        commands = {
            "gcc": [{"file": str(e["file"]), "directory": str(e["directory"]),
                     "arguments": compile_command(e, Path("selected.o"),
                                                  warning_profile="msvc-approx", fatal_profile=True)}
                    for e in gcc],
            "clang": [{"file": str(e["file"]), "directory": str(e["directory"]),
                       "arguments": replay_arguments(e)} for e in selections["clang"]],
        }
        fingerprint_data = {"commands": commands, "tidy_policy": {
            name: hashlib.sha256(checked_resolve(root / name).read_bytes()).hexdigest()
            for name in TIDY_POLICY_FILES}}
        report["command_fingerprint"] = hashlib.sha256(
            json.dumps(fingerprint_data, sort_keys=True).encode()).hexdigest()
        report["cache_namespace"] = ci_cache_key(root, gcc, tracked)
        report["selected_count"] = sum(len(selected) for selected in selections.values())
        report["replay_variant_budget"] = CI_REPLAY_VARIANT_BUDGET
        first = [f"{label}:{e['file'].relative_to(root).as_posix()}"
                 for label, group in selections.items() for e in group][:10]
        budget.log(f"selected {report['selected_count']} command variants "
                   f"({', '.join(f'{k} {len(v)}' for k, v in selections.items())}); "
                   f"replay budget {CI_REPLAY_VARIANT_BUDGET}; first entries: {', '.join(first) or 'none'}")
        if scan_id and raw_scans.keys() == databases.keys():
            try:
                publish_ci_scans(args.scan_file, args.output, scan_id, raw_scans)
            except (OSError, ValueError) as error:
                budget.log(f"cannot pass scans to the strict ratchet: {error}")
        budget.log(report["selection_explanation"])
        if header_plan and not gcc:
            report["status"] = "deferred"
            report["reason"] = ("No complete file fits the remaining time and variant budget. "
                                "All candidates are left for the full required builds.")
            return 0
        if report["selected_count"] > CI_REPLAY_VARIANT_BUDGET:
            report["status"] = "deferred"
            report["reason"] = (
                f"Selection of {report['selected_count']} command variants exceeds the fast-lane "
                f"budget of {CI_REPLAY_VARIANT_BUDGET}; deferred to the full required builds. "
                "This job compiled and linted none of them. " + report["selection_explanation"])
            return 0
        os.environ["CCACHE_NAMESPACE"] = report["cache_namespace"]
        if not shutil.which("ccache"):
            raise SelectionError("ccache not found")
        scratch = root / "scratch"
        if scratch.is_symlink() or not checked_resolve(scratch).is_relative_to(root):
            raise SelectionError("scratch escapes checkout")
        scratch.mkdir(exist_ok=True)
        report[phase] = round(time.monotonic() - started, 3)
        with tempfile.TemporaryDirectory(prefix="fast-checks-", dir=scratch) as temporary:
            work = Path(temporary)
            phase, started = "compile_seconds", time.monotonic()
            def compile_one(item):
                index, entry = item
                command = compile_command(entry, work / f"{index}.o", True, "msvc-approx", True)
                result = execute(command, entry["directory"])
                return result.stdout + result.stderr
            for output in budget.map("compile", compile_one, list(enumerate(gcc)), args.jobs,
                                     lambda index, item: unit_name(root, item[1], index)):
                print(output, end="")
            report[phase] = round(time.monotonic() - started, 3)
            phase, started = "tidy_seconds", time.monotonic()
            unjudged = tidy_unjudged(root, selections["clang"], timings, budget.remaining())
            if unjudged:
                report["unjudged"] = list(unjudged.values())
                budget.log("unjudged: " + ", ".join(u["unit"] for u in unjudged.values())
                           + f": recorded tidy time cannot fit the {max(0.0, budget.remaining()):.0f}s "
                           "of budget left; left to the required clang-tidy shards")
            ci_tidy(root, selections["clang"], work, args.jobs,
                    lambda function, items, jobs: budget.map(
                        "tidy", function, items, jobs,
                        lambda index, item: unit_name(root, item[1], item[0])),
                    skip=frozenset(unjudged))
            report[phase] = round(time.monotonic() - started, 3)
        if unjudged:
            names = ", ".join(u["unit"] for u in unjudged.values())
            report["status"] = CI_UNJUDGED_RESULT
            report["reason"] = (f"unjudged: {names}: the recorded tidy time cannot fit the time budget "
                                "left after the scans and compiles; the required clang-tidy shards judge it")
            print(f"fast checks: {CI_UNJUDGED_RESULT}: {names}", file=sys.stderr)
            return CI_UNJUDGED_EXIT_STATUS
        if header_plan and (header_plan.stop_reason or len({e["file"] for e in gcc}) < len(union)):
            report["status"] = "partial"
            report["reason"] = ("Only the selected files were compiled and linted. "
                                "The full required builds cover the remaining candidates.")
        else:
            report["status"] = "passed" if union else "No native work selected."
        return 0
    except BudgetExceeded as error:
        report["status"] = CI_BUDGET_RESULT
        report["reason"] = str(error)
        report["unfinished"] = budget.unfinished()
        print(f"fast checks: {CI_BUDGET_RESULT}: {error}", file=sys.stderr)
        return CI_BUDGET_EXIT_STATUS
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        print(f"fast checks: {error}", file=sys.stderr)
        return 2 if isinstance(error, StaleCompileDatabase) else 1
    finally:
        report[phase] = round(time.monotonic() - started, 3)
        report["progress"] = budget.snapshot()
        if header_plan:
            report["header_coverage"] = header_plan.coverage(report)
        if namespace_before is None:
            os.environ.pop("CCACHE_NAMESPACE", None)
        else:
            os.environ["CCACHE_NAMESPACE"] = namespace_before
        try:
            publish_ci_summary(args.summary_file, report)
            publish_ci_evidence(args.evidence_file, report)
        except (ValueError, OSError, TypeError) as error:
            print(f"fast checks: evidence/summary publication failed: {error}", file=sys.stderr)
            # Preserve the historical override of both return values and pending
            # exceptions without a return in finally (which warns on Python 3.14).
            raise _CiPublicationError from error


def positive_finite_seconds(text: str) -> float:
    """Parse a duration option; `nan`, `inf` and non-positive values never expire."""
    try:
        value = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a number: {text!r}") from None
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError(f"must be a finite number greater than zero: {text!r}")
    return value


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("compile", "tidy", "route", "ci"))
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--clang-build-dir", type=Path)
    parser.add_argument("--full-selection", action="store_true")
    parser.add_argument("--summary-file", type=Path)
    parser.add_argument("--scan-file", type=Path,
                        help="ci only: pass dependency scans to the ratchet, writing their digest to --output")
    parser.add_argument("--evidence-file", type=Path,
                        help="atomically publish the CI selection and replay result as JSON")
    parser.add_argument("--time-budget-seconds", type=positive_finite_seconds, default=CI_TIME_BUDGET_SECONDS,
                        help="ci only: stop with the named budget_exceeded result after this many seconds")
    parser.add_argument("--job-started-epoch", type=positive_finite_seconds,
                        help="ci only: Unix time the CI job started; the budget then also stops "
                             f"{CI_JOB_RESERVE_SECONDS}s before the {CI_JOB_TIMEOUT_SECONDS}s job timeout")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--base-ref", default=os.environ.get("LUMINUMBRA_BASE_REF") or "origin/devel",
                        help="override LUMINUMBRA_BASE_REF (unset or empty defaults to origin/devel)")
    parser.add_argument("--worktree", action=argparse.BooleanOptionalAction, default=True)
    parser.add_argument("--include-untracked", action=argparse.BooleanOptionalAction, default=True)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--ccache", action="store_true")
    parser.add_argument("--config-file", type=Path, default=Path(".clang-tidy"))
    parser.add_argument("--also-ci-gate", action="store_true")
    parser.add_argument("--warning-profile", choices=("none", "msvc-approx"), default="none")
    baselines = parser.add_mutually_exclusive_group()
    baselines.add_argument("--warning-baseline", type=Path)
    baselines.add_argument("--write-warning-baseline", type=Path)
    parser.add_argument("--conversion-clean-prefix", type=Path, action="append", default=[])
    args = parser.parse_args(argv)
    start = time.monotonic()
    try:
        root = checked_resolve(args.root)
        if args.command in {"route", "ci"} and (
                args.warning_baseline or args.write_warning_baseline or args.conversion_clean_prefix):
            parser.error("CI routing and checks do not accept warning calibration")
        if args.command == "route":
            return ci_route(args, root)
        if args.command == "ci":
            return ci_checks(args, root)
        if args.build_dir is None:
            parser.error("--build-dir is required for compile/tidy")
        if args.jobs < 1:
            raise SelectionError("--jobs must be positive")
        if ((args.warning_baseline or args.write_warning_baseline or args.conversion_clean_prefix)
                and args.warning_profile == "none"):
            raise SelectionError("warning calibration requires --warning-profile msvc-approx")
        if args.command != "compile" and args.warning_profile != "none":
            raise SelectionError("warning profiles apply to compile checks only")
        args.clean_prefixes = clean_prefixes(root, args.conversion_clean_prefix)
        args.baseline_records = (read_warning_baseline(checked_resolve(root / args.warning_baseline))
                                 if args.warning_baseline else [])
        if args.write_warning_baseline:
            args.write_warning_baseline = warning_baseline_destination(root, root / args.write_warning_baseline)
        changed = changed_paths(root, args.base_ref, args.worktree, args.include_untracked)
        build_dir = checked_resolve(root / args.build_dir)
        entries = read_database(root, build_dir)
        selected, report = select(root, entries, changed, args.jobs, build_dir)
        scan_done = time.monotonic()
        # Hash resolved, ordered per-variant arguments, not a global policy name.
        command_data = [{"file": str(e["file"]), "directory": str(e["directory"]),
                         "arguments": check_arguments(e, args.warning_profile)} for e in selected]
        fingerprint_data = {"commands": command_data, "baseline": args.baseline_records,
                            "conversion_clean_prefixes": [str(p) for p in args.clean_prefixes],
                            "calibration": "capture" if args.write_warning_baseline else
                                           "replay" if args.warning_baseline else "none"}
        report.update({"selected": [str(e["file"].relative_to(root)) for e in selected],
                       "scope": "configured first-party database; other configurations require separate checks",
                       "command_variants": len(selected), "warning_source": "compile_commands.json",
                       "warning_profile": args.warning_profile,
                       "command_fingerprint": hashlib.sha256(json.dumps(fingerprint_data, sort_keys=True).encode()).hexdigest(),
                       "selection_seconds": round(scan_done - start, 3)})
        print(json.dumps(report, sort_keys=True), flush=True)
        if selected:
            diagnostics = run_checks(args, root, selected, build_dir)
        else:
            diagnostics = []
            print("No native work selected.")
        if args.write_warning_baseline:
            publish_warning_baseline(root, args.write_warning_baseline, diagnostics)
        print(f"{args.command} seconds: {time.monotonic() - scan_done:.3f}")
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        print(f"changed translation units: {error}", file=sys.stderr)
        return 2 if isinstance(error, StaleCompileDatabase) else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
