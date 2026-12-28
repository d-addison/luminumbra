#!/usr/bin/env python3
"""Check that shipping frame audio uses the lifecycle-owned bookkeeping under test."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "src/luminumbra_client/app"


def read(path):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.DOTALL)


def body(source, signature):
    start = source.index("{", source.index(signature))
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start + 1:end - 1]


class FrameAudioOwnershipContract(unittest.TestCase):
    def test_footstep_uses_live_wetness_at_the_support_and_one_voice(self):
        frame = body(read(APP / "FrameAudio.cpp"), "bool PlayBodies(")
        self.assertIn("StepOn(world, fp)", frame)
        self.assertEqual(frame.count("audioManager.PlayOneShot("), 1)
        caller = body(read(APP / "FrameAudio.cpp"), "void UpdatePlayerFootsteps(")
        self.assertNotIn("PlayOneShot(", caller)
        step = body(read(APP / "FrameAudio.cpp"), "SurfaceStep StepOn(")
        self.assertIn("world.SurfaceVertexMaterial(at.x, at.z, height)", step)
        self.assertIn("world.IsUnderwater(contact)", step)
        self.assertIn("FrameAudioState::FootstepEvent(support,", step)

    def test_each_animal_has_one_source_of_steps(self):
        # Contacts of the drawn feet, or steps derived for an animal without any.
        # Both go through one loop, which names the ground.
        frame = body(read(APP / "FrameAudio.cpp"), "void UpdateLivingWorldAudio(")
        frame = " ".join(frame.split())
        self.assertEqual(frame.count("dressing.wildlifeFootfalls = HeardFootfalls("), 1)
        self.assertEqual(frame.count("for (const auto& footfall : dressing.wildlifeFootfalls)"), 1)
        self.assertEqual(frame.count("Audio::AnimalSoundFrame voices( audio.world.animals,"), 1)
        self.assertEqual(frame.count("voices.Update("), 1)
        self.assertNotIn("audio.world.animals.Frame(", frame)
        sound_frame = body(read(APP.parent / "audio/WorldSounds.h"), "AnimalFrame Update(")
        self.assertEqual(sound_frame.count("m_animals.Frame("), 1)
        self.assertNotRegex(frame, r'"(?:creature_\w*)?footstep\w*"')
        heard = body(read(APP.parent / "game/WildlifePresentation.cpp"), "AnimalsHeard(")
        self.assertIn("animal.movement = Movement::DrawnFeet;", heard)

    def test_animals_and_thunder_follow_events_not_timers(self):
        # A call on a clock plays while nothing happens. The poll of the beds is
        # the only timer left.
        for name in ("FrameAudio.cpp", "FrameAudioState.h"):
            timers = set(re.findall(r"\b(\w+Timer)\b", read(APP / name)))
            self.assertEqual(timers, {"envTimer"}, name)
        self.assertNotIn('"thunder"', read(APP / "FrameAudio.cpp"))
        # Lightning that is not drawn is heard from the same strikes.
        client = read(ROOT / "src/luminumbra_client/main_client.cpp")
        self.assertEqual(client.count("ConsumeStrikeSchedule("), 2)
        self.assertEqual(client.count("g_app.audio.DispatchThunder("), 2)

    def test_the_older_recording_plays_only_when_the_engine_has_none(self):
        source = read(APP / "FrameAudio.cpp")
        self.assertIn("if (!heard && step.event)",
                      body(source, "bool PlayBodies("))
        self.assertIn("if (!Send(audio, *audioManager, sound) && !recorded.empty())",
                      body(source, "void UpdateLivingWorldAudio("))
        verbs = read(APP / "PlayerVerbs.cpp")
        for method in ("Play", "Strike"):
            fallback = body(verbs, f"void PlayerVerbs::{method}(")
            self.assertEqual(fallback.count("PlayOneShot("), 1)
            self.assertRegex(fallback, r"if \(audio && !Send\([^;]+,\s*at\)\)\s*\{\s*"
                                      r"audio->PlayOneShot\(")
        self.assertIn("audio.world.handed", body(source, "void UpdateFrameAudio("))
        # An unknown surface has no stand-in.
        surface = body(read(APP / "FrameAudioState.h"), "const char* FootstepEvent(")
        self.assertNotIn("default:", surface)
        self.assertIn("return nullptr;", surface)
        self.assertIn("gaps.TakeNew()", body(source, "void UpdateFrameAudio("))

    def test_only_body_contacts_start_a_player_footstep(self):
        # A distance trigger in presentation steps in the air, on slides and
        # twice at one contact. The body's contact events are the only source.
        caller = body(read(APP / "FrameAudio.cpp"), "void UpdatePlayerFootsteps(")
        self.assertRegex(caller, r"PlayBodies\([^;]*\bplayer\.play,")
        frame = body(read(APP / "FrameAudio.cpp"), "bool PlayBodies(")
        self.assertIn("for (const auto& event : events)", frame)
        self.assertIn("if (!StrikesSurface(event))", frame)
        self.assertNotRegex(frame, r"deltaTime|camera")
        self.assertNotRegex(read(APP / "FrameAudioState.h"), r"PlayerFootstep|footDist|1\.9f")
        # Taken every frame, so a paused or muted step never plays later.
        client = read(ROOT / "src/luminumbra_client/main_client.cpp")
        self.assertEqual(client.count("g_localPlayer->TakeSounds()"), 1)
        self.assertRegex(client, r"scenario_config,\s*g_localPlayer \? g_localPlayer->TakeSounds\(\)")

    def test_plant_visual_changes_never_request_contact_voices(self):
        # Only the patch sampled at the listener owns a rustle. A band change
        # or a leaf emitted into the plant batch must never request playback.
        frame = read(APP / "FrameAudio.cpp")
        self.assertEqual(frame.count("foliage->rustle_source()"), 1)
        self.assertEqual(frame.count("audio.UpdateRustle("), 1)
        self.assertIn("audio.UpdateRustle(*audioManager, rustle.sound, rustle.site,", frame)
        for path in (APP / "PlantVisuals.cpp", APP / "PlantVisuals.h",
                     APP / "ProcgenPalettes.cpp",
                     APP.parent / "rendering/passes/PlantProcgenPass.cpp"):
            with self.subTest(source=path.name):
                self.assertNotRegex(read(path), r"\b(?:PlayPart|PlayEvent|PlayOneShot(?:2D)?|"
                                                r"PlayAmbientLoop|UpdateRustle)\s*\(")

    def test_no_process_lifetime_mutable_history(self):
        source = read(APP / "FrameAudio.cpp")
        # Immutable probe/species tables can remain shared; histories cannot.
        for declaration in re.finditer(r"\bstatic\s+([^;]+);", source):
            self.assertRegex(declaration[1], r"^const\b")
        self.assertNotRegex(source, r"\bs_(?:stride|foot\w+|\w+Timer|sunUp)\b")
        self.assertIn("FrameAudioState audio;", read(APP / "ClientAppContext.h"))
        for name in ("UpdateFrameAudio", "UpdatePlayerFootsteps", "UpdateLivingWorldAudio"):
            self.assertRegex(source, rf"void {name}\(ClientAppContext& app,\s*FrameAudioState& audio,")
        self.assertIn("audio.envTimer += deltaTime", source)
        self.assertNotIn("app.audio.", source)
        self.assertIn("audio.sunUp", source)

    def test_the_client_surveys_and_publishes_cave_dressing(self):
        source = read(ROOT / "src/luminumbra_client/main_client.cpp")
        tick = source.index("g_app.audio.caveLive.Tick(")
        frame = source.index("cave = caves.Frame(", tick)
        submit = source.index("kitBrowser.Submit(", frame)
        self.assertIn("worldDraws.Join(g_app.kits.Draws(", source[submit:submit + 600])
        self.assertIn("cave),", source[submit:submit + 600])
        state = read(APP / "FrameAudioState.h")
        self.assertIn("caveLive.Reset();", state)

    def test_world_lifecycle_and_sole_frame_caller_share_owner(self):
        source = read(ROOT / "src/luminumbra_client/main_client.cpp")
        self.assertRegex(body(source, "factory.prepare_session ="),
                         r"gameSession = std::make_unique<Luminumbra::world::GameSession>\(\);"
                         r"\s*g_app.audio.Reset\(\);")
        self.assertRegex(source, r"UpdateFrameAudio\(g_app,\s*g_app.audio,")
        release = body(source, "auto release_player_controller =")
        self.assertLess(release.index("g_app.audio.Reset(audioManager.get());"),
                        release.index("if (g_localPlayer)"))
        replacement = body(source, "auto finish_world_replacement =")
        self.assertIn("gameSession->WorldRevision() != entry_world_revision", replacement)
        self.assertIn("release_player_controller();", replacement)
        self.assertIn("g_app.audio.Reset(audioManager.get());",
                      body(source, "auto finish_world_entry ="))
        for boundary in ("auto return_entry_to_menu =", "auto drain_entry ="):
            self.assertIn("release_player_controller();", body(source, boundary))
        # Every clear path resets directly or releases presentation in that scope.
        for clear in re.finditer(r"\b\w+->clear_world\([^;]*;", source):
            surrounding = source[max(0, clear.start() - 250):clear.end() + 250]
            self.assertTrue("g_app.audio.Reset(" in surrounding or
                            "release_player_controller();" in surrounding)

    def test_world_replacement_unbinds_audio_physics(self):
        # The audio spatial cluster keeps a raw PhysicsSystem*; GameSession destroys the old
        # world on load. Update() runs before the next rebind, so every replacement/exit
        # boundary must unbind (Windows RenderWorkloadSaveLoadIntegrated 0xC0000005).
        state = read(APP / "FrameAudioState.h")
        reset = body(state, "void Reset(")
        self.assertRegex(
            reset,
            r"(?s)if \(audioManager\) \{.*audioManager->DetachPhysicsSystem\(\);.*\}\s*"
            r"(//[^\n]*\s*)?std::destroy_at\(this\);\s*std::construct_at\(this\);",
                         "Reset must detach physics from the audio manager before clearing state")
        frame = read(APP / "FrameAudio.cpp")
        listener = body(frame, "void UpdateListenerEnvironment(")
        self.assertRegex(listener, r"else if \(audioManager\) \{\s*audioManager->DetachPhysicsSystem\(\);",
                         "outside IN_GAME nothing rebinds the physics world, so it must be detached")
        self.assertRegex(read(ROOT / "src/luminumbra_client/audio/IAudioManager.h"),
                         r"virtual void DetachPhysicsSystem\(\) \{\}")
        self.assertRegex(read(ROOT / "src/luminumbra_client/audio/MiniaudioManager.h"),
                         r"void DetachPhysicsSystem\(\) override \{\s*SetPhysicsSystem\(nullptr\);")
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("    audio_physics_binding_test\n", cmake)
        native = (ROOT / "test/audio/audio_physics_binding_test.cpp").read_text(encoding="utf-8")
        self.assertIn("WorldReplacementResetUnbindsPhysicsBeforeNextUpdate", native)

    def test_native_and_source_regressions_are_registered(self):
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_executable(frame_audio_state_test audio/frame_audio_state_test.cpp)", cmake)
        self.assertIn("    frame_audio_state_test\n", cmake)
        self.assertIn("add_test(NAME FrameAudioOwnershipContract COMMAND", cmake)
        self.assertIn("test/tools/test_frame_audio_state_contract.py", cmake)
        paths = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        self.assertIn('"test/tools/test_frame_audio_state_contract.py",', paths)


if __name__ == "__main__":
    unittest.main()
