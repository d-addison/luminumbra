"""The game must run the effect host, and only presentation code may see it."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
CLIENT = ROOT / "src/luminumbra_client"
EFFECT_HEADERS = ("EffectHost.h", "EffectAnchors.h", "PlaceMotes.h", "EffectBudget.h", "SampleFieldEffect.h", "ParticlePass.h")


def code(path: Path) -> str:
    return re.sub(r"//[^\n]*", "", path.read_text(encoding="utf-8"))


def effect_includes(source: str) -> list[str]:
    names = re.findall(r'#include\s+"([^"]+)"', source)
    return [name for name in names if name.endswith(EFFECT_HEADERS)]


class EffectHostWiring(unittest.TestCase):
    def test_every_world_frame_runs_the_host(self):
        frame = code(CLIENT / "main_client.cpp")
        call = (
            "UpdateEffectFrame(g_app,root_dir,gameSession->GetWorldSystem(),"
            "gameSession->GetSimulationTickCount(),g_camera->Position,renderPipeline);"
        )
        packed = re.sub(r"\s+", "", frame)
        self.assertEqual(packed.count(call), 1)
        # Directly beside the motes, whose emitter the lit dust shading needs.
        self.assertIn("update_ambient_motes(root_dir,g_camera->Position);}" + call, packed)

    def test_the_adapter_updates_the_particle_pass(self):
        adapter = code(CLIENT / "app/EffectFrame.cpp")
        self.assertIn("app.effects.update(*particles, frame,", adapter)
        self.assertIn(".heat_shimmer = app.capture.heat_shimmer", adapter)
        self.assertIn("static_cast<double>(simulation_tick)", adapter)
        host = code(CLIENT / "rendering/EffectHost.cpp")
        self.assertIn("particles.set_world_seed(frame.world_seed);", host)
        self.assertIn("particles.set_effect_instances(prepare(frame, ground));", host)

    def test_rain_and_shimmer_read_the_edited_ground(self):
        adapter = code(CLIENT / "app/EffectFrame.cpp")
        self.assertIn("world.LoadedSurfaceHeightAt(", adapter)
        self.assertIn("world.ResidentWaterAt(x, z)", adapter)
        self.assertNotIn("GetTerrainHeightAt", adapter)
        self.assertIn("particles->follow_rain_ground(camera,", adapter)
        # The splash template belongs to the pass, not only to previews and scenarios.
        follow = code(CLIENT / "rendering/passes/ParticlePass.cpp").split(
            "void ParticlePass::follow_rain_ground(", 1)[1].split("\n}", 1)[0]
        self.assertIn('add_splash_emitter(m_precip_root / "precip_splash.json")', follow)

    def test_the_effect_is_off_by_default_and_can_be_requested(self):
        self.assertIn("bool heat_shimmer = false;", code(CLIENT / "app/ClientAppContext.h"))
        frame = code(CLIENT / "main_client.cpp")
        self.assertIn('HasCommandLineFlag(argc, argv, "--effect-heat-shimmer")', frame)
        self.assertIn('g_app.capture.heat_shimmer = j["heat_shimmer"].get<bool>();', frame)

    def test_place_anchors_reach_the_pass_every_frame(self):
        adapter = code(CLIENT / "app/EffectFrame.cpp")
        bind = "    particles->bind_effect_anchors(particle_root, app.effectAnchors.select(camera));"
        self.assertIn("\n" + bind, adapter)  # Unconditional, so absent anchors retire.
        looks = adapter.split("if (app.capture.place_motes) {", 1)[1].split("\n    }", 1)[0]
        self.assertIn("OfferLandmarks(app.effectAnchors, pipeline.prepared_landmarks());", looks)
        self.assertIn("app.placeMotes.offer_biomes(", looks)
        self.assertIn("world->SurfaceBiomeIdAt(x, z)", looks)
        self.assertIn("bool place_motes = false;", code(CLIENT / "app/ClientAppContext.h"))
        frame = code(CLIENT / "main_client.cpp")
        self.assertIn('HasCommandLineFlag(argc, argv, "--effect-place-motes")', frame)
        self.assertIn('g_app.capture.place_motes = j["place_motes"].get<bool>();', frame)

    def test_drawn_caves_and_walkers_reach_this_frames_selection(self):
        frame = re.sub(r"\s+", "", code(CLIENT / "main_client.cpp"))
        offered = (
            "if(g_app.capture.place_motes){"
            "if(caves.drawn){for(constauto&mote:caves.motes)g_app.effectAnchors.offer(mote);}"
            "Luminumbra::Client::OfferWildlifeDust("
            "gameSession.scene(),g_camera->Position,g_app.effectAnchors);}"
        )
        self.assertEqual(frame.count(offered), 1)
        self.assertLess(frame.index("caves.drawn=shown&&caveInFrame;"), frame.index(offered))
        self.assertLess(frame.index(offered), frame.index("UpdateEffectFrame(g_app,"))

    def test_authoritative_code_never_includes_effects(self):
        self.assertEqual(effect_includes('#include "rendering/EffectHost.h"\n'),
                         ["rendering/EffectHost.h"])
        for folder in ("luminumbra_common", "luminumbra_server"):
            files = [p for p in (ROOT / "src" / folder).rglob("*") if p.suffix in (".h", ".cpp")]
            self.assertTrue(files)
            for path in files:
                source = path.read_text(encoding="utf-8", errors="replace")
                self.assertEqual(effect_includes(source), [], path)


if __name__ == "__main__":
    unittest.main()
