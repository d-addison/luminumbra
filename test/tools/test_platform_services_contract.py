"""Store-platform wiring in the client main loop (issue #284); no SDK or runtime."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
PLATFORM = ROOT / "src/luminumbra_client/platform"


def compact_cpp(path):
    source = re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.S)
    return re.sub(r"\s+", "", source)


class PlatformServicesContract(unittest.TestCase):
    def test_the_client_drives_the_platform_every_frame(self):
        client = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        created = client.index("Platform::PlatformSessionplatformSession(")
        self.assertIn(
            "scenario_config.active()||g_app.capture.automated()"
            "?std::make_unique<Luminumbra::Client::Platform::NullPlatformServices>()"
            ":Luminumbra::Client::Platform::CreatePlatformServices());"
            "while(!glfwWindowShouldClose(window)){", client[created:])
        self.assertEqual(client.count("platformSession.update(currentState);"), 1)
        self.assertGreater(client.index("platformSession.update(currentState);"), created)
        self.assertIn("platformSession.update(currentState);"
                      "platformSession.report_objectives("
                      "g_app.hud.objectives,g_app.hud.photoCodex);", client)

    def test_sdk_types_stay_out_of_the_interface(self):
        for header in PLATFORM.glob("*.h"):
            for include in re.findall(r'#include\s+[<"]([^>"]+)', header.read_text(encoding="utf-8")):
                self.assertNotIn("steam", include.lower(), header.name)


if __name__ == "__main__":
    unittest.main()
