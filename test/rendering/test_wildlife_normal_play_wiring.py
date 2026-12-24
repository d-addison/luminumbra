#!/usr/bin/env python3
"""Animals and ants must be updated and drawn in normal play, not only in a timelapse."""
from pathlib import Path
import re
import unittest

CLIENT = Path(__file__).resolve().parents[2] / "src/luminumbra_client"
FRAME = [
    "if (ambient_wildlife)",
    "if (gameSession->GetWorldSystem() && g_camera)",
    "if (currentState == GameState::IN_GAME)",
    "if (currentState != GameState::WORLD_LOADING)",
    "while (!glfwWindowShouldClose(window))",
]


def code(path):
    text = (CLIENT / path).read_text(encoding="utf-8")
    # Strings first, so a "//" or a brace inside one does not count.
    return re.sub(r'"(?:\\.|[^"\\\n])*"|//[^\n]*|/\*.*?\*/',
                  lambda match: '""' if match[0][0] == '"' else "", text, flags=re.DOTALL)


def conditions(source, call, count=1, index=0):
    """The heads of the blocks around the only call (or one of `count`), innermost first."""
    places = [match.start() for match in re.finditer(re.escape(call), source)]
    if len(places) != count:
        raise AssertionError(f"expected {count} {call}, found {len(places)}")
    heads, depth = [], 0
    for at in range(places[index] - 1, -1, -1):
        if source[at] == "}":
            depth += 1
        elif source[at] == "{" and depth:
            depth -= 1
        elif source[at] == "{":
            start = max(source.rfind(mark, 0, at) for mark in ";{}") + 1
            heads.append(" ".join(source[start:at].split()))
    return heads


def check_main(source):
    # The first ants belong to a visited world, the second to the player's own.
    visited = conditions(source, "UpdateAntMarkers(renderPipeline.small_fauna(),", 2, 0)
    if visited[:2] != ["if (g_app.worldDressing.visitedWildlife)",
                       "case GameState::IN_GAME: if (gameSession.visiting())"]:
        raise AssertionError(f"visited ants do not run: {visited}")
    for call, count in (("DressNewbornWildlife(", 1), ("UpdateWildlifePresentation(", 1),
                        ("UpdateAntMarkers(renderPipeline.small_fauna(),", 2)):
        heads = conditions(source, call, count, count - 1)[:-1]  # without main() itself
        if heads != FRAME:
            raise AssertionError(f"{call} does not run in every frame of play: {heads}")
    flat = " ".join(source.split())
    for needed in ("const bool ambient_wildlife = g_app.worldDressing.ambientWildlife;",
                   "g_app.worldDressing.ambientWildlife = pending->wildlife;",
                   "pending->wildlife = interactive_play && g_app.hud.game->creatureSpecies.size() > 0;",
                   "pending->wildlife && !g_app.worldDressing.regionalWildlife;"):
        if needed not in flat:
            raise AssertionError(f"missing: {needed}")
    loads = conditions(source, "LoadWildlife(")
    # The second reason is a visited world, whose animals the host simulates.
    if loads[0] != ("if ((pending->wildlife || g_app.worldDressing.visitedWildlife) && "
                    "g_app.worldDressing.wildlife.empty())"):
        raise AssertionError(f"animals load only when {loads[0]}")


class WildlifeNormalPlay(unittest.TestCase):
    def test_play_updates_animals_and_ants_every_frame(self):
        check_main(code("main_client.cpp"))

    def test_a_timelapse_only_update_is_refused(self):
        source = code("main_client.cpp")
        for old, new in (
                ("if (ambient_wildlife) {", "if (g_app.capture.timelapse_creatures) {"),
                ("= g_app.worldDressing.ambientWildlife;", "= g_app.capture.timelapse_living;"),
                ("UpdateAntMarkers(renderPipeline.small_fauna()",
                 "UpdateAntMarkers(renderPipeline.plant_procgen()")):
            with self.subTest(new):
                self.assertEqual(source.count(old), 2 if "Ant" in old else 1)
                with self.assertRaises(AssertionError):
                    check_main(source.replace(old, new))

    def test_missing_models_never_change_which_animals_live(self):
        source = code("main_client.cpp")
        with self.assertRaises(AssertionError):  # the old gate
            check_main(source.replace("= g_app.worldDressing.ambientWildlife;",
                                      "= !g_app.worldDressing.wildlife.empty();"))
        # The library is asked for models and nothing else: its only test for
        # emptiness is the one that loads it.
        self.assertEqual(source.count("worldDressing.wildlife.empty()"), 1)
        for spawn in ("AttachWildlifeModel(", "emplace<Luminumbra::Components::WaterHoleComponent>("):
            self.assertIn("if (pend.wildlife)", conditions(source, spawn))

    def test_the_frame_draws_the_ants_it_was_given(self):
        source = code("rendering/RenderPipeline.cpp")
        # The G-buffer target is described with braces inside the condition itself.
        source = re.sub(r"\{m_internal_width, m_internal_height\}", "size", source)
        heads = conditions(source, "m_small_fauna_pass->execute(")
        self.assertEqual(heads[0], "if ((plant_pass_draws(m_plant_procgen_pass) || "
                                   "plant_pass_draws(m_small_fauna_pass)) && "
                                   "Rhi::FrameStages::begin_plants(m_render_registry, "
                                   "m_gbuffer_pass->gbuffer(), size))")
        self.assertNotIn("timelapse", " ".join(heads))


if __name__ == "__main__":
    unittest.main()
