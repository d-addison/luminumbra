"""Source contract: the foliage completion stamp has a production publisher."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
SESSION = ROOT / "src/luminumbra_common/world/GameSession.cpp"
LEDGER_SOURCES = ("ActiveRegionLedger.cpp", "ActiveRegionLedger.h")


def function(source, name):
    # Mask comments and literals before balancing production C++ braces.
    literals = (r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"'
                r"|'(?:\\.|[^'\\\n])'")
    masked = re.sub(literals,
                    lambda match: " " * len(match.group()), source, flags=re.S)
    start = masked.index("{", source.index(name))
    depth = 1
    for index in range(start + 1, len(masked)):
        depth += (masked[index] == "{") - (masked[index] == "}")
        if depth == 0:
            body = re.sub(literals,
                          lambda match: " " if match.group().startswith(("//", "/*"))
                          else match.group(),
                          source[start + 1:index], flags=re.S)
            return re.sub(r"\s+", " ", body).strip()
    raise AssertionError(f"Unclosed function {name}")


class FoliageCompletionPublication(unittest.TestCase):
    def test_materialization_commit_publishes_before_acknowledging_resumes(self):
        source = SESSION.read_text(encoding="utf-8")
        commit = function(source, "void Commit(GameSession& session) noexcept {")
        self.assertIn("m_activeRegionLedger.commit_foliage_completions()", commit)
        self.assertLess(commit.index("commit_foliage_completions()"),
                        commit.index("acknowledge_resume("))
        self.assertLess(commit.index("adopt_foliage("),
                        commit.index("commit_foliage_completions()"))

    def test_stamp_is_staged_in_the_throwing_phase_that_feeds_the_fault_path(self):
        source = SESSION.read_text(encoding="utf-8")
        publish = function(source, "void GameSession::PublishRegionConsumers(")
        self.assertIn("m_activeRegionLedger.prepare_foliage_completions(", publish)
        # Capacity refusals surface before any consumer publication begins.
        self.assertLess(publish.index("prepare_foliage_completions("),
                        publish.index("prepare_energy_work("))
        self.assertLess(publish.index("prepare_foliage_completions("),
                        publish.index("PreparePublication("))
        tick = function(source, "std::uint32_t GameSession::TickSimulation(")
        self.assertIn("PublishRegionConsumers(", tick)
        handler = function(tick[tick.index("PublishRegionConsumers("):],
                           "catch (const std::exception& error)")
        self.assertEqual(handler, "if (!m_activeRegionsEnabled) { "
                         "if (!PublishGrownTrunks()) return i + 1; throw; } "
                         "LatchRegionFault(current_tick, error.what()); return finish_fault();")

    def test_no_ledger_publisher_is_left_without_a_production_caller(self):
        src = ROOT / "src"
        callers = []
        for path in src.rglob("*"):
            if path.suffix not in (".cpp", ".h") or path.name in LEDGER_SOURCES:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            if "commit_foliage_completions(" in text and "prepare_foliage_completions(" in text:
                callers.append(path.name)
        self.assertEqual(callers, ["GameSession.cpp"])


if __name__ == "__main__":
    unittest.main()
