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

    def link(self, **changes):
        """Stamps as the build writes them: each first-party program, its bytes and revision."""
        links = {name: {**dict(schema="luminumbra.performance_link.v1", target=name,
                               sha256=self.binaries[name], source_sha=SHA),
                        **changes.get(name, {})}
                 for name in m.built_programs(self.kind) if name in self.binaries}
        self.save(m.LINKS, links)
        return links

    def publish(self):
        if not (self.root / m.LINKS).exists():
            self.link()
        return m.manifest.publish_measurement(*self.args)

    def check(self, revision=SHA):
        return m.manifest.verify_measurement(self.root, self.kind, revision, m.observe(self.kind))

    def sign(self, record):
        form = m.read(self.root / "approval.json")
        form["reviewer"]["id"] = "fixture"
        form.update(decision="approve", checked=record["checklist"])
        self.save("approval.json", form)
        return form

    def tour(self, mode, device, quiet=False, rejected=False):
        rows = [dict(event="open", device=device, sample_rate=48000, mode=mode, hidden=True,
                     packaged=True, git_sha=SHA[:12])]
        rows += [dict(event="stop", name=name, callbacks=10, non_silent=0 if quiet else 4,
                      thunder_started=bool(distance) and not rejected, distance_m=distance, elapsed_ms=6000) for name, distance in m.TOUR.items()]
        self.output(mode + ".log", "".join("listening " + m.canonical_bytes(row).decode()
                                           for row in rows))
        self.output(mode + ".err", "")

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
        with self.assertRaisesRegex(ValueError, "integer-below-minimum|invalid playback"):
            self.publish()
        self.output("headphones.log", "")
        with self.assertRaisesRegex(ValueError, "incomplete"):
            self.publish()
        # Wind and rain keep the stop non-silent while every strike is declined: not evidence.
        self.tour("headphones", "Output B", rejected=True)
        with self.assertRaisesRegex(ValueError, "invalid playback at thunder_far"):
            self.publish()
        self.tour("headphones", "Output B")
        (self.root / "regression.json").unlink()
        with self.assertRaisesRegex(ValueError, "missing"):
            self.publish()

    def test_stale_substituted_or_unstamped_programs_are_refused(self):
        # A program not relinked after the checkout moved, a different file than the one hashed,
        # and a program with no stamp each have to fail; the current build must pass.
        self.prepare("tsan")
        name = next(iter(m.built_programs("tsan")))
        files = m.artifacts("tsan", "Linux")

        def replay():
            return m.observe("tsan")(self.root, SHA, HOST, self.binaries, files)

        m.check_links(self.link(), "tsan", self.binaries, SHA)
        for changes, message in (({name: dict(source_sha="d" * 40)}, "another revision"),
                                 ({name: dict(sha256="e" * 64)}, "is not the linked program"),
                                 ({name: dict(schema="old")}, "is not the linked program")):
            with self.subTest(changes=changes):
                self.link(**changes)
                with self.assertRaisesRegex(ValueError, message):
                    replay()
        self.save(m.LINKS, {})
        with self.assertRaisesRegex(ValueError, "missing link stamps"):
            replay()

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
        plane = bytes([error, 1 + frame]) + bytes(w * h - 2)
        (self.root / f"{prefix}{name}-{frame}-{side}.pgm").write_bytes(
            f"P5\n{w} {h}\n255\n".encode() + plane)

    def reference_rows(self):
        names = list(m.read(m.ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"])
        rows = []
        for name in names + ["world_change"]:
            for i in range(7):
                w, h, _, _ = m.extents(name, i)
                rows.append(f"motion_plane {name} {i} {w} {h} "
                            f"{m.fnv1a64(bytes([0, 1 + i]) + bytes(w * h - 2))}\n")
        return rows

    def matrix(self):
        self.prepare("temporal")
        self.planes = {(row.split()[1], int(row.split()[2])):
                       (int(row.split()[3]), int(row.split()[4]), row.split()[5])
                       for row in self.reference_rows()}
        rows = [(self.root / "reset.log").read_text(encoding="utf-8"), "motion_gpu Hardware\n"]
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
                self.assertTrue(m.reset_matrix(self.root, self.planes)["cases"][case][3]["over"])
                self.image(case, 4, "resolved", 1)
                with self.assertRaisesRegex(ValueError, "multiple artifact"):
                    m.reset_matrix(self.root, self.planes)
                self.image(case, 4, "resolved")

    def test_missing_case_visible_window_software_and_storage(self):
        self.matrix()
        output = (self.root / "reset.log").read_text(encoding="utf-8")
        for case in m.RESETS:
            with self.subTest(case=case), self.assertRaises(ValueError):
                self.output("reset.log", output.replace("motion_hidden " + case, "visible"))
                m.reset_matrix(self.root, self.planes)
        for old, new in (("Hardware", "llvmpipe"), ("23040", "999999"), ("teleport", "resize")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.output("reset.log", output.replace(old, new))
                m.reset_matrix(self.root, self.planes)

    def temporal_fixture(self):
        self.matrix()
        with (self.root / "contract.log").open("a", encoding="utf-8") as log:
            log.writelines(self.reference_rows())
        self.output("inventory.log", "")
        self.output("inventory.err", "Ran 7 tests in 1s\nOK\n")
        descriptor = m.read(m.ROOT / "docs/schemas/motion-vectors.v1.schema.json")["const"]
        self.save("inputs.json", descriptor)
        for name in m.read(m.ROOT / "test/rendering/fixtures/motion_reference.json")["fixtures"]:
            for i in range(7):
                for side in ("reference", "before", "after"):
                    error = 16 if name == "occluder" and side == "before" else 0
                    self.image(name, i, side, error, prefix="cpu-")
        return descriptor

    def test_temporal_owner_required_and_replay_all_planes(self):
        descriptor = self.temporal_fixture()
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

    def test_substituted_repeated_or_exchanged_reference_planes_are_refused(self):
        self.temporal_fixture()
        record = self.publish()
        self.sign(record)
        self.assertEqual(self.check(), record)
        files = {"cpu": self.root / "cpu-gait-{}-reference.pgm",
                 "gl": self.root / "teleport-{}-reference.pgm"}
        for kind, template in files.items():
            first, second = (Path(str(template).format(i)) for i in (1, 2))
            first_data, second_data = first.read_bytes(), second.read_bytes()
            for change in ("repeated", "exchanged", "substituted"):
                with self.subTest(kind=kind, change=change):
                    if change == "repeated":
                        second.write_bytes(first_data)
                    elif change == "exchanged":
                        first.write_bytes(second_data)
                        second.write_bytes(first_data)
                    else:
                        header = first_data[:first_data.index(b"255\n") + 4]
                        first.write_bytes(header + bytes([0, 99])
                                          + bytes(len(first_data) - len(header) - 2))
                    with self.assertRaisesRegex(ValueError, "not the fixture plane"):
                        self.check()
                    first.write_bytes(first_data)
                    second.write_bytes(second_data)
        rows = (self.root / "contract.log").read_text(encoding="utf-8").splitlines(keepends=True)
        for change, kept in (("missing", [r for r in rows if "motion_plane gait 3 " not in r]),
                             ("repeated", rows + [r for r in rows if "motion_plane gait 3 " in r]),
                             ("none", [r for r in rows if "motion_plane" not in r])):
            with self.subTest(log=change):
                self.output("contract.log", "".join(kept))
                with self.assertRaisesRegex(ValueError, "reference plane"):
                    self.check()
        self.output("contract.log", "".join(rows))
        self.assertEqual(self.check(), record)

    def test_probe_enforces_observer_and_control(self):
        for system in ("Linux", "Windows"):
            if system == "Windows":
                (self.root / "observer.txt").write_bytes(m.debugger_commands())
                self.output("acoustics.err", "")
            setup = f"audio_frames 2880000\ninit_bytes 16\nacoustics_hrtf /bin/{m.HRTF_FILE}\n"
            if system == "Windows":
                setup += "probe_window 1 1 0\n"
            steady = "probe_window 2 0 0\n" * (6000 if system == "Windows" else 1)
            control = "probe_window 3 1 1\n"
            log = setup + steady + control
            self.output("acoustics.log", log)
            self.assertEqual(m.acoustics(self.root, system)[0]["init_bytes"], 16)
            for old, new in ((f"/bin/{m.HRTF_FILE}", "/sdk/hrtf/sadie_ii_d1_48k.sofa"),
                             ("acoustics_hrtf", "absent"), ("3 1 1", "3 0 1"), ("3 1 1", "3 1 0"), ("2 0 0", "2 1 0"),
                             ("2 0 0", "2 0 1"), ("init_bytes", "absent"), ("2880000", "480")):
                with self.subTest(system=system, change=new), self.assertRaises(ValueError):
                    self.output("acoustics.log", log.replace(old, new, 1))
                    m.acoustics(self.root, system)

    def test_race_run_requires_instrumented_binary_and_clean_diagnostics(self):
        self.prepare("tsan")
        with self.assertRaisesRegex(ValueError, "instrumentation"):
            self.publish()
        with (self.root / "wake.log").open("a", encoding="utf-8") as log:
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
            with (self.root / (phase + ".log")).open("a", encoding="utf-8") as log:
                for i in range(4096):
                    log.write(f"dispatch_ns {i} 20000000 1 1 1\n")
        self.assertEqual(self.publish()["result"]["idle"]["condition"]["over_20ms"], 4096)
        # A run whose processor clock never advanced measured nothing about processor time.
        original = (self.root / "busy.log").read_text(encoding="utf-8")
        self.output("busy.log", original.replace(" 20000000 1 1 1", " 20000000 0 1 0"))
        with self.assertRaisesRegex(ValueError, "no processor time"):
            self.check()
        self.output("busy.log", original)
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
            for name, body in (("logs.json", [{"sequence": i}]), ("metrics.json", [{"id": "perf"}]),
                               ("modules.json", {"game": str(i)})):
                self.save(path / name, body)
                artifacts[name] = dict(bytes=(path / name).stat().st_size,
                                       sha256=m.file_sha256(path / name))
            self.save(path / "manifest.json", dict(
                schema="luminumbra.local.capture.v1", revision=SHA[:12], private_world=True,
                config={"width": 800}, camera={"position": [1, 2, 3]}, logs="logs.json", renderdoc="not_requested",
                artifacts=artifacts))
        for mode in range(3):
            samples.extend(f"inspection_ns {mode} {i} 50 3 {i:016x}\n" for i in range(1, 31))
        with (self.root / "inspection.log").open("a", encoding="utf-8") as log:
            log.writelines(samples)
        self.assertGreater(self.publish()["result"]["recording"]["bytes"], 0)
        self.save("frame-1/modules.json", {"game": "2"})
        with self.assertRaisesRegex(ValueError, "bad artifact"):
            self.check()
        self.save("frame-1/modules.json", {"game": "1"})
        # Two whole bundles exchanged keep every file hash valid but break the tick binding.
        first, second = self.root / "frame-1", self.root / "frame-2"
        swap = self.root / "swap"
        first.rename(swap)
        second.rename(first)
        swap.rename(second)
        with self.assertRaisesRegex(ValueError, "not captured at its boundary"):
            self.check()
        second.rename(swap)
        first.rename(second)
        swap.rename(first)
        # A bundle stamped by another build is not the requested revision's.
        doc = m.read(first / "manifest.json")
        self.save("frame-1/manifest.json", {**doc, "revision": "unknown"})
        with self.assertRaisesRegex(ValueError, "wrong capture"):
            self.check()
        self.save("frame-1/manifest.json", doc)
        self.save("frame-1/manifest.json", {**doc, "camera": {}})
        with self.assertRaisesRegex(ValueError, "wrong capture"):
            self.check()
        self.save("frame-1/manifest.json", doc)
        path = self.root / "inspection.log"
        self.output(path, path.read_text(encoding="utf-8").replace(samples[-1], "inspection_ns 2 30 50 3 abc\n"))
        with self.assertRaisesRegex(ValueError, "simulation mismatch"):
            self.check()

    def test_paired_runs_require_matching_work_and_complete_markers(self):
        self.prepare("plants")
        before = "d" * 40
        self.binaries.update(A="b" * 64, B="c" * 64)
        self.save("pairs.json", dict(before=before, load={"quiet": True}, order=list("ABBA" * 3)))
        trace = dict(role="host", ticks=m.TICKS, avatars=1, most_avatars=1, plant_hash="77",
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
        text = original.decode()
        # Markers that are complete in number but are not the one host series.
        for old, new in (("\t2\tserver_tick\t5\t", "\t3\tserver_tick\t5\t"),
                         ("\tserver_tick\t5\t", "\tsession_apply_tick\t5\t"),
                         ("\tserver_tick\t1\t", "\tserver_tick\t0\t")):
            with self.subTest(change=new):
                path.write_text(text.replace(old, new, 1), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "damaged step"):
                    self.check()
        path.write_text(text + text.splitlines()[0].replace("\t1\t", "\t9\t", 1) + "\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "damaged step"):
            self.check()
        path.write_bytes(original)
        # Runs without plants, or with different plants, are not the same work.
        for value in ("", "78", None):
            with self.subTest(plant_hash=value):
                data = m.read(self.root / "0-B.json")
                if value is None:
                    del data["processes"][0]["artifact"]["plant_hash"]
                else:
                    data["processes"][0]["artifact"]["plant_hash"] = value
                self.save("0-B.json", data)
                self.save("0-B.artifact.json", data["processes"][0]["artifact"])
                with self.assertRaisesRegex(ValueError, "plant"):
                    self.check()
        data = m.read(self.root / "0-B.json")
        data["processes"][0]["artifact"]["plant_hash"] = "77"
        self.save("0-B.json", data)
        self.save("0-B.artifact.json", data["processes"][0]["artifact"])
        data = m.read(self.root / "0-B.json")
        data["processes"][0]["artifact"]["hashes"][-1][-1] = "42"
        self.save("0-B.json", data)
        self.save("0-B.artifact.json", data["processes"][0]["artifact"])
        with self.assertRaisesRegex(ValueError, "session hashes"):
            self.check()

    def test_timing_median_is_the_middle_of_an_even_count(self):
        self.assertEqual(m.timings([10, 20, 30, 40])["median_ns"], 25)
        self.assertEqual(m.timings([10, 20, 30])["median_ns"], 20)
        self.assertEqual(m.timings([5, 5])["median_ns"], 5)


if __name__ == "__main__":
    unittest.main()
