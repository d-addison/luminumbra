"""Replayable single-host runs for native_evidence.py. All limits come from the tree."""
import argparse
import os
import platform
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools/perf"))

import native_manifest as manifest
from native_plan import (atomic_write_bytes, canonical_bytes, expect_int, expect_mapping,
                         file_sha256, loads_strict)
from native_process import ExecRequest, SubprocessExecutor
from profkit import compare, environment, stats, steps


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def read(path):
    return manifest.read_json_file(path)[0]


def write(path, value):
    atomic_write_bytes(path, canonical_bytes(value), exclusive=True)


def lines(path, prefix=""):
    require(path.stat().st_size <= 16 << 20, f"oversized {path.name}")
    return [line[len(prefix):] for line in path.read_text(encoding="utf-8").splitlines()
            if line.startswith(prefix)]


def cases(suite, names):
    return tuple(f"{suite}.{name}" for name in names.split())


# Each entry is an executable and the complete set of required test results.
# The same names produce the filter and are checked against the saved output.
TESTS = {
    "temporal": {
        "reset": ("glass_motion_test", cases("GlassMotion", """
            HiddenResetSequences GlassOverMovingObject StableWeightAndRejectionAtOpaqueDepthEdges""")),
        # Production reset detection, and each served draw class through its own motion path.
        "storage": ("pass_context_test",
                    cases("PassContext", "ShippingTemporalResolveBuildsHistoryJittersAndResets")
                    + cases("HistoryStorageGl", """
            PipelineReusesTargetsAndStaysFlatAcrossResolvedFrames
            PaletteWritesStopAtCapAndTransientAllocationsRemainObservable
            DepthHistoryTargetsKeepFullFloatPrecision
            IncompleteResizeLeavesTheOriginalMotionAttachmentLive""")
                    + cases("MotionHistoryGl", """
            RigidUsesLastRenderedModelAtHalfScaleAndRejectsReusedEntity
            SkinnedPreviousBonesSurviveReorderedDrawsAndFrozenReplay""")
                    + cases("WaterMotionGl", """
            ScrollingWaterFixtureMatchesCpuReferenceAndGhostingThreshold
            GerstnerWaveDisplacementAndCameraMotionMatchCpuReference""")
                    + cases("FoliageMotionGl", """
            SwayVectorsMatchCpuReferenceWithinSixteenthPixelAndFailWhenDisabled
            FoliageFixtureGhostingPassesAndBreachesWhenSwayDisabled""")),
        "particles": ("particle_motion_test", cases("ParticleMotionGl", """
            ParticleBurstVectorsAndTrailMatchReferenceOnBothPipelines
            StationaryParticleIsExactZeroAcrossHaltonJitterWrap""")),
        "contract": ("motion_history_test",
                     cases("MotionVectors", """SchemaRequiresTheCompleteWrapperDescriptor
                         ReconstructionWrapperConsumesSchemaAndRejectsInvalidHistory""")
                     + cases("RenderHistory", "EveryDrawClassNamesItsMotionPath")
                     + cases("MotionFixtures", "RepeatedGenerationMatchesCommittedReference")
                     + cases("GhostingMetrics", """ReferenceResolveMeetsEveryFixtureLimit
                         UnclampedShadowAndLateMotionBreachCommittedLimits"""))},
    "listening": {
        "regression": ("audio_loudness_spectral_regression_test",
                       cases("AudioLoudnessSpectralRegression", """
            MatchesCommittedReferenceForAllSixScenarios RenderIsBitDeterministicWithFixedSeed
            PhysicalOrderingAcrossEnvironmentsAndThunderDistances NegativeControlDetectsReverbWetShift
            NegativeControlDetectsBusGainShift NegativeControlDetectsFilterCutoffShift
            ReferenceWriterRefusesUnreviewedOverwrite ReferenceWriterAllowsReviewedOverwrite"""))},
    "inspection": {
        "inspection": ("local_capture_test",
                       cases("InspectionAuthority", "OffOpenAndRecordingMatchAtEachSimulationBoundary")
                       + cases("CaptureBundle", """PublicDefaultExcludesPrivateContextAndUnknownAdapter
                           ExplicitPrivateContextIsCopiedAndUnloadedWithModule
                           InvalidPrivateCameraCannotPublishABundle
                           MissingSdkIsUnavailableAndProducesNoGpuArtifact
                           ExactTotalLimitIncludesManifestAndDetectsSameSizeCorruption
                           RenderDocBracketsOneFrameAndHashesOnlyANewArtifact""")
                       + cases("GpuInspectionMetrics", """PendingInvalidAndStaleNeverContributeToTotal
                           RefusesAmbiguousOrUnrelatedBoard"""))},
    "acoustics": {
        "acoustics": ("acoustic_spatializer_test",
                      cases("AcousticSpatializerHead", "FiltersLoad")
                      + cases("AcousticSpatializer", "AudioThreadNeitherAllocatesNorLocks"))},
    "tsan": {
        "wake": ("job_wake_tsan", cases("JobSystemWakeTest", """
            ConcurrentDispatchersWakeEveryIdleRound OversizedBatchWakesPoolOnceAndSkipsBusyWorkers
            ShutdownDrainsConcurrentAdmissionsAndRestarts"""))},
    "dispatch": {
        phase: ("job_dispatch_probe", cases("JobDispatchTiming", "SleepingWorker")
                + cases("StepMarkerClock",
                        "CombinesKernelAndUserTicksBeforeConvertingToNanoseconds"))
        for phase in ("idle", "busy")},
    "plants": {},
}
RESETS = ("teleport", "camera_cut", "resize", "render_scale_change", "window_mode_change",
          "world_change")
TOUR = {"open": 0, "forest": 0, "wind": 0, "rain": 0, "thunder_far": 2400,
        "thunder_middle": 800, "thunder_near": 100, "cave": 0, "indoor": 0, "occlusion": 0}
MODES = ("speakers", "headphones")
HRTF_FILE = "steam-audio/sadie_ii_d1_48k.sofa"
TIMEOUTS = {"reset": 120, "contract": 120, "storage": 600, "particles": 300, "inventory": 120, "regression": 300,
            "inspection": 600, "idle": 120, "busy": 120, "wake": 300, "acoustics": 900,
            "speakers": 240, "headphones": 240, "version-A": 15, "version-B": 15}


def gtest(root, label, required):
    data = read(root / f"{label}.json")
    actual = []
    for suite in data["testsuites"]:
        for row in suite["testsuite"]:
            require(row["status"] == "RUN" and row["result"] == "COMPLETED"
                    and not row.get("failures") and not row.get("skipped"), f"{label} did not pass")
            actual.append(f"{suite['name']}.{row['name']}")
    require(sorted(actual) == sorted(required) and expect_int(data["tests"]) == len(required)
            and expect_int(data["failures"]) == expect_int(data["errors"]) == 0,
            f"incomplete {label} run")
    output = lines(root / f"{label}.log")
    for name in required:
        require(sum(line.startswith(f"[       OK ] {name} ") or line == f"[       OK ] {name}"
                    for line in output) == 1, f"missing or repeated result for {name}")


def listening(root, revision):
    devices = {}
    checked = []
    for mode in MODES:
        rows = [loads_strict(line) for line in lines(root / f"{mode}.log", "listening ")]
        require(len(rows) == len(TOUR) + 1, f"incomplete {mode} tour")
        opened = rows[0]
        keys = "event device sample_rate mode hidden packaged git_sha".split()
        expect_mapping(opened, mode, keys, keys)
        name = opened["device"]
        require(opened["event"] == "open" and opened["hidden"] is True
                and opened["packaged"] is True and opened["mode"] == mode
                and opened["git_sha"] == revision[:12] and isinstance(name, str)
                and name.strip().casefold() not in ("", "null", "unknown", "default output"),
                f"invalid {mode} device")
        expect_int(opened["sample_rate"], minimum=1)
        for row, (stop, distance) in zip(rows[1:], TOUR.items()):
            keys = "event name callbacks non_silent thunder_started distance_m elapsed_ms".split()
            expect_mapping(row, stop, keys, keys)
            require(row["event"] == "stop" and row["name"] == stop
                    and expect_int(row["elapsed_ms"], minimum=6000) <= 240000
                    and type(row["distance_m"]) in (int, float) and row["distance_m"] == distance
                    and row["thunder_started"] is bool(distance)
                    and expect_int(row["callbacks"], minimum=2)
                    >= expect_int(row["non_silent"], minimum=1), f"invalid playback at {stop}")
            checked.append(f"{mode} / {name} / {stop}")
        devices[mode] = rows
    require(len({rows[0]["device"].strip().casefold() for rows in devices.values()}) == 2,
            "two distinct devices required")
    return devices, checked


def plane(path, w, h):
    header = f"P5\n{w} {h}\n255\n".encode()
    require(path.stat().st_size == len(header) + w * h, f"bad size {path.name}")
    data = path.read_bytes()
    require(data.startswith(header), f"invalid image {path.name}")
    return data[len(header):]


def fnv1a64(data):
    value = 14695981039346656037
    for byte in data:
        value = (value ^ byte) * 1099511628211 & (1 << 64) - 1
    return f"{value:016x}"


def reference_planes(root):
    """Hashes of every reference plane as generated by the contract run, from the program."""
    rows = [line.split() for line in lines(root / "contract.log", "motion_plane ")]
    names = list(read(ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"])
    names.append("world_change")
    require(len(rows) == 7 * len(names), "incomplete reference planes")
    planes = {}
    for name, frame, w, h, digest in rows:
        key = name, int(frame)
        require(key not in planes and re.fullmatch("[0-9a-f]{16}", digest),
                "repeated reference plane")
        planes[key] = (int(w), int(h), digest)
    require({case for case, _ in planes} == set(names)
            and all((case, i) in planes for case in names for i in range(7)),
            "missing reference plane")
    return planes


def bind_reference(planes, case, frame, w, h, data):
    """The submitted reference must be exactly the plane the fixture generates."""
    expected = planes[case, frame]
    require(expected[:2] == (w, h) and fnv1a64(data) == expected[2],
            f"{case}/{frame}: reference is not the fixture plane")


def ghosting(before, after, width, previous):
    # Same temporal difference and independent scanline runs as MeasureGhosting.
    errors = [b - a for a, b in zip(before, after)]
    vertical = [0] * width
    trail = horizontal = 0
    for i, error in enumerate(errors):
        col = i % width
        active = abs(error - (previous[i] if previous else 0)) > 8
        horizontal = (horizontal if col else 0) + 1 if active else 0
        vertical[col] = vertical[col] + 1 if active else 0
        trail = max(trail, horizontal, vertical[col])
    return errors, max(map(abs, errors)), trail


def extents(case, frame):
    if frame >= 3 and case == "resize":
        return 48, 28, 48, 28
    if frame >= 3 and case == "render_scale_change":
        return 30, 18, 40, 24
    return 40, 24, 40, 24


def fixture_sequences(root, limits, planes):
    result = {}
    for case, bound in limits.items():
        peaks = {}
        for side in ("before", "after"):
            previous = None
            maximum = longest = 0
            for i in range(7):
                w, h, _, _ = extents(case, i)
                truth, frame = (plane(root / f"cpu-{case}-{i}-{s}.pgm", w, h)
                                for s in ("reference", side))
                bind_reference(planes, case, i, w, h, truth)
                if i == 3 and case not in ("quads", "run_cycle", "gait", "occluder", "foliage",
                                            "water", "particles", "glass"):
                    previous = None
                previous, peak, trail = ghosting(truth, frame, w, previous)
                maximum = max(maximum, peak)
                longest = max(longest, trail)
            peaks[side] = {"max_error": maximum, "trail_px": longest}
        require(maximum <= bound["max_error"] and longest <= bound["trail_px"],
                f"{case} ghosting limit")
        result[case] = peaks
    require(result["occluder"]["before"]["trail_px"] > limits["occluder"]["trail_px"],
            "missing unclamped control")
    return result


def reset_matrix(root, planes):
    limits = read(ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"]
    gpu = lines(root / "reset.log", "motion_gpu ")
    require(len(gpu) == 1 and gpu[0].strip().casefold() not in ("", "unknown", "null")
            and not re.search("llvmpipe|softpipe|swiftshader|software|warp|d3d12", gpu[0], re.I),
            "native GPU required")
    records = lines(root / "reset.log", "motion_hidden ")
    require(len(records) == 7 * len(RESETS), "incomplete hidden reset matrix")
    frames = iter(records)
    result = {}
    for case in RESETS:
        # World swap has the same strict zero-error contract as a camera cut.
        bound = limits["camera_cut" if case == "world_change" else case]
        previous = None
        rows = []
        for i in range(7):
            name, *numbers = next(frames).split()
            index, w, h, ow, oh, storage, ns = map(int, numbers)
            require(name == case and index == i and (w, h, ow, oh) == extents(case, i) and ns >= 0,
                    f"wrong reset frame {case}/{i}")
            require(24 * ow * oh <= storage <= 4 * w * h + 24 * ow * oh, "history storage")
            before, after = (plane(root / f"{case}-{i}-{side}.pgm", w, h)
                             for side in ("reference", "resolved"))
            require(len(set(before)) > 1, "blank reference")
            bind_reference(planes, case, i, w, h, before)
            previous, peak, trail = ghosting(before, after, w, None if i == 3 else previous)
            rows.append({"max_error": peak, "trail_px": trail, "bytes": storage,
                         "resolve_readback_ns": ns,
                         "over": peak > bound["max_error"] or trail > bound["trail_px"]})
        require(sum(row["over"] for row in rows) <= 1, f"{case}: multiple artifact frames")
        result[case] = rows
    return {"renderer": gpu[0], "hidden": True, "cases": result}


def temporal(root):
    inventory = lines(root / "inventory.err")
    require(inventory and inventory[-1] == "OK"
            and any(s.startswith("Ran 7 tests in ") for s in inventory), "missing inventory")
    descriptor = read(root / "inputs.json")
    schema = read(ROOT / "docs/schemas/motion-vectors.v1.schema.json")
    require(canonical_bytes(descriptor) == canonical_bytes(schema["const"]), "wrong inputs")
    limits = read(ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"]
    planes = reference_planes(root)
    report = reset_matrix(root, planes)
    report["fixtures"] = fixture_sequences(root, limits, planes)
    return report, list(RESETS) + [f"before / after / {case}" for case in limits]


def timings(values):
    data = sorted(values)
    require(data and data[0] >= 0, "empty or negative timing")
    middle = stats.median(data)
    return {"count": len(data), "median_ns": int(middle) if middle == int(middle) else middle,
            "p99_ns": data[(99 * len(data) - 1) // 100], "max_ns": data[-1]}


def inspection(root, revision):
    rows = lines(root / "inspection.log", "inspection_ns ")
    require(len(rows) == 90, "incomplete inspection run")
    result, hashes = {}, {}
    for mode, name in enumerate(("closed", "open", "recording")):
        ticks, overhead, storage = [], [], 0
        for tick in range(1, 31):
            m, i, sim, tools, digest = rows[mode * 30 + tick - 1].split()
            require(int(m) == mode and int(i) == tick and re.fullmatch("[0-9a-f]{16}", digest)
                    and hashes.setdefault(tick, digest) == digest, "simulation mismatch")
            ticks.append(int(sim))
            overhead.append(int(tools))
            if mode == 2:
                path = root / f"frame-{tick}"
                doc = read(path / "manifest.json")
                # The producer stamps the running program's own build revision (twelve characters).
                require(doc["schema"] == "luminumbra.local.capture.v1"
                        and doc["revision"] == revision[:12] and doc["private_world"] is True
                        and doc["logs"] == "logs.json" and doc["renderdoc"] == "not_requested"
                        and doc["config"] and isinstance(doc["config"], dict)
                        and doc["camera"] and isinstance(doc["camera"], dict)
                        and set(doc["artifacts"]) == {"logs.json", "modules.json", "metrics.json"},
                        "wrong capture")
                size = (path / "manifest.json").stat().st_size
                for child, item in doc["artifacts"].items():
                    read(path / child)
                    require(file_sha256(path / child) == item["sha256"]
                            and (path / child).stat().st_size == item["bytes"], "bad artifact")
                    size += item["bytes"]
                # Each frame is bound to its own simulation boundary, so frames cannot be
                # exchanged, repeated or copied from another run.
                require(read(path / "modules.json") == {"game": str(tick)},
                        f"frame {tick} was not captured at its boundary")
                require(isinstance(read(path / "logs.json"), list)
                        and isinstance(read(path / "metrics.json"), list)
                        and read(path / "metrics.json"), f"frame {tick} lacks logs or metrics")
                require(size <= 256 << 20, "bundle over budget")
                storage += size
        result[name] = {"simulation": timings(ticks), "tools": timings(overhead), "bytes": storage}
    return result, []


def debugger_commands():
    # x64 Windows ABI. t0 identifies the rendering thread, t1 the phase,
    # t2 and t3 are counts. The marker is exported even in a stripped build.
    commands = ["r @$t0=0", "r @$t1=0"]

    def observe_call(symbol, action):
        escaped = action.replace("\\", r"\\").replace('"', r'\"')
        commands.append(f'bp {symbol} "{escaped}; gc"')

    observe_call("acoustic_spatializer_test!AudioProbeWindow",
                 '.if (@ecx) {r @$t0=@$tid; r @$t1=@ecx; r @$t2=0; r @$t3=0} '
                 r'.else {.printf "probe_window %u %u %u\n", @$t1, @$t2, @$t3; r @$t0=0}')
    for name, register in (("AllocateHeap", "r8"), ("ReAllocateHeap", "r9")):
        observe_call("ntdll!Rtl" + name,
                     '.if (@$tid == @$t0) {r @$t2=@$t2+1; '
                     r'.if (@$t1 == 1) {.printf "init_bytes %I64u\n", @' + register + '}}')
    observe_call("ntdll!RtlFreeHeap", ".if (@$tid == @$t0) {.if (@$t1 == 2) {r @$t2=@$t2+1}}")
    for name in ("EnterCriticalSection", "TryEnterCriticalSection",
                 "AcquireSRWLockExclusive", "AcquireSRWLockShared",
                 "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared"):
        observe_call("ntdll!Rtl" + name, ".if (@$tid == @$t0) {r @$t3=@$t3+1}")
    return ("\n".join(commands + ["g"]) + "\n").encode("ascii")


def windows_probe(root, command):
    sdk = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)"))
    cdb = shutil.which("cdb.exe") or sdk / "Windows Kits/10/Debuggers/x64/cdb.exe"
    require(Path(cdb).is_file(), "x64 Windows SDK Debugging Tools (cdb.exe) required")
    script = root / "observer.txt"
    atomic_write_bytes(script, debugger_commands(), exclusive=True)
    return [cdb, "-G", "-cf", script, *command]


def audio_inputs(system):
    require(system in ("Linux", "Windows"), "unsupported acoustics platform")
    platform_id = system.lower() + "-x64"
    record = read(ROOT / "vendor/audio-dependencies.json")
    release, = (item for item in record["libraries"] if item["obtained"] == "release")
    filters, = record["data"]
    library = "bin/phonon.dll" if system == "Windows" else "lib/libphonon.so"
    hrtf = HRTF_FILE.rpartition("/")[2]
    return {Path(library).name: release["platforms"][platform_id][library]["sha256"],
            HRTF_FILE: filters["platforms"]["any"]["hrtf/" + hrtf]["sha256"]}


def acoustics(root, system):
    output = root / "acoustics.log"
    require(lines(output, "audio_frames ") == ["2880000"], "incomplete offline render")
    # The filters came from the staged file whose hash is recorded, not from the SDK's own copy.
    loaded = [path.replace("\\", "/") for path in lines(output, "acoustics_hrtf ")]
    require(len(loaded) == 1 and loaded[0].endswith("/" + HRTF_FILE), "wrong head filter file")
    sizes = [int(n) for line in lines(output, "init_bytes ") for n in line.split()]
    require(0 < len(sizes) <= 262144 and min(sizes) >= 0 and sum(sizes) > 0, "missing init calls")
    windows = [list(map(int, line.split())) for line in lines(output, "probe_window ")]
    if system == "Windows":
        require((root / "observer.txt").read_bytes() == debugger_commands(), "wrong observer")
        require(not any(re.search(r"syntax error|unresolved breakpoint|couldn't resolve", s, re.I)
                        for path in (output, root / "acoustics.err") for s in lines(path)),
                "incomplete Windows observer")
        require(len(windows) == 6002 and windows[0][:2] == [1, len(sizes)]
                and len(windows[0]) == 3, "incomplete Windows trace")
        windows = windows[1:]
    else:
        require(system == "Linux" and len(windows) == 2, "missing libc probe")
    require(all(row == [2, 0, 0] for row in windows[:-1]), "allocation or lock on audio thread")
    phase, allocations, locks = windows[-1]
    require(phase == 3 and allocations > 0 and locks > 0, "probe missed deliberate calls")
    return {"frames": 2880000, "init_count": len(sizes), "init_bytes": sum(sizes),
            "steady": {"heap_calls": 0, "locks": 0},
            "control": {"heap_calls": allocations, "locks": locks}}, []


def system_times():
    if os.name != "nt":
        return environment._cpu_times()
    import ctypes
    idle, kernel, user = (ctypes.c_uint64() for _ in range(3))
    require(ctypes.windll.kernel32.GetSystemTimes(
        ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)), "GetSystemTimes failed")
    return kernel.value + user.value, idle.value


def spin(started, done):
    started.release()
    deadline = time.monotonic() + 150
    while not done.is_set() and time.monotonic() < deadline:
        for _ in range(10000):
            pass


def under_load(root, phase, run):
    import multiprocessing as mp
    count = (os.cpu_count() or 1) if phase == "busy" else 0
    done, started = mp.Event(), mp.Semaphore(0)
    workers = []
    try:
        for _ in range(count):
            child = mp.Process(target=spin, args=(started, done))
            child.start()
            workers.append(child)
        for _ in workers:
            require(started.acquire(timeout=10), "load failed to start")
        first = system_times()
        run()
        last = system_times()
        require(all(p.is_alive() for p in workers), "load stopped early")
        write(root / f"{phase}-load.json", {"first": first, "last": last, "workers": count})
    finally:
        done.set()
        for child in workers:
            child.join()


def dispatch(root):
    result = {}
    for phase in ("idle", "busy"):
        data = read(root / f"{phase}-load.json")
        expect_mapping(data, phase, ("first", "last", "workers"), ("first", "last", "workers"))
        require(len(data["first"]) == len(data["last"]) == 2, "invalid CPU load sample")
        count = expect_int(data["workers"], minimum=0)
        require((count == 0) == (phase == "idle"), "wrong worker load")
        total, idle = (expect_int(b) - expect_int(a) for a, b in zip(data["first"], data["last"]))
        require(total > 0 and 0 <= idle <= total, "missing CPU load")
        busy = 100 * (total - idle) / total
        require((busy < environment.LoadMeter.QUIET_BUSY_PCT) == (phase == "idle"),
                f"{phase} measured {busy:.1f}% busy, repeat under the requested load")
        rows = [list(map(int, line.split())) for line in lines(root / f"{phase}.log", "dispatch_ns ")]
        require(len(rows) == 4096 and all(len(row) == 5 and row[0] == n and min(row) >= 0
                                         for n, row in enumerate(rows)), "dispatch samples")
        markers, refused = steps.read_marker_file_checked(root / f"{phase}.steps.tsv")
        require(not refused and len(markers) == 1 and markers[0].label == "dispatch_probe"
                and markers[0].pid > 0 and markers[0].tid > 0 and markers[0].wall_ns > 0,
                "missing producer marker")
        summary = {"machine_busy_pct": busy, "workers": count, "producer": vars(markers[0])}
        for label, pos in (("condition", 1), ("dispatch", 3)):
            wall = [row[pos] for row in rows]
            cpu = [row[pos + 1] for row in rows]
            # A coarse thread clock may report zero for single samples, but a workload that ran
            # 4096 times must have used some processor time.
            require(sum(cpu) > 0, f"{phase} {label} measured no processor time")
            summary[label] = {"wall": timings(wall), "over_20ms": sum(n >= 20_000_000 for n in wall),
                              "cpu": timings(cpu), "zero_cpu_samples": cpu.count(0)}
        result[phase] = summary
    return result, []


SCENARIO = "session-host-planted"
PAIRS = compare.MIN_PAIRS
TICKS = 900


def collect_pairs(root, executables, before, revision):
    from profkit import record

    require(re.fullmatch("[a-f0-9]{40}", before) and before not in ("0" * 40, revision),
            "need baseline revision")
    for label, sha in (("A", before), ("B", revision)):
        execute(root, f"version-{label}", [executables[label], "--version-json"])
        require(read(root / f"version-{label}.log")["git_sha"] == sha[:12], "wrong server build")
    meter = environment.LoadMeter()

    def run_one(label, index):
        prefix = f"{index}-{label}"
        binary = executables[label]
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            doc = record.record(SCENARIO, out_dir=work, binaries={"server": binary}, source=ROOT,
                                overrides={"ticks": str(TICKS)}, perf_path=None, keep_raw=False,
                                build_type=None, compiler=None, profile=False, timeout_s=240)
            process = doc["processes"][0]
            require(process["returncode"] == 0 and not process["timed_out"], "failed host")
            for suffix in ("artifact.json", "steps.tsv", "log"):
                shutil.copyfile(work / f"host.{suffix}", root / f"{prefix}.{suffix}")
            write(root / f"{prefix}.json", doc)
            return doc

    runs = compare.run_pairs(PAIRS, run_one, "host")
    write(root / "pairs.json", {"before": before, "order": runs["order"], "load": meter.finish()})


def plants(root, binaries, revision):
    pairs = read(root / "pairs.json")
    require(re.fullmatch("[a-f0-9]{40}", pairs["before"]) and pairs["before"] != revision
            and pairs["before"] != "0" * 40 and binaries["A"] != binaries["B"], "same build")
    require(pairs["order"] == list("ABBA" * (PAIRS // 2)), "wrong pairing")
    versions = [read(root / f"version-{label}.log") for label in "AB"]
    require([v["git_sha"] for v in versions] == [pairs["before"][:12], revision[:12]]
            and versions[0]["authority_rules_revision"] == versions[1]["authority_rules_revision"],
            "incomparable server versions")
    values = {"A": [], "B": []}
    hashes = plant_hash = None
    for i in range(PAIRS):
        for label in values:
            prefix = f"{i}-{label}"
            trace = read(root / f"{prefix}.artifact.json")
            doc = read(root / f"{prefix}.json")
            process, = doc["processes"]
            require(process["name"] == "host" and process["returncode"] == 0
                    and process["timed_out"] is False and process["artifact"] == trace
                    and doc["stamp"]["binary"]["sha256"] == binaries[label]
                    and doc["stamp"]["scenario"]["name"] == SCENARIO, "invalid host run")
            require(trace["role"] == "host" and trace["ticks"] == TICKS
                    and [pair[0] for pair in trace["hashes"]] == list(range(10, TICKS + 1, 10))
                    and trace["avatars"] == trace["most_avatars"] == 1
                    and all(0 < expect_int(tick) <= TICKS and re.fullmatch("[0-9]+", digest)
                            for tick, digest in trace["hashes"]),
                    "missing work or hashes")
            # The plant hash is empty when the world holds no plants, so equal non-empty hashes
            # show that both builds ran the same plant population through the same ticks.
            require(isinstance(trace.get("plant_hash"), str) and trace["plant_hash"],
                    "no plant work in the run")
            if hashes is None:
                hashes, plant_hash = trace["hashes"], trace["plant_hash"]
            require(trace["hashes"] == hashes, "session hashes changed")
            require(trace["plant_hash"] == plant_hash, "plant hashes changed")
            markers, refused = steps.read_marker_file_checked(root / f"{prefix}.steps.tsv")
            # Exactly one series of markers: other threads, labels or numbering would let a
            # different series stand in for the host ticks.
            require(not refused and len(markers) == TICKS
                    and len({(s.pid, s.tid, s.label) for s in markers}) == 1,
                    "damaged step series")
            host = steps.main_steps(markers)
            require(all(s.cpu_ns and s.pid and s.tid and s.label == "server_tick" for s in host)
                    and [s.index for s in host] == list(range(1, TICKS + 1)),
                    "damaged step series")
            values[label].append(sum(s.cpu_ns for s in host) / TICKS)
    summary = compare.summarise(values["A"], values["B"])
    return {"scenario": SCENARIO, "before": pairs["before"], "plant_hash": plant_hash,
            "host_step_ns": values,
            "load": pairs["load"], "comparison": summary}, []


LINKS = "executable-links.json"


def built_programs(kind):
    """The first-party programs of a measurement: each is stamped when it is linked."""
    names = {name for name, _ in TESTS[kind].values()}
    if kind == "plants":
        names.add("B")
    return names


def link_stamp(path):
    return Path(str(path) + ".performance-link.json")


def check_links(links, kind, binaries, revision):
    """Every first-party program was linked from this revision and is the hashed file."""
    require(isinstance(links, dict) and set(links) == built_programs(kind), "missing link stamps")
    for name, doc in links.items():
        require(isinstance(doc, dict) and doc.get("schema") == "luminumbra.performance_link.v1"
                and doc.get("sha256") == binaries.get(name), f"{name} is not the linked program")
        require(doc.get("source_sha") == revision,
                f"{name} was linked at another revision; rebuild it")


def artifacts(kind, system):
    names = {"performance-build.json", LINKS}
    labels = set(TESTS[kind])
    names.update(f"{label}.json" for label in labels)
    if kind == "temporal":
        labels.add("inventory")
        names.add("inputs.json")
        fixtures = read(ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"]
        for prefix, cases_, sides in (("cpu-", fixtures, ("reference", "before", "after")),
                                     ("", RESETS, ("reference", "resolved"))):
            names.update(f"{prefix}{case}-{i}-{side}.pgm"
                         for case in cases_ for i in range(7) for side in sides)
    elif kind == "listening":
        labels.update(MODES)
    elif kind == "acoustics" and system == "Windows":
        names.add("observer.txt")
    elif kind == "inspection":
        names.update(f"frame-{i}/{child}.json" for i in range(1, 31)
                     for child in ("logs", "metrics", "modules", "manifest"))
    elif kind == "dispatch":
        names.update(f"{label}-load.json" for label in labels)
        names.update(f"{label}.steps.tsv" for label in labels)
    elif kind == "plants":
        labels.update(("version-A", "version-B"))
        names.add("pairs.json")
        names.update(f"{i}-{label}.{suffix}" for i in range(PAIRS) for label in "AB"
                     for suffix in ("artifact.json", "json", "log", "steps.tsv"))
    names.update(f"{label}.{suffix}" for label in labels for suffix in ("log", "err"))
    return names


def observe(kind):
    def replay(root, revision, machine, binaries, files):
        require(set(files) == artifacts(kind, machine["system"]), "missing or unexpected artifact")
        build = read(root / "performance-build.json")
        require(build["schema"] == "luminumbra.performance_build.v1"
                and build["source_sha"] == revision and build["system"]["name"] == machine["system"]
                and build["compiler"]["id"] and build["compiler"]["version"],
                "wrong build or platform")
        jobs = TESTS[kind]
        required = {name for name, _ in jobs.values()}
        required.update({"listening": {"client"}, "plants": {"A", "B"}}.get(kind, ()))
        if kind in ("listening", "acoustics"):
            for path, digest in audio_inputs(machine["system"]).items():
                required.add(path)
                require(binaries.get(path) == digest, f"wrong release file {path}")
        require(set(binaries) == required, "wrong build inputs")
        check_links(read(root / LINKS), kind, binaries, revision)
        for label, (_, tests) in jobs.items():
            gtest(root, label, tests)
        if kind == "temporal":
            return temporal(root)
        if kind == "listening":
            return listening(root, revision)
        if kind == "inspection":
            return inspection(root, revision)
        if kind == "dispatch":
            return dispatch(root)
        if kind == "plants":
            return plants(root, binaries, revision)
        if kind == "acoustics":
            return acoustics(root, machine["system"])
        require(kind == "tsan" and machine["system"] == "Linux", "unsupported measurement")
        require("thread_sanitizer active" in lines(root / "wake.log")
                and not any("ThreadSanitizer:" in line for line in lines(root / "wake.err")),
                "missing or failed race instrumentation")
        return {"passed": list(jobs["wake"][1])}, []
    return replay


def execute(root, label, argv, env=None, cwd=ROOT):
    controls = ("LUMINUMBRA_LISTENING_TOUR", "LUMINUMBRA_MOTION_CAPTURE",
                "LUMINUMBRA_INSPECTION_BENCH", "LUMINUMBRA_DISPATCH_BENCH",
                "LUMINUMBRA_STEP_MARKERS", "LUMINUMBRA_JOB_THROTTLE", "LUMINUMBRA_ACOUSTICS_HRTF")
    environment_vars = {k: v for k, v in os.environ.items()
                        if not k.startswith("GTEST_") and k not in controls}
    environment_vars.update(env or {})
    print(label, *argv, flush=True)
    run = SubprocessExecutor()(ExecRequest(
        tuple(map(str, argv)), str(cwd), environment_vars, TIMEOUTS[label], root,
        root / f"{label}.log", root / f"{label}.err", "native"))
    require(run.exit_code == 0 and not run.timed_out and not run.stdout_truncated
            and not run.stderr_truncated, f"{label} failed, see {root}")


def collect(args, revision):
    kind, root = args.kind, args.out.resolve()
    bindir = args.bin.resolve()
    ext = ".exe" if os.name == "nt" else ""
    jobs = TESTS[kind]
    executables = {name: bindir / (name + ext) for name, _ in jobs.values()}
    if kind == "listening":
        require(args.package, "--package must name the installed package")
        package = args.package.resolve()
        executables["client"] = package / "bin" / ("luminumbra_client_app" + ext)
    if kind in ("acoustics", "listening"):
        audio_dir = executables["client"].parent if kind == "listening" else bindir
        for path in audio_inputs(platform.system()):
            executables[path] = audio_dir / path
    if kind == "plants":
        require(args.baseline and args.before, "supply --baseline SERVER --before SHA")
        executables.update(A=args.baseline.resolve(), B=bindir / ("luminumbra_server_app" + ext))
    hashes = {name: file_sha256(path) for name, path in executables.items()}
    machine = {"host": platform.node(), "system": platform.system(),
               "release": platform.release(), "architecture": platform.machine()}
    build = environment.find_build_record(bindir)
    require(build.get("commit") == revision, "reconfigure the build at the requested revision")
    root.mkdir(parents=True)
    shutil.copyfile(build["path"], root / "performance-build.json")
    links = {}
    for name in built_programs(kind):
        stamp = link_stamp(executables[name])
        require(stamp.is_file(), f"{name} has no link stamp; rebuild it at {revision[:12]}")
        links[name] = read(stamp)
    check_links(links, kind, hashes, revision)
    write(root / LINKS, links)
    extra = {"inspection": {"LUMINUMBRA_INSPECTION_BENCH": str(root)},
             "acoustics": {"LUMINUMBRA_ACOUSTICS_HRTF": str(executables.get(HRTF_FILE, ""))},
             "reset": {"LUMINUMBRA_MOTION_CAPTURE": str(root)},
             "contract": {"LUMINUMBRA_MOTION_CAPTURE": str(root)},
             "wake": {"TSAN_OPTIONS": "halt_on_error=1:exitcode=66"}}
    for label, (name, names) in jobs.items():
        command = [executables[name], "--gtest_filter=" + ":".join(names),
                   f"--gtest_output=json:{root / (label + '.json')}", "--gtest_color=no"]
        if kind == "dispatch":
            settings = {"LUMINUMBRA_DISPATCH_BENCH": "1",
                        "LUMINUMBRA_STEP_MARKERS": str(root / f"{label}.steps.tsv")}
            under_load(root, label, lambda: execute(root, label, command, settings))
        else:
            if kind == "acoustics" and os.name == "nt":
                command = windows_probe(root, command)
            execute(root, label, command, extra.get(label))
    if kind == "temporal":
        execute(root, "inventory", [sys.executable, "-I", "-B",
                                    ROOT / "test/rendering/test_draw_history_inventory.py"])
    if kind == "listening":
        for mode in MODES:
            print("Six seconds per stop from the start of playback:")
            for index, (stop, distance) in enumerate(TOUR.items()):
                print(f"  {index * 6:2}s  {stop}", f"{distance} m" if distance else "")
            input(f"Set the system default to {mode}, then press Enter to listen. ")
            with tempfile.TemporaryDirectory() as saves:
                execute(root, mode, [executables["client"], "--hidden-window", "--enable-audio",
                                     "--save-root", saves], {"LUMINUMBRA_LISTENING_TOUR": mode},
                        package)
    if kind == "plants":
        collect_pairs(root, executables, args.before, revision)
    require(hashes == {name: file_sha256(path) for name, path in executables.items()},
            "executable changed")
    require(environment.git_stamp()["commit"] == revision and not environment.git_stamp()["dirty"],
            "checkout changed")
    return manifest.publish_measurement(root, kind, revision, machine, hashes, observe(kind))


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("plan", "capture", "check"))
    parser.add_argument("kind", choices=TESTS)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--bin", type=Path)
    parser.add_argument("--package", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--before")
    parser.add_argument("--candidate")
    args = parser.parse_args(argv)
    if args.action == "plan":
        for label, (binary, names) in TESTS[args.kind].items():
            print(label, TIMEOUTS[label], binary, "--gtest_filter=" + ":".join(names))
        if args.kind == "temporal":
            print("hidden", *RESETS)
        if args.kind == "listening":
            print("each device", *TOUR)
        if args.kind == "plants":
            print(SCENARIO, PAIRS, "pairs", TICKS, "ticks")
        return 0
    try:
        require(args.out and args.candidate, "--out and --candidate are required")
        if args.action == "capture":
            stamp = environment.git_stamp()
            require(args.bin and stamp["commit"] == args.candidate and stamp["dirty"] is False,
                    "need --bin and a clean checkout at --candidate")
            record = collect(args, args.candidate)
            print("pending owner review" if record["checklist"] else "collected")
        else:
            record = manifest.verify_measurement(args.out, args.kind, args.candidate,
                                                 observe(args.kind))
            print("verified")
        print(args.out / "measurement.json")
        return 0
    except (OSError, ValueError, TypeError, KeyError, IndexError, EOFError, OverflowError) as exc:
        print(f"measurement refused: {exc}", file=sys.stderr)
        return 1
