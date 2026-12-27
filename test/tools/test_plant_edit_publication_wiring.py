"""Plant verbs publish their trunks at the edit; no save path publishes them."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
_COMMENTS_RE = re.compile(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/', flags=re.S)
_BRACE_RE = re.compile(r"[{}]")


def read_code(path):
    # Comments out, string literals kept: the checks look at calls, not at prose.
    text = (ROOT / path).read_text(encoding="utf-8")
    return _COMMENTS_RE.sub(lambda m: m.group() if m.group().startswith('"') else " ", text)


def body(code, signature):
    start = code.index(signature)
    open_at = code.index("{", code.index(")", start))
    depth = 1
    for match in _BRACE_RE.finditer(code, open_at + 1):
        depth += 1 if match.group() == "{" else -1
        if depth == 0:
            return re.sub(r"\s+", " ", code[open_at + 1:match.start()])
    raise AssertionError(f"Unclosed function {signature}")


class PlantEditPublicationWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = read_code("src/luminumbra_client/main_client.cpp")
        cls.verbs = read_code("src/luminumbra_client/app/PlayerVerbs.cpp")
        cls.verbs_header = read_code("src/luminumbra_client/app/PlayerVerbs.h")
        cls.session = read_code("src/luminumbra_common/world/GameSession.cpp")

    def test_a_plant_verb_publishes_its_trunks_on_the_frame_of_the_edit(self):
        verbs = body(self.client, "static void HandlePlayerVerbs(")
        self.assertRegex(
            verbs,
            r"if \(HandleFarmingVerbs\([^;]*?\)\) \{ if \(!gameSession->PreparePlantCollisions\(\)\)",
        )
        self.assertIn("[[nodiscard]] bool HandleFarmingVerbs(", self.verbs_header)

    def test_the_farming_verbs_report_whether_one_ran(self):
        farming = body(self.verbs, "bool HandleFarmingVerbs(")
        self.assertRegex(farming, r"return tended;")
        self.assertGreaterEqual(farming.count("tended = true"), 2)

    def test_no_other_client_code_publishes_plant_collisions(self):
        for path in sorted((ROOT / "src/luminumbra_client").rglob("*")):
            if path.suffix not in {".cpp", ".h", ".hpp", ".inl"}:
                continue
            code = read_code(path.relative_to(ROOT))
            expected = 1 if path.name == "main_client.cpp" else 0
            with self.subTest(path=path.relative_to(ROOT)):
                self.assertEqual(code.count("PreparePlantCollisions"), expected)

    def test_saving_and_moving_the_spawn_do_not_publish(self):
        # A save that published would change the later simulation of the world it saved.
        for signature in (
            "bool GameSession::SaveWorldStateToImpl(",
            "bool GameSession::StartAutosave(",
            "void GameSession::SetSpawnPoint(",
            "bool GameSession::PlantCollisionsSettled(",
        ):
            with self.subTest(signature=signature):
                function = body(self.session, signature)
                for forbidden in ("PreparePlantCollisions", "PublishGrownTrunks", "RequireScan"):
                    self.assertNotIn(forbidden, function)
        checkpoint = read_code("src/luminumbra_common/game/RuntimeCheckpoint.cpp")
        for forbidden in ("PreparePlantCollisions", "PublishGrownTrunks", "RequireScan"):
            self.assertNotIn(forbidden, checkpoint)
        exit_save = read_code("src/luminumbra_client/app/SessionExit.h")
        self.assertNotIn("PreparePlantCollisions", exit_save)


if __name__ == "__main__":
    unittest.main()
