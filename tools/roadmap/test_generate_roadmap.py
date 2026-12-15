#!/usr/bin/env python3
"""Tests for generate_roadmap.py using synthetic snapshots (no network)."""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import random
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import generate_roadmap as gr  # noqa: E402


def milestone(number, title):
    return {"number": number, "title": title, "state": "open"}


def issue(number, ms, body="", state="open", reason=None, title=None):
    return {"number": number, "title": title or f"Issue {number}", "state": state,
            "state_reason": reason, "milestone": ms, "body": body}


def snapshot(milestones, issues, external=()):
    return {"repo": "example/repo", "milestones": list(milestones),
            "issues": list(issues), "external": list(external)}


def standard():
    return snapshot(
        [milestone(1, "v0.3.3 - First"), milestone(2, "v0.4.0 - Second"),
         milestone(3, "v0.10.0 - Later"), milestone(4, "Tooling track")],
        [issue(10, 1, "Plain text."),
         issue(11, 1, "Depends on #10"),
         issue(20, 2, "Blocked by #11 and #10"),
         issue(30, 3, "Requires #20"),
         issue(40, 4, "Stacked on #30"),
         issue(50, 1, "Part of #10")])


class ParseTests(unittest.TestCase):
    def blockers(self, body):
        return gr.parse_links(body)[0]

    def test_keywords_case_insensitive(self):
        for text in ("Depends on #5", "depends on: #5", "**Depends on:** #5", "BLOCKED BY #5",
                     "Requires #5", "After #5", "Stacked on #5", "- Blocked by (#5)"):
            self.assertEqual(self.blockers(text), [5], text)

    def test_lists_and_qualified_references(self):
        self.assertEqual(self.blockers("Depends on #1, #2 and #3; also #9"), [1, 2, 3])
        self.assertEqual(self.blockers("Requires d-addison/luminumbra#7 & #8"), [7, 8])

    def test_unrelated_numbers_are_not_edges(self):
        self.assertEqual(self.blockers("See #5 and refs #6. Related: #7"), [])
        self.assertEqual(self.blockers("The fix comes after the review (#8)."), [])

    def test_part_of_is_parent_not_blocker(self):
        blockers, parents = gr.parse_links("Part of #4\nDepends on #2")
        self.assertEqual(blockers, [2])
        self.assertEqual(parents, [4])

    def test_fenced_code_is_ignored(self):
        body = "Depends on #1\n```\nDepends on #2\n```\n~~~text\nBlocked by #3\n~~~\nAfter #4\n"
        self.assertEqual(self.blockers(body), [1, 4])

    def test_longer_fence_needs_matching_close(self):
        body = "````\n```\nDepends on #2\n```\n````\nDepends on #3"
        self.assertEqual(self.blockers(body), [3])

    def test_unclosed_fence_ignores_the_rest(self):
        self.assertEqual(self.blockers("Depends on #1\n```\nDepends on #2"), [1])

    def test_html_comments_are_ignored(self):
        self.assertEqual(self.blockers("<!-- Depends on #2 -->\nDepends on #3"), [3])

    def test_crlf_and_empty_bodies(self):
        self.assertEqual(self.blockers("Depends on #1\r\nBlocked by #2\r\n"), [1, 2])
        self.assertEqual(gr.parse_links(None), ([], []))

    def test_self_reference_is_dropped(self):
        model = gr.Model(snapshot([milestone(1, "v0.3.3")], [issue(5, 1, "Depends on #5")]))
        self.assertEqual(model.nodes[5].blockers, [])
        self.assertEqual(gr.cycles(model), [])


class OrderingTests(unittest.TestCase):
    def test_semantic_version_order_and_tracks(self):
        model = gr.Model(snapshot(
            [milestone(1, "v1.0.0 - Stable"), milestone(2, "v0.10.0 - X"), milestone(3, "v0.4.5 - Y"),
             milestone(4, "v0.3.3 - Z"), milestone(5, "Zeta track"), milestone(6, "Alpha track")], []))
        self.assertEqual(model.versioned, [4, 3, 2, 1])
        self.assertEqual(model.tracks, [6, 5])
        self.assertEqual(model.order, [4, 3, 2, 1, 6, 5])
        text = gr.render(model)
        self.assertIn("| Alpha track | track |", text)
        self.assertLess(text.index("v0.3.3 - Z"), text.index("v0.4.5 - Y"))
        self.assertLess(text.index("v0.4.5 - Y"), text.index("v0.10.0 - X"))
        self.assertLess(text.index("v0.10.0 - X"), text.index("v1.0.0 - Stable"))

    def test_parse_version(self):
        self.assertEqual(gr.parse_version("v0.3.3 - x"), (0, 3, 3))
        self.assertEqual(gr.parse_version("1.2.3"), (1, 2, 3))
        self.assertIsNone(gr.parse_version("Engineering tooling"))


class ProblemTests(unittest.TestCase):
    def test_standard_has_no_inversions(self):
        model = gr.Model(standard())
        self.assertEqual(model.inversions, [])
        self.assertEqual(gr.cycles(model), [])

    def test_inversion_detected(self):
        data = snapshot([milestone(1, "v0.3.3"), milestone(2, "v0.4.0")],
                        [issue(1, 1, "Depends on #2"), issue(2, 2, "")])
        model = gr.Model(data)
        self.assertEqual(model.inversions, [(1, 2)])
        text = gr.render(model)
        self.assertIn("#1 [v0.3.3] is blocked by #2 [v0.4.0]", text)
        self.assertIn("m2 -.->|1| m1", text)  # dotted edge from the later blocker

    def test_blocker_in_earlier_milestone_or_track_is_fine(self):
        data = snapshot([milestone(1, "v0.3.3"), milestone(2, "v0.4.0"), milestone(3, "Track")],
                        [issue(1, 1, ""), issue(2, 2, "Depends on #1"),
                         issue(3, 3, "Depends on #2"), issue(4, 1, "Depends on #3")])
        self.assertEqual(gr.Model(data).inversions, [])

    def test_not_planned_blocker_flagged_but_completed_is_not(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, "Depends on #2, #3"),
                         issue(2, 1, "", state="closed", reason="not_planned"),
                         issue(3, 1, "", state="closed", reason="completed")])
        model = gr.Model(data)
        self.assertEqual(model.not_planned, [(1, 2)])
        self.assertEqual(model.edges, {})
        self.assertIn("#1 is blocked by #2, which was closed as not planned.", gr.render(model))

    def test_dangling_reference(self):
        model = gr.Model(snapshot([milestone(1, "v0.3.3")],
                                  [issue(1, 1, "Depends on #99\nPart of #98")]))
        self.assertEqual(model.dangling, [(1, 99), (1, 98)])
        self.assertIn("#1 references #99, which is not in the snapshot.", gr.render(model))

    def test_external_open_blocker_is_unscheduled_and_closed_is_satisfied(self):
        external = [{"number": 7, "title": "Outside", "state": "open", "state_reason": None,
                     "milestone_title": None, "is_pull_request": False},
                    {"number": 8, "title": "Done", "state": "closed", "state_reason": "completed",
                     "milestone_title": "v0.3.0", "is_pull_request": False},
                    {"number": 9, "title": "Change", "state": "open", "state_reason": None,
                     "milestone_title": None, "is_pull_request": True}]
        model = gr.Model(snapshot([milestone(1, "v0.3.3")],
                                  [issue(1, 1, "Depends on #7, #8, #9")], external))
        self.assertEqual(model.unscheduled, [(1, 7)])
        self.assertEqual(model.pr_blockers, [(1, 9)])
        self.assertEqual(model.dangling, [])

    def test_closed_issue_is_not_checked_for_problems(self):
        data = snapshot([milestone(1, "v0.3.3"), milestone(2, "v0.4.0")],
                        [issue(1, 1, "Depends on #2", state="closed", reason="completed"),
                         issue(2, 2, "")])
        self.assertEqual(gr.Model(data).inversions, [])

    def test_cycle_detected_and_critical_path_survives(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, "Depends on #2"), issue(2, 1, "Depends on #1"),
                         issue(3, 1, "Depends on #2"), issue(4, 1, "")])
        model = gr.Model(data)
        self.assertEqual(gr.cycles(model), [[1, 2]])
        text = gr.render(model)
        self.assertIn("- #1, #2 block each other.", text)
        self.assertIn("cycle {#1, #2}", text)


class CriticalPathTests(unittest.TestCase):
    def test_longest_chain_across_milestones(self):
        model = gr.Model(standard())
        chains = gr.Chains({n for n, node in model.nodes.items() if node.is_open}, model.edges)
        path = chains.longest()
        self.assertEqual([c[0] for c in path], [10, 11, 20, 30, 40])
        self.assertEqual(gr.chain_length(path), 5)

    def test_closed_issues_do_not_extend_chains(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, "", state="closed", reason="completed"),
                         issue(2, 1, "Depends on #1"), issue(3, 1, "Depends on #2")])
        model = gr.Model(data)
        chains = gr.Chains({2, 3}, model.edges)
        self.assertEqual([c[0] for c in chains.longest()], [2, 3])

    def test_ties_break_on_lowest_issue_number(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, ""), issue(2, 1, ""), issue(5, 1, "Depends on #1, #2")])
        model = gr.Model(data)
        chains = gr.Chains({1, 2, 5}, model.edges)
        self.assertEqual([c[0] for c in chains.longest()], [1, 5])

    def test_inside_versus_ending_counts_in_table(self):
        text = gr.render(gr.Model(standard()))
        row = next(line for line in text.splitlines() if line.startswith("| v0.10.0 - Later"))
        cells = [c.strip() for c in row.strip("|").split("|")]
        self.assertEqual(cells[-2:], ["1", "4"])  # inside 1, ending here 4

    def test_mermaid_edge_counts(self):
        text = gr.render(gr.Model(standard()))
        self.assertIn("graph LR", text)
        self.assertIn("m1 -->|2| m2", text)   # #20 blocked by #10 and #11
        self.assertIn("m2 -->|1| m3", text)
        self.assertIn("m3 -->|1| m4", text)
        self.assertNotIn("m1 -->|1| m1", text)

    def test_no_dependency_info(self):
        model = gr.Model(standard())
        self.assertEqual(model.no_info(1), [])
        lonely = gr.Model(snapshot([milestone(1, "v0.3.3")], [issue(1, 1, ""), issue(2, 1, "")]))
        self.assertEqual(lonely.no_info(1), [1, 2])
        self.assertIn("No dependency info (2 of 2): #1, #2.", gr.render(lonely))


class OutputTests(unittest.TestCase):
    def test_header_and_sections(self):
        text = gr.render(gr.Model(standard()))
        self.assertIn("This file is generated. Do not edit it by hand.", text)
        self.assertIn("python3 -B tools/roadmap/generate_roadmap.py", text)
        for heading in ("## Milestones", "## Milestone dependency map", "## Critical path",
                        "## Milestone details", "## Problems"):
            self.assertIn(heading, text)
        self.assertIn("- #20 Issue 20 (blocked by #10 [v0.3.3], #11 [v0.3.3]; blocks #30)", text)

    def test_deterministic_for_shuffled_input(self):
        base = standard()
        first = gr.render(gr.Model(base))
        for seed in range(5):
            shuffled = json.loads(json.dumps(base))
            rng = random.Random(seed)
            rng.shuffle(shuffled["issues"])
            rng.shuffle(shuffled["milestones"])
            self.assertEqual(gr.render(gr.Model(shuffled)), first)

    def test_untrusted_text_is_neutralised(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, "", title="a | b <script>x</script> `code`\nline")])
        text = gr.render(gr.Model(data))
        self.assertNotIn("<script>", text)
        self.assertIn("a \\| b &lt;script&gt;", text)

    def test_titles_failing_public_tree_rules_are_withheld(self):
        data = snapshot([milestone(1, "v0.3.3")],
                        [issue(1, 1, "", title="flagged title"), issue(2, 1, "", title="fine title")])
        original = gr._public_tree_findings
        gr._public_tree_findings = lambda text: ["finding"] if "flagged" in text else []
        try:
            text = gr.render(gr.Model(data))
        finally:
            gr._public_tree_findings = original
        self.assertIn("- #1 " + gr.WITHHELD, text)
        self.assertIn("- #2 fine title", text)
        self.assertNotIn("flagged title", text)

    def test_no_timestamps(self):
        text = gr.render(gr.Model(standard()))
        self.assertNotRegex(text, r"\b20\d\d-\d\d-\d\d")


class CheckTests(unittest.TestCase):
    def run_main(self, *args):
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            code = gr.main(list(args))
        return code, stderr.getvalue()

    def test_generate_then_check_passes_and_stale_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            snap = root / "snap.json"
            snap.write_text(json.dumps(standard()), encoding="utf-8")
            out = root / "docs" / "roadmap-generated.md"
            self.assertEqual(self.run_main("--snapshot", str(snap), "--output", str(out))[0], 0)
            self.assertTrue(out.exists())
            self.assertEqual(self.run_main("--snapshot", str(snap), "--output", str(out), "--check")[0], 0)

            out.write_text(out.read_text(encoding="utf-8") + "extra\n", encoding="utf-8")
            code, message = self.run_main("--snapshot", str(snap), "--output", str(out), "--check")
            self.assertEqual(code, 1)
            self.assertIn("out of date", message)

            changed = standard()
            changed["issues"].append(issue(60, 2, "Depends on #50"))
            snap.write_text(json.dumps(changed), encoding="utf-8")
            self.assertEqual(self.run_main("--snapshot", str(snap), "--output", str(out), "--check")[0], 1)

    def test_check_fails_when_output_missing_and_does_not_create_it(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            snap = root / "snap.json"
            snap.write_text(json.dumps(standard()), encoding="utf-8")
            out = root / "missing.md"
            self.assertEqual(self.run_main("--snapshot", str(snap), "--output", str(out), "--check")[0], 1)
            self.assertFalse(out.exists())

    def test_bad_snapshot_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            snap = Path(directory) / "snap.json"
            snap.write_text("[]", encoding="utf-8")
            with self.assertRaises(SystemExit):
                gr.main(["--snapshot", str(snap), "--output", str(Path(directory) / "o.md")])


if __name__ == "__main__":
    unittest.main()
