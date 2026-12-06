"""Pin the per-world scan claim and reader-before-reset teardown contract."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "src/luminumbra_client/app"


def code(text):
    """Mask comments and literals so braces and static words there do not count."""
    return re.sub(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match.group()), text, flags=re.S,
    )


def body(text, signature):
    masked = code(text)
    start = masked.index("{", masked.index(signature))
    depth = 1
    end = start + 1
    while depth:
        depth += (masked[end] == "{") - (masked[end] == "}")
        end += 1
    return masked[start + 1:end - 1]


def compact(text):
    return re.sub(r"\s+", " ", text).strip()


class CaveFlourishWorldResetContract(unittest.TestCase):
    def test_only_debug_goto_is_a_function_static(self):
        source = (APP / "CaveFlourishes.cpp").read_text(encoding="utf-8")
        self.assertNotIn("static bool s_backgroundWorldScanDispatched", code(source))
        update = body(source, "void UpdateCaveFlourishes(")
        declarations = re.findall(r"\bstatic\b[^;]*;", update)
        mutable_statics = [decl for decl in declarations
                           if not re.match(r"static\s+constexpr\b", decl)]
        # The CLI fixed-camera capture one-shot is intentionally process-wide.
        self.assertEqual([compact(decl) for decl in mutable_statics],
                         ["static bool s_debugGotoDone = false;"])

    def test_dispatch_claim_is_last_after_both_gates(self):
        source = (APP / "CaveFlourishes.cpp").read_text(encoding="utf-8")
        update = compact(body(source, "void UpdateCaveFlourishes("))
        self.assertIn(
            "if (fws && !headless_automation && background_scan.TryClaimDispatch()) {",
            update,
        )
        self.assertEqual(update.count("TryClaimDispatch()"), 1)

    def test_wait_retains_claim_and_drain_waits_before_reset(self):
        source = (APP / "BackgroundWorldScanState.cpp").read_text(encoding="utf-8")
        header = (APP / "BackgroundWorldScanState.h").read_text(encoding="utf-8")
        self.assertIn("std::atomic<bool> dispatched{false};", code(header))
        claim = compact(body(source, "bool BackgroundWorldScanState::TryClaimDispatch("))
        self.assertIn("return !dispatched.exchange(true, std::memory_order_relaxed);", claim)
        wait = compact(body(source, "void WaitForBackgroundWorldScan(BackgroundWorldScanState&"))
        drain = compact(body(source, "void DrainBackgroundWorldScan(BackgroundWorldScanState&"))
        reset = "state.dispatched.store(false, std::memory_order_relaxed);"
        self.assertIn("jobs.wait(state.handle);", wait)
        self.assertIn("state.handle = {};", wait)
        self.assertNotIn("dispatched", wait)
        self.assertNotIn("state.scan.reset()", wait)
        self.assertLess(drain.index("WaitForBackgroundWorldScan(state, jobs);"),
                        drain.index(reset))
        self.assertLess(drain.index("WaitForBackgroundWorldScan(state, jobs);"),
                        drain.index("state.scan.reset();"))
        for name in ("WaitForBackgroundWorldScan", "DrainBackgroundWorldScan"):
            with self.subTest(wrapper=name):
                wrapper = compact(body(source, f"void {name}(Luminumbra::JobSystem&"))
                self.assertIn(f"{name}(GetBackgroundWorldScanState(), jobs);", wrapper)

    def test_world_entry_drains_scan_before_dressing(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        prepare = compact(body(source, "auto prepare_world_entry ="))
        self.assertLess(prepare.index("DrainBackgroundWorldScan(jobSystem);"),
                        prepare.index("DrainWorldDressing("))


if __name__ == "__main__":
    unittest.main()
