"""Keep hosting and joining connected to the client's frame loop.

session_visit_test covers the visit itself. What the client does with the visited world needs a
window, so its order is checked in the source."""

from pathlib import Path
import re
import unittest


SOURCE = Path(__file__).resolve().parents[2] / "src"


def read(relative):
    text = (SOURCE / relative).read_text(encoding="utf-8")
    return re.sub(r"\s+", " ", re.sub(r"//[^\n]*", "", text))


def between(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


class PlayTogetherWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = read("luminumbra_client/main_client.cpp")

    def in_order(self, body, *parts):
        at = 0
        for part in parts:
            found = body.find(part, at)
            self.assertGreaterEqual(found, 0, f"missing or out of order: {part}")
            at = found + len(part)

    def test_it_stays_off_until_switched_on(self):
        made = "together = std::make_unique<Luminumbra::Client::VisitClient>("
        self.assertEqual(self.main.count(made), 1)
        gate = self.main[:self.main.index(made)]
        gate = gate[gate.rindex("if (g_uiManager &&"):]
        for part in ("!scenario_config.active()", "!g_app.capture.automated()",
                     "VisitClient::SwitchedOn()"):
            self.assertIn(part, gate)
        menu = (SOURCE.parent / "data/ui/main_menu.rml").read_text(encoding="utf-8")
        button = re.search(r"<button[^>]*play_together_btn[^>]*>", menu)
        self.assertIsNotNone(button)
        self.assertIn("hidden", button.group(0))

    def test_the_world_is_let_go_before_the_visit_drops_it(self):
        body = between(self.main, "const auto release_visited_world = [&]", "}; const auto")
        # Readers first, then the view of the body, then the session.
        self.in_order(body, "prepare_world_entry()", "release_player_controller()",
                      "together->DropBody()", "together->others.Forget()",
                      "gameSession.EndVisit()")
        self.assertIn("config.before_release = release_visited_world", self.main)
        shutdown = self.main[self.main.index('trace_shutdown("world_readers_drained")'):]
        self.in_order(shutdown, "release_visited_world()", "together->Shutdown()",
                      "together.reset()", 'trace_shutdown("world_save_started")')

    def test_the_own_world_is_not_saved_after_it_was_cleared(self):
        body = between(self.main, "const auto enter_visited_world = [&]", "}; const auto")
        self.in_order(body, "entry_save_allowed = false", "clear_world(", "gameSession.Visit(",
                      "finish_world_entry(true)")

    def test_the_client_never_steps_or_changes_a_visited_world(self):
        loop = self.main[self.main.index("while (!glfwWindowShouldClose(window))"):]
        self.in_order(loop, "serverBrowser.Poll(", "update_visit()", "switch (currentState)")
        game = loop[loop.index("case GameState::IN_GAME:"):]
        visit = between(game, "if (gameSession.visiting()) {", "break; }")
        self.in_order(visit, "ApplyGamepadFrame", "follow_visiting_player()", "Present(deltaTime)",
                      "others.Update(")
        self.assertLess(game.index(visit), game.index("PrepareSimulationCollisions("))
        for change in ("TickSimulation", "->update(", "SetLocalPlayerSimulationPosition"):
            self.assertNotIn(change, visit)
        # The keys ask the host. They never reach the verbs that change a world of one's own.
        self.assertRegex(self.main, r"HandlePlayerVerbs\([^;]*"
                                    r"gameSession\.visiting\(\) \? together\.get\(\) : nullptr")
        verbs = between(self.main, "if (visit) {", "HandleTerraformVerbs(verbs);")
        self.in_order(verbs, "HandleVisitVerbs(", "return;", "HandleFarmingVerbs(")
        self.assertRegex(self.main, r"if \(!gameSession\.visiting\(\)\) SpawnDebugGlassPanes\(")

    def test_a_visited_world_looks_like_an_own_one(self):
        # Animals and cave lights go to the client's scene, never to the visited world.
        self.assertIn("UpdateVisitedWildlife(g_app.worldDressing.visited, gameSession.scene(), "
                      "gameSession->GetRegistry(),", self.main)
        self.assertIn("UpdateCaveFlourishes( g_app, jobSystem, *gameSession, "
                      "gameSession.scene(), g_camera.get());", self.main)
        caves = self.main[:self.main.index("UpdateCaveFlourishes(")]
        self.assertNotIn("visiting()", caves[caves.rindex("if (currentState"):])
        self.assertIn("pending->wildlife = interactive_play &&", self.main)
        self.assertIn("const bool interactive_play = normal_play && !gameSession.visiting();",
                      self.main)
        # The far terrain reads the session that is shown.
        far = between(self.main, "active.get(); return session &&", "FenceFarWorldAuthorityReads")
        self.assertNotIn("own()", far)

    def test_a_visited_world_has_a_nest_and_is_heard(self):
        shown = self.main[self.main.index("auto& ants = g_app.hud.game->visitedAnts;"):]
        self.in_order(shown, "ants.Follow(", "UpdateAntMarkers(")
        audio = read("luminumbra_client/app/FrameAudio.cpp")
        self.assertIn("NestsNear(*gameSession, visited.registry(), visited.ground(), pc)", audio)
        self.assertIn("AnimalsHeard(*scene,", audio)
        self.assertIn("UseKnownVoices(", audio)
        call = self.main[self.main.rindex("UpdateFrameAudio("):]
        self.assertIn("gameSession ? &gameSession.scene() : nullptr", call[:900])

    def test_quitting_a_visit_does_not_save_it(self):
        callbacks = read("luminumbra_client/app/InputCallbacks.cpp")
        self.assertIn('else if (action == "quit" && on_quit) { on_quit(); }', callbacks)
        callback = between(self.main, "WirePauseMenu(window, *g_uiManager, [&]", "});")
        visit = between(callback, "if (gameSession.visiting())", "} else {")
        self.in_order(visit, "together->Leave()", "SetGamePaused(window, false)")
        self.assertNotIn("Save", visit)
        self.in_order(callback, "} else {", "if (!session_persistence_allowed()) { return; }",
                      "gameSession->SaveWorld()", "GameState::MAIN_MENU")

    def test_solo_and_visit_dispatch_world_input(self):
        visit = between(self.main, "static void HandleVisitVerbs(", "static void ShowVisitAnswers(")
        self.in_order(visit, "HandleContainerVerbs(", "UsePlantOrFood(",
                      "if (verbs.PlantPressed()) { send(Kind::Plant); }")
        play = between(self.main, "static void HandlePlayerVerbs(", "HandleTerraformVerbs(verbs);")
        self.in_order(play, "HandleVisitVerbs(", "return;", "HandleContainerVerbs(",
                      "HandleFarmingVerbs(")


if __name__ == "__main__":
    unittest.main()
