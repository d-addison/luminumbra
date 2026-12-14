"""Run the same raw-call gate against a tiny synthetic client tree."""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest


TOOL = Path(__file__).with_name("check_raw_gl.py")


class RawGlRatchet(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.client = self.root / "src/luminumbra_client"
        self.backend = self.client / "rendering/rhi/gl"
        self.backend.mkdir(parents=True)
        self.baseline = self.root / "tools/ci/raw_gl_baseline.txt"
        self.baseline.parent.mkdir(parents=True)
        self.baseline.write_text("1\n", encoding="utf-8")
        (self.backend / "Device.cpp").write_text("glFinish();", encoding="utf-8")
        (self.client / "Pass.cpp").write_text("glEnable(GL_BLEND);", encoding="utf-8")

    def gate(self):
        return subprocess.run([sys.executable, "-I", "-B", str(TOOL), "--root", str(self.root)],
                              capture_output=True, text=True, check=False)

    def test_new_call_is_red_even_in_a_header_or_a_similarly_named_directory(self):
        clean = self.gate()
        self.assertEqual(clean.returncode, 0, clean.stderr)
        self.assertEqual(clean.stdout, "")
        sibling = self.backend.with_name("gl_extra")
        sibling.mkdir()
        (sibling / "Draw.ipp").write_text("glClear /* reason */\n(0);", encoding="utf-8")
        red = self.gate()
        self.assertEqual(red.returncode, 1)
        self.assertIn("2 > 1", red.stderr)

    def test_attribution_and_glad_count_but_literals_and_comments_do_not(self):
        count = runpy.run_path(str(TOOL))["count_calls"]
        self.assertEqual(count(r'''
            // glDisable();
            /* glDeleteProgram(a); */ "glViewport()";
            R"tag(a "glDrawArrays()" b)tag";
            glfwInit(); if (glPushDebugGroup) {}
            AttributedGl::Submit(
                glDrawArrays, primitive, 0, 4);
            glad_glUseProgram(1); glUniform1i(glGetUniformLocation(p, "x"), 0);
        '''), 4)

    def test_digit_separators_do_not_hide_calls(self):
        count = runpy.run_path(str(TOOL))["count_calls"]
        self.assertEqual(count("int a = 1'000; glFinish(); int b = 2'000;"), 1)

    def test_reduction_requires_recording_the_new_ceiling(self):
        (self.client / "Pass.cpp").write_text("", encoding="utf-8")
        self.assertIn("lower", self.gate().stderr)
        self.baseline.write_text("0\n", encoding="utf-8")
        self.assertEqual(self.gate().returncode, 0)

    def test_increasing_the_baseline_is_refused(self):
        check = runpy.run_path(str(TOOL))["violation"]
        self.assertIn("baseline", check(2, 2, 1))


if __name__ == "__main__":
    unittest.main()
