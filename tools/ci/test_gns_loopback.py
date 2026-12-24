#!/usr/bin/env python3
"""The GNS loopback driver passes only when both processes report success."""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import gns_loopback  # noqa: E402

FAKE = """
import sys, time
mode = sys.argv[1]
ticks = sys.argv[sys.argv.index("--ticks") + 1]
if "--net-host" in sys.argv:
    if mode == "host-dies":
        sys.exit(3)
    if mode != "host-silent":
        print("gns-host: listening for client 1", flush=True)
    else:
        time.sleep(60)
    if mode != "host-short":
        print(f"gns-host: ran {ticks} ticks over UDP", flush=True)
else:
    if mode == "join-hangs":
        time.sleep(60)
    if mode != "join-silent":
        print("Real UDP replication confirmed.")
    sys.exit(1 if mode == "join-fails" else 0)
"""


class GnsLoopbackTest(unittest.TestCase):
    def run_fake(self, mode, listen=30.0, total=30.0):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            fake = root / "fake.py"
            fake.write_text(FAKE, encoding="utf-8")
            gns_loopback.run([sys.executable, str(fake), mode], root / "logs",
                             27062, 60, listen, total)

    def test_success(self):
        self.run_fake("ok")

    def test_failures_are_reported(self):
        for mode, message in (("host-dies", "before listening"),
                              ("host-short", "did not report 60 ticks"),
                              ("join-fails", "join exited 1"),
                              ("join-silent", "mirrored host")):
            with self.subTest(mode=mode), self.assertRaisesRegex(gns_loopback.LoopbackError, message):
                self.run_fake(mode)

    def test_hangs_are_bounded(self):
        with self.assertRaisesRegex(gns_loopback.LoopbackError, "did not listen"):
            self.run_fake("host-silent", listen=0.5)
        with self.assertRaisesRegex(gns_loopback.LoopbackError, "did not finish"):
            self.run_fake("join-hangs", total=1.0)


if __name__ == "__main__":
    unittest.main()
