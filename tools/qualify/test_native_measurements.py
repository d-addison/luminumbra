"""Synthetic evidence fixtures. No GPU, Windows host or audio hardware required."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_measurements as m

SHA = "a" * 40
HOST = dict(system="Linux", host="unit", release="example", architecture="x86_64")


class Measurements(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def save(self, name, value):
        (self.root / name).write_bytes(m.canonical_bytes(value))

    def output(self, name, value):
        (self.root / name).write_text(value, encoding="utf-8")

    def prepare(self, kind):
        self.kind = kind
        self.binaries = {}
        self.save("performance-build.json", {
            "schema": "luminumbra.performance_build.v1", "source_sha": SHA,
            "compiler": {"id": "unit", "version": "1"}, "system": {"name": HOST["system"]}})
        for label, (binary, required) in m.TESTS[kind].items():
            self.binaries[binary] = "b" * 64
            suites = {}
            for case in required:
                suite, name = case.split(".")
                suites.setdefault(suite, []).append(
                    dict(name=name, status="RUN", result="COMPLETED"))
            self.save(label + ".json", dict(
                tests=len(required), failures=0, errors=0,
                testsuites=[dict(name=k, testsuite=v) for k, v in suites.items()]))
            self.output(label + ".log", "".join(f"[       OK ] {name}\n" for name in required))
            self.output(label + ".err", "")
        self.args = (self.root, kind, SHA, HOST, self.binaries, m.observe(kind))

    def publish(self):
        return m.manifest.publish_measurement(*self.args)

    def check(self, revision=SHA):
        return m.manifest.verify_measurement(self.root, self.kind, revision, m.observe(self.kind))

    def sign(self, record):
        form = m.read(self.root / "approval.json")
        form["reviewer"]["id"] = "fixture"
        form.update(decision="approve", checked=record["checklist"])
        self.save("approval.json", form)
        return form

    def tour(self, mode, device, quiet=False):
        rows = [dict(event="open", device=device, sample_rate=48000, mode=mode, hidden=True,
                     packaged=True, git_sha=SHA[:12])]
        rows += [dict(event="stop", name=name, callbacks=10, non_silent=0 if quiet else 4,
                      distance_m=distance, elapsed_ms=6000) for name, distance in m.TOUR.items()]
        self.output(mode + ".log", "".join("listening " + m.canonical_bytes(row).decode()
                                           for row in rows))

    def playback(self):
        self.prepare("listening")
        self.binaries.update(client="c" * 64, **m.audio_inputs("Linux"))
        self.tour("speakers", "Output A")
        self.tour("headphones", "Output B")

    def test_two_devices_and_owner_binding(self):
        self.playback()
        record = self.publish()
        self.assertEqual(len(record["checklist"]), 20)
        with self.assertRaises(ValueError):
            self.check()
        signed = self.sign(record)
        self.assertEqual(self.check(), record)
        with self.assertRaises(ValueError):
            self.check("d" * 40)
        for fields in (dict(decision="reject"), dict(checked=signed["checked"][:-1]),
                       dict(bundle_sha256="0" * 64), dict(reviewer={"role": "owner", "id": ""})):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                self.save("approval.json", {**signed, **fields})
                self.check()
        self.save("approval.json", signed)
        self.output("regression.err", "extra byte")
        with self.assertRaisesRegex(ValueError, "measurement-mismatch"):
            self.check()

    def test_duplicate_silent_or_missing_output(self):
        self.playback()
        self.tour("headphones", " output a ")
        with self.assertRaisesRegex(ValueError, "distinct"):
            self.publish()
        self.tour("headphones", "Output B", quiet=True)
        with self.assertRaisesRegex(ValueError, "invalid playback"):
            self.publish()
        self.output("headphones.log", "")
        with self.assertRaisesRegex(ValueError, "incomplete"):
            self.publish()
        self.tour("headphones", "Output B")
        (self.root / "regression.json").unlink()
        with self.assertRaisesRegex(ValueError, "missing"):
            self.publish()

    def test_skips_unknown_files_and_wrong_build(self):
        self.playback()
        self.output("unexpected", "x")
        with self.assertRaisesRegex(ValueError, "unexpected"):
            self.publish()
        (self.root / "unexpected").unlink()
        build = m.read(self.root / "performance-build.json")
        self.save("performance-build.json", {**build, "source_sha": "d" * 40})
        with self.assertRaisesRegex(ValueError, "wrong build"):
            self.publish()
        self.save("performance-build.json", build)
        result = m.read(self.root / "regression.json")
        result["testsuites"][0]["testsuite"][0]["result"] = "SKIPPED"
        self.save("regression.json", result)
        with self.assertRaisesRegex(ValueError, "did not pass"):
            self.publish()

    def image(self, name, frame, side, error=0, prefix=""):
        w, h, _, _ = m.extents(name, frame)
        plane = bytes([error, 1]) + bytes(w * h - 2)
        (self.root / f"{prefix}{name}-{frame}-{side}.pgm").write_bytes(
            f"P5\n{w} {h}\n255\n".encode() + plane)

    def matrix(self):
        self.prepare("temporal")
        rows = [(self.root / "reset.log").read_text(), "motion_gpu Hardware\n"]
        for name in m.RESETS:
            for i in range(7):
                w, h, ow, oh = m.extents(name, i)
                rows.append(f"motion_hidden {name} {i} {w} {h} {ow} {oh} {24 * ow * oh} 5\n")
                for side in ("reference", "resolved"):
                    self.image(name, i, side)
        self.output("reset.log", "".join(rows))

    def test_one_frame_allowed_two_refused_each_case(self):
        self.matrix()
        for case in m.RESETS:
            with self.subTest(case=case):
                self.image(case, 3, "resolved", 1)
                self.assertTrue(m.reset_matrix(self.root)["cases"][case][3]["over"])
                self.image(case, 4, "resolved", 1)
                with self.assertRaisesRegex(ValueError, "multiple artifact"):
                    m.reset_matrix(self.root)
                self.image(case, 4, "resolved")

    def test_missing_case_visible_window_software_and_storage(self):
        self.matrix()
        output = (self.root / "reset.log").read_text()
        for case in m.RESETS:
            with self.subTest(case=case), self.assertRaises(ValueError):
                self.output("reset.log", output.replace("motion_hidden " + case, "visible"))
                m.reset_matrix(self.root)
        for old, new in (("Hardware", "llvmpipe"), ("23040", "999999"), ("teleport", "resize")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.output("reset.log", output.replace(old, new))
                m.reset_matrix(self.root)

    def test_temporal_owner_required_and_replay_all_planes(self):
        self.matrix()
        self.output("inventory.log", "")
        self.output("inventory.err", "Ran 7 tests in 1s\nOK\n")
        descriptor = m.read(m.ROOT / "docs/schemas/motion-vectors.v1.schema.json")["const"]
        self.save("inputs.json", descriptor)
        for name in m.read(m.ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"]:
            for i in range(7):
                for side in ("reference", "before", "after"):
                    error = 16 if name == "occluder" and side == "before" else 0
                    self.image(name, i, side, error, prefix="cpu-")
        record = self.publish()
        with self.assertRaisesRegex(ValueError, "incomplete-checklist"):
            self.check()
        self.sign(record)
        self.assertEqual(self.check(), record)
        (self.root / "approval.json").unlink()
        with self.assertRaisesRegex(ValueError, "unreadable-file"):
            self.check()
        self.save("inputs.json", {**descriptor, "units": "uv"})
        with self.assertRaisesRegex(ValueError, "wrong inputs"):
            self.check()
        self.save("inputs.json", descriptor)
        self.image("gait", 1, "after", 100, prefix="cpu-")
        with self.assertRaisesRegex(ValueError, "ghosting limit"):
            self.check()

    def test_probe_enforces_observer_and_control(self):
        for system in ("Linux", "Windows"):
            if system == "Windows":
                (self.root / "observer.txt").write_bytes(m.debugger_commands())
                self.output("acoustics.err", "")
            setup = "audio_frames 2880000\ninit_bytes 16\n"
            if system == "Windows":
                setup += "probe_window 1 1 0\n"
            steady = "probe_window 2 0 0\n" * (6000 if system == "Windows" else 1)
            control = "probe_window 3 1 1\n"
            log = setup + steady + control
            self.output("acoustics.log", log)
            self.assertEqual(m.acoustics(self.root, system)[0]["init_bytes"], 16)
            for old, new in (("3 1 1", "3 0 1"), ("3 1 1", "3 1 0"), ("2 0 0", "2 1 0"),
                             ("2 0 0", "2 0 1"), ("init_bytes", "absent"), ("2880000", "480")):
                with self.subTest(system=system, change=new), self.assertRaises(ValueError):
                    self.output("acoustics.log", log.replace(old, new, 1))
                    m.acoustics(self.root, system)

    def test_race_run_requires_instrumented_binary_and_clean_diagnostics(self):
        self.prepare("tsan")
        with self.assertRaisesRegex(ValueError, "instrumentation"):
            self.publish()
        with (self.root / "wake.log").open("a") as log:
            log.write("thread_sanitizer active\n")
        record = self.publish()
        self.assertEqual(self.check(), record)
        self.output("wake.err", "WARNING: ThreadSanitizer: data race")
        with self.assertRaisesRegex(ValueError, "instrumentation"):
            self.check()

    def test_dispatch_load_and_tail(self):
        self.prepare("dispatch")
        for phase, count, idle in (("busy", 1, 5), ("idle", 0, 95)):
            self.output(phase + ".steps.tsv", "step\t123\t456\tdispatch_probe\t0\t2\t102\t50\n")
            self.save(phase + "-load.json", dict(workers=count, first=[0, 0], last=[100, idle]))
            with (self.root / (phase + ".log")).open("a") as log:
                for i in range(4096):
                    log.write(f"dispatch_ns {i} 20000000 0 1 1\n")
        self.assertEqual(self.publish()["result"]["idle"]["condition"]["over_20ms"], 4096)
        self.save("idle-load.json", dict(workers=0, first=[0, 0], last=[100, 5]))
        with self.assertRaisesRegex(ValueError, "measured"):
            self.check()

    def test_inspection_checks_every_bundle_and_boundary(self):
        self.prepare("inspection")
        samples = []
        for i in range(1, 31):
            path = self.root / f"frame-{i}"
            path.mkdir()
            artifacts = {}
            for name in ("logs.json", "metrics.json", "modules.json"):
                self.save(path / name, {"tick": i})
                artifacts[name] = dict(bytes=(path / name).stat().st_size,
                                       sha256=m.file_sha256(path / name))
            self.save(path / "manifest.json", dict(
                schema="luminumbra.local.capture.v1", revision=SHA, private_world=True,
                config={}, camera={}, logs="logs.json", renderdoc="not_requested",
                artifacts=artifacts))
        for mode in range(3):
            samples.extend(f"inspection_ns {mode} {i} 50 3 {i:016x}\n" for i in range(1, 31))
        with (self.root / "inspection.log").open("a") as log:
            log.writelines(samples)
        self.assertGreater(self.publish()["result"]["recording"]["bytes"], 0)
        self.save("frame-1/modules.json", {"tick": 2})
        with self.assertRaisesRegex(ValueError, "bad artifact"):
            self.check()
        self.save("frame-1/modules.json", {"tick": 1})
        path = self.root / "inspection.log"
        self.output(path, path.read_text().replace(samples[-1], "inspection_ns 2 30 50 3 abc\n"))
        with self.assertRaisesRegex(ValueError, "simulation mismatch"):
            self.check()

    def test_paired_runs_require_matching_work_and_complete_markers(self):
        self.prepare("plants")
        before = "d" * 40
        self.binaries.update(A="b" * 64, B="c" * 64)
        self.save("pairs.json", dict(before=before, load={"quiet": True}, order=list("ABBA" * 3)))
        trace = dict(role="host", ticks=m.TICKS, avatars=1, most_avatars=1,
                     hashes=[[tick, str(tick)] for tick in range(10, m.TICKS + 1, 10)])
        for label in "AB":
            sha = before if label == "A" else SHA
            self.save(f"version-{label}.log", dict(git_sha=sha[:12], authority_rules_revision=1))
            self.output(f"version-{label}.err", "")
            for i in range(m.PAIRS):
                prefix = f"{i}-{label}"
                stamp = dict(binary=dict(sha256=self.binaries[label]), scenario=dict(name=m.SCENARIO))
                process = dict(name="host", returncode=0, timed_out=False, artifact=trace)
                self.save(prefix + ".json", dict(processes=[process], stamp=stamp))
                self.save(prefix + ".artifact.json", trace)
                self.output(prefix + ".log", "")
                self.output(prefix + ".steps.tsv", "".join(
                    f"step\t1\t2\tserver_tick\t{t}\t{t * 100}\t{t * 100 + 90}\t50\n"
                    for t in range(1, m.TICKS + 1)))
        self.assertEqual(self.publish()["result"]["comparison"]["change_pct"], 0)
        path = self.root / "0-B.steps.tsv"
        original = path.read_bytes()
        path.write_bytes(original[:-1])
        with self.assertRaisesRegex(ValueError, "damaged step"):
            self.check()
        path.write_bytes(original)
        data = m.read(self.root / "0-B.json")
        data["processes"][0]["artifact"]["hashes"][-1][-1] = "42"
        self.save("0-B.json", data)
        self.save("0-B.artifact.json", data["processes"][0]["artifact"])
        with self.assertRaisesRegex(ValueError, "session hashes"):
            self.check()


if __name__ == "__main__":
    unittest.main()
