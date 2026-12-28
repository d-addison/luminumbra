#!/usr/bin/env python3
"""Compare the whole client on Vulkan and OpenGL on this machine and write one matrix row.

    python3 -B tools/qualify/native_backend.py --client PATH --vendor 0x10DE --out NEW_DIR

Every scene runs with both backends in its own folders, OpenGL twice, so the row also says
how much two OpenGL runs differ from each other. The row describes this one adapter, driver
and host. It qualifies nothing by itself: the image limits are proposals until the owner
approves them, and rhi/diligent/VendorRuns.inc is edited by hand from real evidence.
"""
import argparse
import hashlib
import json
from operator import sub
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ElementTree

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(ROOT / "tools" / "perf"))

from native_images import ImageError, png_bytes, read_p6  # noqa: E402
import run_qualification  # noqa: E402

SCHEMA = "luminumbra.native_backend.v1"
ROW = "row.json"
SEED = 424242  # main_client.cpp gives it to every automated world.
BLOCK = 16
# In 8-bit steps. A block is BLOCK pixels square, so an object that one backend leaves out
# shows there even when the whole image hardly changes.
PROPOSED_LIMITS = {"mean": 1.5, "worst_block": 24.0}
# Not window.rml, the empty frame that the others share. hud.rml has no player here: noon-hud does.
SCREENS = ("main_menu", "settings", "world_creation", "world_selection", "hud", "pause")
NOON = ("--timelapse-tod", "0", "--timelapse-daystep", "0")
LOSS = "The Vulkan device is lost: LUMIN_RHI_LOSE_AFTER asked for it"
RESIZE_TESTS = ("RhiVulkanWindow.FollowsTheSizeOfTheWindow", "RhiVulkanWindow.WaitsWhileMinimized",
                "RhiVulkanRegistry.TargetsDrawLikeOpenGlBeforeAndAfterAResize")
RECOVERY_TESTS = ("RhiVulkanClientWindow.LosesTheDeviceOnRequest",)
TRANSLATED = ("dozen", "moltenvk")


class Scene:
    def __init__(self, name, extra=(), preset=None, scale=1.0, legacy=False, screens=(),
                 interface=False):
        self.name, self.extra, self.preset, self.scale = name, tuple(extra), preset, scale
        self.legacy, self.screens, self.interface = legacy, screens, interface


SCENES = (
    Scene("first-light"),
    Scene("noon", NOON),
    Scene("noon-hud", NOON, interface=True),
    Scene("night", ("--timelapse-moon", "--timelapse-daystep", "0")),
    Scene("rain", ("--timelapse-falling", "rain", *NOON)),
    Scene("snow", ("--timelapse-snow", "--timelapse-falling", "snow", *NOON)),
    Scene("noon-low", NOON, preset="low"),
    Scene("noon-ultra", NOON, preset="ultra"),
    Scene("noon-large", NOON, scale=1.5),
    Scene("noon-legacy", NOON, legacy=True),
    Scene("screens", screens=SCREENS),
)


# --- Images -----------------------------------------------------------------------------

def rows(image):
    width, height, pixels = image
    stride = width * 3
    return [pixels[y * stride:(y + 1) * stride] for y in range(height)]


def mean_difference(left, right):
    total = sum(sum(map(abs, map(sub, a, b))) for a, b in zip(left, right))
    return total / max(1, sum(len(a) for a in left))


def flipped_sideways(row):
    result = bytearray(len(row))
    for channel in range(3):
        result[channel::3] = row[channel::3][::-1]
    return bytes(result)


def better_when_moved(left, right, direct):
    """Name a flip or a small shift that explains most of the difference, if one does."""
    if direct < 0.2:
        return None
    moved = {
        "upside down": (left[::4], right[::-1][::4]),
        "mirrored": (left[::4], [flipped_sideways(r) for r in right[::4]]),
        "one row down": (left[1::4], right[0:-1:4]),
        "one row up": (left[0:-1:4], right[1::4]),
        "one column right": ([r[3:] for r in left[::4]], [r[:-3] for r in right[::4]]),
        "one column left": ([r[:-3] for r in left[::4]], [r[3:] for r in right[::4]]),
    }
    best = min(moved, key=lambda name: mean_difference(*moved[name]))
    return best if mean_difference(*moved[best]) < direct / 2 else None


def compare(left_image, right_image):
    """Differences in 8-bit steps between two images of read_p6."""
    if left_image[:2] != right_image[:2]:
        raise ValueError(f"image sizes differ: {left_image[:2]} and {right_image[:2]}")
    width, height, _ = left_image
    left, right = rows(left_image), rows(right_image)
    total, largest, worst = 0, 0, (0.0, 0, 0)
    for top in range(0, height, BLOCK):
        band = [list(map(abs, map(sub, a, b)))
                for a, b in zip(left[top:top + BLOCK], right[top:top + BLOCK])]
        largest = max(largest, max(map(max, band)))
        for x in range(0, width, BLOCK):
            parts = [r[x * 3:(x + BLOCK) * 3] for r in band]
            amount = sum(map(sum, parts))
            total += amount
            worst = max(worst, (amount / sum(map(len, parts)), x, top))
    mean = total / (width * height * 3)
    return {"mean": round(mean, 4), "largest": largest, "worst_block": round(worst[0], 3),
            "worst_block_at": [worst[1], worst[2]],
            "better_when": better_when_moved(left, right, mean)}


def blank(image):
    return max(image[2]) - min(image[2]) < 16


def write_views(directory, name, vulkan, opengl):
    directory.mkdir(parents=True, exist_ok=True)
    width, height, _ = vulkan
    louder = bytes(min(255, 8 * abs(a - b)) for a, b in zip(vulkan[2], opengl[2]))
    for kind, pixels in (("vulkan", vulkan[2]), ("opengl", opengl[2]), ("difference_x8", louder)):
        (directory / f"{name}-{kind}.png").write_bytes(png_bytes(width, height, pixels))


# --- What the client said ---------------------------------------------------------------

REPORT = {"adapter": "adapter", "vendor": "vendor", "kind": "kind", "API": "api",
          "driver": "driver", "driver version": "driver_version", "feature bits": "feature_bits",
          "local memory": "local_memory", "validation layer": "validation_layer",
          "hardware status": "recorded_status", "peak memory": "peak_memory",
          "memory budget": "memory_budget"}


def read_report(log):
    """The lines of capability_report and memory_report."""
    found = {}
    for label, key in REPORT.items():
        match = re.search(rf"(?:^|\s){re.escape(label)}: (.+)$", log, re.MULTILINE)
        if match:
            found[key] = match[1].strip()
    found["refused"] = re.findall(r"^refused (.+)$", log, re.MULTILINE)
    vendor = re.search(r"\((0x[0-9A-Fa-f]+)\)", found.get("vendor", ""))
    found["vendor_id"] = int(vendor[1], 16) if vendor else None
    return found


def opengl_renderer(log):
    match = re.search(r"GL_RENDERER='([^']*)' GL_VERSION='([^']*)' software=(\w+)", log)
    return {"renderer": match[1], "version": match[2],
            "software": match[3] in ("1", "true")} if match else None


def evidence_class(report):
    """Only 'hardware' may ever stand for a vendor."""
    if report.get("kind") == "software":
        return "software driver"
    names = f"{report.get('driver', '')} {report.get('adapter', '')}".lower()
    if any(word in names for word in TRANSLATED):
        return "translated driver"
    return "hardware" if report.get("kind") in ("discrete", "integrated") else "unknown"


def log_problems(log, backend, far, validated=True):
    problems = []
    if f"Graphics backend requested={backend} effective={backend}" not in log:
        problems.append(f"the client did not run on {backend}")
    if far and not re.search(rf"Far world: requested={far} effective={far}\b", log):
        problems.append(f"distant land was not {far}")
    if backend == "vulkan":
        messages = re.findall(r"\[Vulkan\] (.+)", log)
        if messages:
            problems.append(f"{len(messages)} Vulkan messages, first: {messages[0][:200]}")
        if validated and read_report(log).get("validation_layer") != "loaded":
            problems.append("the validation layer was not loaded")
        if "The Vulkan device is lost" in log:
            problems.append("the Vulkan device was lost")
    return problems


# --- Runs -------------------------------------------------------------------------------

def launch(argv, environment, log, timeout, cwd):
    """The exit code, or None when the time ran out."""
    with open(log, "wb") as stream:
        try:
            return subprocess.run(argv, env=environment, cwd=cwd, stdout=stream,
                                  stderr=subprocess.STDOUT, timeout=timeout, check=False).returncode
        except subprocess.TimeoutExpired:
            return None


class Session:
    def __init__(self, args):
        self.args = args
        self.out = args.out.resolve()
        self.failures = []
        self.report = {}
        self.opengl = None
        self.legacy = self.out / "legacy-systems.json"

    def fail(self, where, problem):
        self.failures.append(f"{where}: {problem}")

    def prepare(self):
        self.out.mkdir(parents=True)
        config = json.loads((ROOT / "data/common/systems.json").read_text(encoding="utf-8-sig"))
        ladder, = [block["far_world_ladder"] for block in (config, *config.values())
                   if isinstance(block, dict) and "far_world_ladder" in block]
        ladder["enabled"] = False
        self.legacy.write_text(json.dumps(config), encoding="utf-8")

    def environment(self, directory, backend, preset=None, extra=()):
        run_qualification.reset_settings(directory)
        if preset:
            run_qualification.seed_preset(directory, preset)
        environment = run_qualification.isolated_environment(directory)
        environment.update(LUMIN_RHI=backend, LUMIN_GL_DEBUG="1", **dict(extra))
        if backend == "vulkan":  # Prove the shaders that ship, not ones compiled in play.
            environment["LUMIN_VULKAN_MODULES"] = "require"
        return environment

    def common(self, directory, size):
        argv = [str(self.args.client), "--runtime-root", str(ROOT),
                "--save-root", str(directory / "save"),
                "--runtime-artifact-dir", str(directory / "artifacts"),
                "--no-audio", "--no-menu-backdrop", "--window-mode", "windowed",
                "--resolution", f"{size[0]}x{size[1]}"]
        if self.args.software:
            argv.append("--allow-software-renderer")
        return argv

    def size(self, scene):
        return tuple(int(edge * scene.scale) for edge in self.args.resolution)

    def world(self, directory):
        return ["--auto-create-world", "--auto-enter-world", "--world-preset", "default",
                "--timelapse-frames", "1", "--timelapse-settle", "60", "--timelapse-ticks", "1",
                "--timelapse-dir", str(directory / "frames"),
                # Moving water and sky must show the same moment in every run.
                "--timelapse-fixed-clock"]

    def start(self, directory, argv, environment):
        for name in ("save", "artifacts", "frames"):
            (directory / name).mkdir(exist_ok=True)
        code = launch(argv, environment, directory / "log.txt", self.args.timeout, str(ROOT))
        log = (directory / "log.txt").read_text(encoding="utf-8", errors="replace")
        return code, re.sub(r"\x1b\[[0-9;]*m", "", log)

    def capture(self, scene, name, backend):
        """The images of one scene by file name. Problems go to the list of failures."""
        where = f"{scene.name}/{name}"
        directory = self.out / scene.name / name
        directory.mkdir(parents=True)
        size = self.size(scene)
        argv = [*self.common(directory, size), "--hidden-window"]
        legacy = scene.legacy or self.args.software
        if legacy:
            argv += ["--systems-config", str(self.legacy)]
        if scene.screens:
            argv += ["--ui-screenshot", ",".join(scene.screens), "--ui-fixtures",
                     "--ui-screenshot-dir", str(directory / "frames")]
        else:
            argv += self.world(directory)
            if not scene.interface:
                argv.append("--no-ui")
        argv += scene.extra
        code, log = self.start(directory, argv,
                               self.environment(directory, backend, scene.preset))
        if code != 0:
            self.fail(where, "ran out of time" if code is None else f"exit code {code}")
        far = None if scene.screens else "legacy" if legacy else "ladder"
        for problem in log_problems(log, backend, far):
            self.fail(where, problem)
        self.learn(where, backend, log)
        images = {}
        for path in sorted((directory / "frames").glob("*.ppm")):
            try:
                image = read_p6(path)
            except ImageError as error:
                self.fail(where, error)
                continue
            images[path.stem] = image
            if image[:2] != size:
                self.fail(where, f"{path.name} is {image[0]}x{image[1]}, not {size[0]}x{size[1]}")
            if blank(image):
                self.fail(where, f"{path.name} is blank")
        wanted = {f"ui-{screen}" for screen in scene.screens}
        if wanted - set(images) or (not wanted and len(images) != 1):
            self.fail(where, f"wrong images: {sorted(images)}")
        return images

    def learn(self, where, backend, log):
        if backend == "gl":
            self.opengl = self.opengl or opengl_renderer(log)
            return
        report = read_report(log)
        for key in ("adapter", "vendor_id", "driver", "driver_version"):
            if self.report and report.get(key) != self.report.get(key):
                self.fail(where, f"{key} changed during the session")
        peak = max((self.report.get("peak_memory"), report.get("peak_memory")),
                   key=lambda text: int(text.split()[0]) if text else -1)
        self.report = self.report or report
        if peak:
            self.report["peak_memory"] = peak
            self.report.setdefault("memory_budget", report.get("memory_budget"))
        if self.args.vendor is not None and report.get("vendor_id") != self.args.vendor:
            self.fail(where, f"the adapter is {report.get('vendor')}, "
                             f"not vendor 0x{self.args.vendor:04X}")

    def scene(self, scene):
        vulkan = self.capture(scene, "vulkan", "vulkan")
        opengl = self.capture(scene, "opengl", "gl")
        again = self.capture(scene, "opengl-again", "gl")
        images = {}
        for name in sorted(set(vulkan) & set(opengl) & set(again)):
            try:
                noise = compare(opengl[name], again[name])
                difference = compare(vulkan[name], opengl[name])
            except ValueError as error:
                self.fail(f"{scene.name}/{name}", error)
                continue
            write_views(self.out / "views", f"{scene.name}-{name}", vulkan[name], opengl[name])
            for label, values in (("two OpenGL runs", noise), ("Vulkan and OpenGL", difference)):
                for key, limit in PROPOSED_LIMITS.items():
                    if values[key] > limit:
                        self.fail(f"{scene.name}/{name}", f"{label} differ too much: "
                                  f"{key} {values[key]} at {values['worst_block_at']}, "
                                  f"limit {limit}")
            if difference["better_when"]:
                self.fail(f"{scene.name}/{name}",
                          f"the Vulkan image fits better {difference['better_when']}")
            images[name] = {"vulkan_to_opengl": difference, "opengl_to_opengl": noise}
        return {"resolution": list(self.size(scene)), "quality": scene.preset or "shipped",
                "distant_land": None if scene.screens else
                "legacy" if scene.legacy or self.args.software else "ladder", "images": images}

    def failure_run(self, name, extra):
        directory = self.out / name
        directory.mkdir()
        argv = [*self.common(directory, self.args.resolution), "--hidden-window",
                *self.world(directory), "--no-ui", *NOON, "--systems-config", str(self.legacy)]
        code, log = self.start(directory, argv, self.environment(directory, "vulkan", extra=extra))
        return directory, code, log

    def lost_device(self):
        """A hidden client must stop with an error and never go on with another renderer."""
        _, code, log = self.failure_run("lost-device", {"LUMIN_RHI_LOSE_AFTER": "20"})
        good = code == 1 and LOSS in log and "Starting again" not in log
        if not good:
            self.fail("lost-device", f"exit code {code}, wanted 1 and the loss in the log")
        return good

    def no_driver(self):
        """Without a Vulkan driver the client says why and draws with OpenGL."""
        absent = str(self.out / "no-such-driver.json")
        directory, code, log = self.failure_run(
            "no-driver", {"VK_DRIVER_FILES": absent, "VK_ICD_FILENAMES": absent})
        good = (code == 0 and "Graphics backend requested=vulkan effective=gl" in log
                and re.search(r"Graphics backend vulkan failed: \S", log) is not None
                and len(list((directory / "frames").glob("*.ppm"))) == 1)
        if not good:
            self.fail("no-driver", f"exit code {code}, wanted 0, a reason and an OpenGL image")
        return good

    def restart(self):
        """Opens a visible window, loses the device and expects a second client on OpenGL."""
        directory = self.out / "restart"
        directory.mkdir()
        for name in ("save", "artifacts"):
            (directory / name).mkdir()
        argv = [*self.common(directory, self.args.resolution), "--auto-create-world",
                "--auto-enter-world", "--world-preset", "default"]
        # Windows gives the second client no output, but it writes this file from its folder.
        logs = [directory / "log.txt"]
        if os.name == "nt":
            logs.append(ROOT / "logs" / "luminumbra.log")
        environment = self.environment(directory, "vulkan", extra={"LUMIN_RHI_LOSE_AFTER": "2000"})
        with open(logs[0], "wb") as stream:
            client = subprocess.Popen(argv, env=environment, cwd=str(ROOT), stdout=stream,
                                      stderr=subprocess.STDOUT)
        deadline, good = time.monotonic() + self.args.timeout, False
        while not good and time.monotonic() < deadline:
            time.sleep(1)
            texts = [p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""
                     for p in logs]
            good = (LOSS in texts[0] and "Starting again with OpenGL" in texts[0]
                    and any("requested=gl effective=gl" in text for text in texts))
            if not good and os.name != "nt" and client.poll() is not None:
                break
        (directory / "second.log").write_text(texts[-1], encoding="utf-8")
        if client.poll() is None:  # On Linux the second client keeps the first one's process.
            client.terminate()
            client.wait(60)
        elif good:
            print("restart: close the second client window by hand")
        saved = any(path.is_file() for path in (directory / "save").rglob("*"))
        if not good or not saved:
            self.fail("restart", f"second client on OpenGL: {good}, world saved: {saved}")
        return good and saved

    def passes(self):
        """The single-pass comparisons, which also hold the resize and recovery tests."""
        report = self.out / "passes.xml"
        environment = run_qualification.sanitized_environment()
        # These tests read each program's source, which a cached program does not have.
        environment["LUMINUMBRA_SHADER_CACHE"] = "0"
        if self.args.vendor is not None and not self.args.software:
            environment["LUMINUMBRA_VULKAN_VENDOR"] = f"0x{self.args.vendor:04X}"
        code = launch([str(self.args.passes), f"--gtest_output=xml:{report}"], environment,
                      self.out / "passes.txt", self.args.timeout * 4, str(ROOT))
        if code != 0:
            self.fail("passes", f"exit code {code}")
        results = read_tests(report) if report.is_file() else {}
        for name in (*RESIZE_TESTS, *RECOVERY_TESTS):
            if results.get(name) != "passed":
                self.fail("passes", f"{name}: {results.get(name, 'not run')}")
        counts = {}
        for state in results.values():
            counts[state] = counts.get(state, 0) + 1
        if counts.get("skipped"):
            self.fail("passes", f"{counts['skipped']} tests were skipped")
        return {"counts": counts,
                "resize": {name: results.get(name, "not run") for name in RESIZE_TESTS},
                "recovery": {name: results.get(name, "not run") for name in RECOVERY_TESTS}}

    def run(self):
        self.prepare()
        chosen = [s for s in SCENES if not self.args.scenes or s.name in self.args.scenes]
        row = {"schema": SCHEMA, "result": "running", "failures": self.failures,
               "candidate": git("rev-parse", "HEAD"),
               "local_changes": bool(git("status", "--porcelain", "--untracked-files=no")),
               "client_sha256": sha256(self.args.client), "host": host(self.args.host),
               "world": {"preset": "default", "seed": SEED},
               "presentation": "hidden window, windowed mode",
               "limits": {"status": "proposed", **PROPOSED_LIMITS},
               "timing": "not measured; it belongs to v1.0.0", "scenes": {}}
        for scene in chosen:
            print(f"scene {scene.name}", flush=True)
            row["scenes"][scene.name] = self.scene(scene)
            self.publish(row)
        row["not_run"] = [s.name for s in SCENES if s not in chosen]
        row["fallback"] = {"lost_device_stops": self.lost_device(),
                           "no_driver_uses_opengl": self.no_driver(),
                           "restart_on_opengl": self.restart() if self.args.visible_restart
                           else "not run"}
        row["passes"] = self.passes() if self.args.passes else "not run"
        kind = evidence_class(self.report)
        if self.args.software != (kind == "software driver"):
            self.fail("adapter", f"this was a {kind} run, with --software {self.args.software}")
        elif not self.args.software and kind != "hardware":
            self.fail("adapter", f"{kind} says nothing about a graphics card")
        if not self.opengl or self.opengl["software"] != self.args.software:
            self.fail("adapter", f"OpenGL ran on {self.opengl}")
        row["evidence"] = kind
        row["result"] = "failed" if self.failures else "within the proposed limits"
        self.publish(row)
        return 1 if self.failures else 0

    def publish(self, row):
        row["vulkan"], row["opengl"] = self.report, self.opengl
        (self.out / ROW).write_text(json.dumps(row, indent=2) + "\n", encoding="utf-8")


def read_tests(report):
    results = {}
    for case in ElementTree.parse(report).getroot().iter("testcase"):
        if case.get("name", "").startswith("DISABLED_") and case.get("status") == "notrun":
            continue  # Another test starts this one in a process of its own.
        state = ("failed" if case.find("failure") is not None else
                 "skipped" if case.find("skipped") is not None or case.get("status") != "run"
                 else "passed")
        results[f"{case.get('classname')}.{case.get('name')}"] = state
    return results


def host(implementation):
    return {"implementation": implementation, "system": platform.system(),
            "release": platform.release(), "machine": platform.machine(),
            "session": os.environ.get("XDG_SESSION_TYPE"),
            "desktop": os.environ.get("XDG_CURRENT_DESKTOP")}


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def resolution(text):
    match = re.fullmatch(r"(\d+)x(\d+)", text)
    if not match:
        raise argparse.ArgumentTypeError("wants WIDTHxHEIGHT")
    return int(match[1]), int(match[2])


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, 
                        help="new directory outside the checkout")
    parser.add_argument("--vendor", type=lambda text: int(text, 16),
                        help="PCI vendor id that the Vulkan adapter must have, such as 0x10DE")
    parser.add_argument("--passes", type=Path, help="rhi_vulkan_pass_test, to run it as well")
    parser.add_argument("--host", choices=("native", "proton"), default="native")
    parser.add_argument("--resolution", type=resolution)
    parser.add_argument("--scenes", nargs="+", choices=[s.name for s in SCENES],
                        help="only these; the row lists the others as not run")
    parser.add_argument("--software", action="store_true",
                        help="rehearse on software drivers: small images and Legacy distant land")
    parser.add_argument("--visible-restart", action="store_true",
                        help="also open a visible window and check the restart after a lost device")
    parser.add_argument("--timeout", type=int, help="seconds for one client")
    args = parser.parse_args(argv)
    args.resolution = args.resolution or ((640, 360) if args.software else (1280, 720))
    args.timeout = args.timeout or (2400 if args.software else 900)
    out = args.out.resolve()
    problem = ("--out must be outside the checkout" if out == ROOT or ROOT in out.parents else
               "--out exists already" if out.exists() else
               "--vendor is needed for a run on a card" if args.vendor is None and not args.software
               else next((f"{p} is not a file" for p in (args.client, args.passes)
                          if p and not p.is_file()), None))
    if problem:
        print(f"native backend refused: {problem}", file=sys.stderr)
        return 2
    args.client = args.client.resolve()
    args.passes = args.passes and args.passes.resolve()
    session = Session(args)
    code = session.run()
    for failure in session.failures:
        print(f"FAILED {failure}")
    print(f"row: {session.out / ROW}")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
