"""Offline regressions for the read-only checklist cross-reference report."""

import copy
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import os
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit


ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent


def load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# The synthetic GitHub client is the one the devel issue sync tests already use.
sync_tests = load("test_devel_issue_sync")
xref = load("checklist_xref")
ApiError = xref.sync.ApiError

MILESTONE = {"number": 10, "title": "v0.3.2"}
MERGED = "2026-12-01T10:00:00Z"


def tracking(number, body, title="Tracking issue", milestone=MILESTONE):
    return {"number": number, "title": title, "body": body, "state": "open", "milestone": milestone}


def merged_pr(base="devel"):
    return {"state": "closed", "merged_at": MERGED, "base": {"ref": base}}


class XrefApi(sync_tests.FakeApi):
    """Read-only fake: milestone listing, issue lookups and pull lookups."""

    def __init__(self, listing, references=None, failures=None):
        super().__init__(issues={}, failures=failures, pulls={})
        self.listing = listing
        # number -> ("issue", state, state_reason) | ("pull", state, pull body)
        self.references = {} if references is None else references

    def request(self, method, path, data=None):
        self.calls.append((method, path, copy.deepcopy(data)))
        if method != "GET":
            raise AssertionError(f"checklist report must be read-only, saw {method} {path}")
        if (method, path) in self.failures:
            raise self.failures[method, path]
        if path.startswith("/issues?"):
            query = parse_qs(urlsplit(path).query)
            page, per_page = int(query["page"][0]), int(query["per_page"][0])
            assert query["state"] == ["open"]
            wanted = query["milestone"][0]
            listed = [item for item in self.listing
                      if wanted == "*" and item.get("milestone") is not None
                      or item.get("milestone") and str(item["milestone"]["number"]) == wanted]
            return copy.deepcopy(listed[(page - 1) * per_page:page * per_page])
        number = int(path.rsplit("/", 1)[1])
        if number not in self.references:
            raise ApiError(f"GET {path} failed: HTTP Error 404: Not Found")
        kind, state, extra = self.references[number]
        if path.startswith("/issues/"):
            issue = {"number": number, "state": state}
            if kind == "pull":
                issue["pull_request"] = {"url": f"https://example.invalid/pulls/{number}"}
            elif extra:
                issue["state_reason"] = extra
            return issue
        if path.startswith("/pulls/") and kind == "pull":
            return {"number": number, **copy.deepcopy(extra)}
        raise AssertionError(f"unexpected lookup {path}")

    def paths(self):
        return [path for _, path in ((method, path) for method, path, _ in self.calls)]

    def lookups(self):
        return [path for path in self.paths() if not path.startswith("/issues?")]


def budgeted(api):
    budget = xref.sync.RequestBudget(api)
    budget.remaining = xref.MAX_REQUESTS
    return budget


def scan(api, milestone="10"):
    return xref.scan(budgeted(api), milestone)


class ItemParsingTests(unittest.TestCase):
    def test_only_unticked_items_are_returned(self):
        body = ("- [ ] open #1\n- [x] done #2\n- [X] also done #3\n* [ ] star #4\n+ [ ] plus #5\n"
                "1. [ ] ordered #6\n  - [ ] nested #7\n> - [ ] quoted #8\n- [ ]\n- [] no space #9\n"
                "- not a checkbox #10\n[ ] bare #11\n")
        self.assertEqual([text for text in xref.unticked_items(body)],
                         ["open #1", "star #4", "plus #5", "ordered #6", "nested #7", "quoted #8"])

    def test_code_and_fences_are_masked(self):
        body = "- [ ] `#1` literal\n```\n- [ ] fenced #2\n```\n- [ ] real #3\n"
        self.assertEqual(xref.unticked_items(body), ["\0 literal", "real #3"])

    def test_references_ignore_cross_repository_urls_words_and_duplicates(self):
        text = "see #5, #5 and other/repo#6; https://example.invalid/x#7; word#8; #0; (#9) #10."
        self.assertEqual(xref.item_references(text), [5, 9, 10])

    def test_crlf_bodies_and_empty_bodies(self):
        self.assertEqual(xref.unticked_items("- [ ] one #1\r\n- [ ] two #2\r\n"), ["one #1", "two #2"])
        self.assertEqual(xref.unticked_items(""), [])


class ScanTests(unittest.TestCase):
    def test_flags_an_unticked_item_whose_pull_request_merged_into_devel(self):
        api = XrefApi([tracking(1169, "- [ ] wave one lands in #200\n")],
                      {200: ("pull", "closed", merged_pr())})
        report = scan(api)
        self.assertEqual(len(report.findings), 1)
        finding = report.findings[0]
        self.assertEqual((finding.issue, finding.text), (1169, "wave one lands in #200"))
        self.assertEqual(finding.landed, ((200, "merged PR"),))
        self.assertEqual(finding.pending, ())
        self.assertTrue(finding.complete)
        # One listing page, then one issue read and one pull read for the single reference.
        self.assertEqual(len(api.calls), 3)

    def test_ticked_items_cost_nothing_and_are_ignored(self):
        api = XrefApi([tracking(1, "- [x] done in #200\n- [X] done in #201\n")],
                      {200: ("pull", "closed", merged_pr()), 201: ("pull", "closed", merged_pr())})
        report = scan(api)
        self.assertEqual(report.findings, ())
        self.assertEqual(report.unticked, 0)
        self.assertEqual(api.lookups(), [])

    def test_open_pull_requests_and_open_issues_are_ignored(self):
        api = XrefApi([tracking(1, "- [ ] pending in #200\n- [ ] waits for #201\n")],
                      {200: ("pull", "open", {}), 201: ("issue", "open", None)})
        report = scan(api)
        self.assertEqual(report.findings, ())
        self.assertEqual(report.unticked, 2)
        self.assertEqual(api.lookups(), ["/issues/200", "/issues/201"])

    def test_closed_unmerged_and_other_base_pull_requests_are_not_landed(self):
        api = XrefApi([tracking(1, "- [ ] abandoned #200\n- [ ] stacked #201\n- [ ] merged to main #202\n")], {
            200: ("pull", "closed", {"state": "closed", "merged_at": None, "base": {"ref": "devel"}}),
            201: ("pull", "closed", merged_pr("feature/stack")),
            202: ("pull", "closed", merged_pr("main")),
        })
        self.assertEqual(scan(api).findings, ())

    def test_closed_issue_references_are_flagged_with_their_reason(self):
        api = XrefApi([tracking(1, "- [ ] #300 fixed\n- [ ] #301 dropped\n")], {
            300: ("issue", "closed", "completed"), 301: ("issue", "closed", "not_planned")})
        findings = scan(api).findings
        self.assertEqual([item.landed for item in findings],
                         [((300, "closed issue"),), ((301, "closed issue (not planned)"),)])
        self.assertEqual(api.lookups(), ["/issues/300", "/issues/301"])

    def test_pull_request_referenced_twice_is_looked_up_once_and_reported_per_item(self):
        api = XrefApi([tracking(1, "- [ ] first #200 and again #200\n- [ ] second #200\n"),
                       tracking(2, "- [ ] third #200\n")],
                      {200: ("pull", "closed", merged_pr())})
        report = scan(api)
        self.assertEqual([(item.issue, item.text) for item in report.findings],
                         [(1, "first #200 and again #200"), (1, "second #200"), (2, "third #200")])
        self.assertEqual(api.lookups(), ["/issues/200", "/pulls/200"])
        self.assertEqual(report.references, 1)

    def test_item_with_landed_and_pending_references_is_partial(self):
        api = XrefApi([tracking(1, "- [ ] both #200 #201\n- [ ] mixed #200 #202\n")],
                      {200: ("pull", "closed", merged_pr()), 201: ("pull", "closed", merged_pr()),
                       202: ("issue", "open", None)})
        both, mixed = scan(api).findings
        self.assertTrue(both.complete)
        self.assertFalse(mixed.complete)
        self.assertEqual(mixed.landed, ((200, "merged PR"),))
        self.assertEqual(mixed.pending, ((202, "open"),))

    def test_self_references_pull_requests_and_masked_references_are_skipped(self):
        listing = [tracking(1, "- [ ] this tracker #1\n- [ ] `#200` in code\n- [ ] no reference\n"),
                   dict(tracking(2, "- [ ] pull request checklist #200\n"), pull_request={"url": "x"})]
        api = XrefApi(listing, {200: ("pull", "closed", merged_pr())})
        report = scan(api)
        self.assertEqual(report.findings, ())
        self.assertEqual(report.scanned, 1)
        self.assertEqual(api.lookups(), [])

    def test_unresolvable_reference_is_reported_without_aborting(self):
        api = XrefApi([tracking(1, "- [ ] missing #999\n- [ ] done #200\n")],
                      {200: ("pull", "closed", merged_pr())})
        report = scan(api)
        self.assertEqual([item.landed for item in report.findings], [((200, "merged PR"),)])
        self.assertEqual(report.unresolved, (999,))

    def test_milestone_filter_and_wildcard(self):
        other = {"number": 11, "title": "v0.3.3"}
        listing = [tracking(1, "- [ ] a #200\n"), tracking(2, "- [ ] b #200\n", milestone=other),
                   tracking(3, "- [ ] c #200\n", milestone=None)]
        references = {200: ("pull", "closed", merged_pr())}
        self.assertEqual([item.issue for item in scan(XrefApi(listing, references), "10").findings], [1])
        self.assertEqual([item.issue for item in scan(XrefApi(listing, references), "*").findings], [1, 2])

    def test_listing_paginates_and_names_the_milestone_query(self):
        listing = [tracking(number, "no checklist") for number in range(1, 151)]
        api = XrefApi(listing)
        report = scan(api)
        self.assertEqual(report.scanned, 150)
        self.assertEqual(api.paths(), [
            "/issues?state=open&milestone=10&sort=created&direction=asc&per_page=100&page=1",
            "/issues?state=open&milestone=10&sort=created&direction=asc&per_page=100&page=2"])

    def test_listing_page_cap_and_malformed_entries_fail_the_scan(self):
        full = [tracking(number, "") for number in range(1, 101)]
        with patch.object(xref, "MAX_LIST_PAGES", 1):
            with self.assertRaisesRegex(ApiError, "pagination cap"):
                scan(XrefApi(full))
        with self.assertRaisesRegex(ValueError, "issue list entry"):
            scan(XrefApi([{"number": "7", "title": "bad", "body": "", "milestone": MILESTONE}]))

    def test_listing_failure_propagates(self):
        path = "/issues?state=open&milestone=10&sort=created&direction=asc&per_page=100&page=1"
        api = XrefApi([], failures={("GET", path): ApiError("boom")})
        with self.assertRaises(ApiError):
            scan(api)


class RequestBoundTests(unittest.TestCase):
    def many(self, count):
        body = "\n".join(f"- [ ] item #{number}" for number in range(1000, 1000 + count))
        references = {number: ("pull", "closed", merged_pr()) for number in range(1000, 1000 + count)}
        return XrefApi([tracking(1, body)], references)

    def test_distinct_references_are_capped_and_the_report_says_so(self):
        with patch.object(xref, "MAX_REFS", 5):
            api = self.many(12)
            report = scan(api)
        self.assertTrue(report.truncated)
        self.assertEqual(report.references, 5)
        self.assertEqual(len(report.findings), 5)
        self.assertLessEqual(len(api.calls), 1 + 2 * 5)

    def test_request_budget_is_never_exceeded_and_stops_before_a_half_lookup(self):
        api = self.many(12)
        budget = xref.sync.RequestBudget(api)
        budget.remaining = 6
        report = xref.scan(budget, "10")
        self.assertTrue(report.truncated)
        self.assertEqual(len(api.calls), 5)
        self.assertEqual(budget.remaining, 1)
        self.assertEqual(len(report.findings), 2)

    def test_budget_fits_inside_the_shared_issue_sync_budget_and_worst_case_is_bounded(self):
        self.assertLessEqual(xref.MAX_REQUESTS, xref.sync.MAX_REQUESTS // 2)
        self.assertGreaterEqual(xref.MAX_REQUESTS, xref.MAX_LIST_PAGES + 2 * xref.MAX_REFS)

    def test_default_cap_bounds_requests_for_a_large_milestone(self):
        api = self.many(xref.MAX_REFS + 50)
        report = scan(api)
        self.assertTrue(report.truncated)
        self.assertLessEqual(len(api.calls), xref.MAX_REQUESTS)
        self.assertEqual(report.references, xref.MAX_REFS)

    def test_only_get_requests_are_ever_made(self):
        api = self.many(3)
        scan(api)
        self.assertTrue(all(method == "GET" for method, _, _ in api.calls))
        source = (HERE / "checklist_xref.py").read_text(encoding="utf-8")
        for method in ("POST", "PATCH", "PUT", "DELETE"):
            self.assertNotIn(f'"{method}"', source)


class ReportTests(unittest.TestCase):
    def report(self, listing, references):
        return scan(XrefApi(listing, references))

    def test_render_lists_ready_and_partial_items_and_escapes_markdown(self):
        report = self.report(
            [tracking(7, "- [ ] pipe | and <b> #200\n- [ ] mixed #200 #201\n", title="Epic | one"),
             tracking(8, "- [ ] ok #200\n")],
            {200: ("pull", "closed", merged_pr()), 201: ("issue", "open", None)})
        text = xref.render(report, "10")
        self.assertIn("Checklist cross-reference", text)
        self.assertIn("2 open issues scanned", text)
        self.assertIn("3 unticked items flagged", text)
        self.assertIn("pipe \\| and &lt;b&gt; #200", text)
        self.assertIn("Epic \\| one", text)
        self.assertIn("| #7 |", text)
        self.assertIn("all references landed", text)
        self.assertIn("some references landed", text)
        self.assertIn("#200 merged PR", text)
        self.assertIn("#201 open", text)

    def test_render_without_findings_and_with_warnings(self):
        text = xref.render(self.report([tracking(1, "- [x] done #200\n")], {}), "*")
        self.assertIn("No unticked checklist item references landed work.", text)
        report = xref.scan(budgeted(XrefApi([tracking(1, "- [ ] x #5\n- [ ] y #6\n")], {5: ("issue", "open", None)})), "10")
        rendered = xref.render(report, "10")
        self.assertIn("unresolved references: #6", rendered)

    def test_long_item_text_is_truncated(self):
        report = self.report([tracking(1, "- [ ] " + "x" * 500 + " #200\n")],
                             {200: ("pull", "closed", merged_pr())})
        row = [line for line in xref.render(report, "10").splitlines() if line.startswith("| #1 |")][0]
        self.assertLess(len(row), 400)
        self.assertIn("...", row)


class MainTests(unittest.TestCase):
    def run_main(self, api, argv=(), environment=None, summary=None):
        values = {"GITHUB_REPOSITORY": "owner/repository", "GITHUB_TOKEN": "token"}
        if summary is not None:
            values["GITHUB_STEP_SUMMARY"] = summary
        values.update(environment or {})
        output, errors = io.StringIO(), io.StringIO()
        with patch.dict(os.environ, values, clear=True), patch.object(
                xref.sync, "GitHubApi", return_value=api) as client, redirect_stdout(output), redirect_stderr(errors):
            code = xref.main(list(argv))
        return code, output.getvalue(), errors.getvalue(), client

    def test_findings_are_warn_only_and_written_to_the_step_summary(self):
        api = XrefApi([tracking(1, "- [ ] landed #200\n")], {200: ("pull", "closed", merged_pr())})
        with tempfile.TemporaryDirectory() as directory:
            summary = os.path.join(directory, "summary.md")
            code, output, errors, client = self.run_main(api, ["--milestone", "10"], summary=summary)
            written = Path(summary).read_text(encoding="utf-8")
        self.assertEqual(code, 0)
        self.assertEqual(errors, "")
        client.assert_called_once_with("owner/repository", "token")
        self.assertIn("landed #200", written)
        self.assertEqual(written.strip(), output.split("::warning", 1)[0].strip())
        self.assertRegex(output, r"::warning title=Checklist drift::1 unticked checklist item")

    def test_clean_run_emits_no_warning_annotation(self):
        code, output, _, _ = self.run_main(XrefApi([tracking(1, "- [x] done #1\n")]))
        self.assertEqual(code, 0)
        self.assertNotIn("::warning", output)

    def test_listing_failure_is_an_error_but_not_a_write(self):
        path = "/issues?state=open&milestone=*&sort=created&direction=asc&per_page=100&page=1"
        api = XrefApi([], failures={("GET", path): ApiError("boom")})
        code, _, errors, _ = self.run_main(api)
        self.assertEqual(code, 1)
        self.assertIn("ERROR checklist cross-reference", errors)

    def test_invalid_inputs_are_refused_before_any_request(self):
        api = XrefApi([])
        for argv, environment in ((["--milestone", "0"], None), (["--milestone", "v0.3.2"], None),
                                  ([], {"GITHUB_REPOSITORY": "not a repository"}), ([], {"GITHUB_TOKEN": ""})):
            with self.subTest(argv=argv, environment=environment):
                try:
                    code, _, errors, _ = self.run_main(api, argv, environment)
                except SystemExit as error:
                    code = error.code
                self.assertNotEqual(code, 0)
        self.assertEqual(api.calls, [])


class WiringTests(unittest.TestCase):
    def test_registration_reaches_standalone_and_ctest_on_all_platforms(self):
        spec = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(paths)
        suite = "tools/ci/test_checklist_xref.py"
        self.assertEqual(paths.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "tools/ci/checklist_xref.py", ".github/workflows/checklist-xref.yml"):
            self.assertTrue(paths.needs_python(path))
            self.assertTrue(paths.needs_cpp(path))
        self.assertIn("tools/ci/checklist_xref.py", paths.PYTHON_MODULES)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME ChecklistXrefContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    "${CMAKE_SOURCE_DIR}/' + suite + '")', cmake)

    def test_tool_loads_the_sync_client_by_path_and_does_not_redefine_it(self):
        source = (HERE / "checklist_xref.py").read_text(encoding="utf-8")
        self.assertIn('Path(__file__).with_name("devel_issue_sync.py")', source)
        for name in ("class GitHubApi", "class RequestBudget", "urlopen", "build_opener"):
            self.assertNotIn(name, source)
        self.assertIsNotNone(re.search(r"sync\.GitHubApi\(", source))


if __name__ == "__main__":
    unittest.main()
