#!/usr/bin/env python3
"""Every workflow job that compiles through a ccache launcher provides ccache first.

The native smoke job in release records passed the ccache launcher without staging
ccache, so on the self-hosted Windows runner every compile failed with "CreateProcess
failed" and the v0.3.2 records could not be assembled. A job that names the launcher
must install or stage ccache, or resolve it with Get-Command before passing it.
"""

import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"
LAUNCHER = re.compile(r"COMPILER_LAUNCHER=ccache\b")
PROVIDES = re.compile(
    r"^\s*- name: Stage ccache$"            # Windows MSVC: verified archive put on GITHUB_PATH
    r"|\bGet-Command ccache\b"               # guarded: launcher only when ccache resolves
    r"|^\s*build-essential ccache\b"        # Ubuntu apt package list
    r"|\bmingw-w64-ucrt-x86_64-ccache\b",   # MSYS2 UCRT64 package
    re.MULTILINE)


def jobs(text):
    if "\njobs:\n" not in text:
        return {}
    body = text.split("\njobs:\n", 1)[1]
    headers = list(re.finditer(r"^  ([\w-]+):\n", body, re.MULTILINE))
    return {h[1]: body[h.end():headers[i + 1].start() if i + 1 < len(headers) else len(body)]
            for i, h in enumerate(headers)}


def unprovisioned(root=WORKFLOWS):
    found = []
    for path in sorted(root.glob("*.yml")):
        for name, job in jobs(path.read_text(encoding="utf-8")).items():
            if LAUNCHER.search(job) and not PROVIDES.search(job):
                found.append(f"{path.name}:{name}")
    return found


class CcacheProvisioningTests(unittest.TestCase):
    def test_every_ccache_launcher_job_provides_ccache(self):
        self.assertEqual(unprovisioned(), [])

    def test_the_rule_still_sees_launcher_jobs(self):
        launching = [f"{p.name}:{n}" for p in sorted(WORKFLOWS.glob("*.yml"))
                     for n, j in jobs(p.read_text(encoding="utf-8")).items() if LAUNCHER.search(j)]
        self.assertIn("native-smoke.yml:smoke", launching)
        self.assertGreaterEqual(len(launching), 5)

    def test_an_unguarded_launcher_is_refused(self):
        import tempfile
        with tempfile.TemporaryDirectory() as directory:
            Path(directory, "w.yml").write_text(
                "on: push\njobs:\n  build:\n    steps:\n      - name: Build\n        run: |\n"
                "          cmake -DCMAKE_CXX_COMPILER_LAUNCHER=ccache\n", encoding="utf-8")
            self.assertEqual(unprovisioned(Path(directory)), ["w.yml:build"])


if __name__ == "__main__":
    sys.exit(unittest.main())
