"""Offline regressions for the read-only checklist cross-reference report."""

import copy
import html
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import MagicMock, patch
from urllib.error import HTTPError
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

MILESTONE = {"number": 10, "title": "v0.3.2", "state": "open"}
MERGED = "2026-12-01T10:00:00Z"


def tracking(number, body, title="Tracking issue", milestone=MILESTONE, state="open"):
    return {"number": number, "title": title, "body": body, "state": state, "milestone": milestone}


def merged_pr(base="devel"):
    return {"state": "closed", "merged_at": MERGED, "base": {"ref": base}}


class XrefApi(sync_tests.FakeApi):
    """Read-only fake: milestone listing, issue lookups and pull lookups."""

    def __init__(self, listing, references=None, failures=None, after_page=None):
        super().__init__(issues={}, failures=failures, pulls={})
        self.listing = listing
        # Called after each issue listing page is served, to change the repository mid-scan.
        self.after_page = after_page
        # number -> ("issue", state, state_reason) | ("pull", state, pull body)
        self.references = {} if references is None else references

    def request(self, method, path, data=None):
        self.calls.append((method, path, copy.deepcopy(data)))
        if method != "GET":
            raise AssertionError(f"checklist report must be read-only, saw {method} {path}")
        if (method, path) in self.failures:
            raise self.failures[method, path]
        if path.startswith("/milestones?"):
            query = parse_qs(urlsplit(path).query)
            milestones = {item["milestone"]["number"]: item["milestone"]
                          for item in self.listing if item.get("milestone")}
            page = int(query.get("page", ["1"])[0])
            per_page = int(query["per_page"][0])
            listed = [milestone for milestone in milestones.values()
                      if query["state"][0] in ("all", milestone["state"])]
            return copy.deepcopy(listed[(page - 1) * per_page:page * per_page])
        if path.startswith("/issues?"):
            query = parse_qs(urlsplit(path).query)
            page, per_page = int(query["page"][0]), int(query["per_page"][0])
            assert query["sort"] == ["created"] and query["direction"] == ["asc"]
            wanted = query["milestone"][0]
            # GitHub's "*" matches an issue in any milestone, open or closed.
            listed = [item for item in self.listing
                      if query["state"][0] in ("all", item["state"])
                      and (wanted == "*" and item.get("milestone") is not None
                           or item.get("milestone") and str(item["milestone"]["number"]) == wanted)]
            served = copy.deepcopy(listed[(page - 1) * per_page:page * per_page])
            if self.after_page is not None:
                self.after_page(page)
            return served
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
        return [path for path in self.paths() if not path.startswith(("/issues?", "/milestones?"))]


class Quota:
    def __init__(self, remaining):
        self.remaining = remaining


class MeteredApi(XrefApi):
    """XrefApi that spends one unit of a shared quota per request, as the API headers would report."""

    def __init__(self, listing, references=None, left=None):
        super().__init__(listing, references)
        self.quota = Quota(left)

    def request(self, method, path, data=None):
        result = super().request(method, path, data)
        if self.quota.remaining is not None:
            self.quota.remaining -= 1
        return result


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

    def test_continuation_lines_belong_to_their_task_item(self):
        body = ("- [ ] first #200\n  and #201\n"
                "- [ ] lazy #202\nstill the paragraph #203\n"
                "> - [ ] quoted #204\n>   and #205\n"
                "1. [ ] ordered #206\n   and #207\n"
                "- [ ] stops at blank #208\n\n  later paragraph #209\n"
                "- [ ] stops at next bullet #210\n- plain bullet #211\n"
                "- [ ] stops at heading #212\n# Heading #213\n"
                "- [ ] parent #214\n  - [ ] nested #215\n")
        self.assertEqual(xref.unticked_items(body), [
            "first #200 and #201", "lazy #202 still the paragraph #203", "quoted #204 and #205",
            "ordered #206 and #207", "stops at blank #208", "stops at next bullet #210",
            "stops at heading #212", "parent #214", "nested #215"])

    def test_continuation_keeps_code_masking_and_fences_end_the_paragraph(self):
        body = ("- [ ] first line #1\n  `#2` and #3\n"
                "- [ ] fenced #4\n  ```\n  #5\n  ```\n  indented after fence #6\n"
                "- [ ] fence ends it #7\n  ```\n  #8\n  ```\nunindented after fence #9\n"
                "- [ ] crlf #8\r\n  and #9\r\n")
        self.assertEqual(xref.unticked_items(body), [
            "first line #1 \0 and #3", "fenced #4 indented after fence #6", "fence ends it #7",
            "crlf #8 and #9"])


class ScanTests(unittest.TestCase):
    def test_reference_on_a_continuation_line_keeps_the_item_partial(self):
        api = XrefApi([tracking(1, "- [ ] ship #200\n  and #201\n")],
                      {200: ("pull", "closed", merged_pr()), 201: ("issue", "open", None)})
        (finding,) = scan(api).findings
        self.assertEqual(finding.text, "ship #200 and #201")
        self.assertFalse(finding.complete)
        self.assertEqual((finding.landed, finding.pending), (((200, "merged PR"),), ((201, "open"),)))
        self.assertEqual(api.lookups(), ["/issues/200", "/pulls/200", "/issues/201"])

    def test_wildcard_skips_closed_milestones_and_their_references(self):
        closed = {"number": 3, "title": "v0.3.0", "state": "closed"}
        listing = [tracking(1, "- [ ] old #200\n", milestone=closed), tracking(2, "- [ ] now #201\n")]
        api = XrefApi(listing, {200: ("pull", "closed", merged_pr()), 201: ("pull", "closed", merged_pr())})
        report = scan(api, "*")
        self.assertEqual([item.issue for item in report.findings], [2])
        self.assertEqual(report.scanned, 1)
        self.assertEqual(api.lookups(), ["/issues/201", "/pulls/201"])

    def test_closed_milestone_trackers_do_not_consume_the_request_cap(self):
        closed = {"number": 3, "title": "v0.3.0", "state": "closed"}
        old_body = "\n".join(f"- [ ] old #{number}" for number in range(500, 520))
        listing = [tracking(1, old_body, milestone=closed), tracking(2, "- [ ] now #201\n")]
        references = {number: ("issue", "open", None) for number in range(500, 520)}
        references[201] = ("pull", "closed", merged_pr())
        budget = xref.sync.RequestBudget(XrefApi(listing, references))
        budget.remaining = 5
        report = xref.scan(budget, "*")
        self.assertFalse(report.truncated)
        self.assertEqual([item.issue for item in report.findings], [2])

    def test_pagination_cannot_skip_open_issues_when_one_closes_mid_scan(self):
        listing = [tracking(number, "") for number in range(1, 151)]
        listing[100] = tracking(101, "- [ ] on page two #200\n")

        def close_one_on_page_one(page):
            if page == 1:
                listing[4]["state"] = "closed"

        api = XrefApi(listing, {200: ("pull", "closed", merged_pr())}, after_page=close_one_on_page_one)
        report = scan(api)
        self.assertEqual([item.issue for item in report.findings], [101])
        self.assertEqual(report.scanned, 150)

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

    def test_closed_issue_references_are_flagged_as_landed(self):
        api = XrefApi([tracking(1, "- [ ] #300 fixed\n")], {300: ("issue", "closed", "completed")})
        findings = scan(api).findings
        self.assertEqual([item.landed for item in findings], [((300, "closed issue"),)])
        self.assertEqual(api.lookups(), ["/issues/300"])

    def test_issue_closed_as_not_planned_needs_review_and_is_not_landed(self):
        api = XrefApi([tracking(1, "- [ ] #301 dropped\n- [ ] both #300 #301\n")], {
            300: ("issue", "closed", "completed"), 301: ("issue", "closed", "not_planned")})
        dropped, both = scan(api).findings
        self.assertEqual((dropped.landed, dropped.review, dropped.pending),
                         ((), ((301, "closed as not planned"),), ()))
        self.assertFalse(dropped.complete)
        self.assertEqual(both.landed, ((300, "closed issue"),))
        self.assertEqual(both.review, ((301, "closed as not planned"),))
        self.assertFalse(both.complete)
        text = xref.render(scan(XrefApi([tracking(1, "- [ ] #301 dropped\n")],
                                        {301: ("issue", "closed", "not_planned")})), "10")
        row = [line for line in text.splitlines() if line.startswith("| #1 |")][0]
        self.assertIn("needs review", row)
        self.assertNotIn("all references landed", row)
        self.assertNotIn("some references landed", row)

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
        other = {"number": 11, "title": "v0.3.3", "state": "open"}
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
            "/issues?state=all&milestone=10&sort=created&direction=asc&per_page=100&page=1",
            "/issues?state=all&milestone=10&sort=created&direction=asc&per_page=100&page=2"])

    def test_wildcard_lists_the_open_milestones_then_scans_each_explicitly(self):
        other = {"number": 11, "title": "v0.3.3", "state": "open"}
        api = XrefApi([tracking(1, "no checklist"), tracking(2, "no checklist", milestone=other)])
        scan(api, "*")
        self.assertEqual(api.paths(), [
            "/milestones?state=open&per_page=100&page=1",
            "/issues?state=all&milestone=10&sort=created&direction=asc&per_page=100&page=1",
            "/issues?state=all&milestone=11&sort=created&direction=asc&per_page=100&page=1"])

    def test_listing_page_cap_and_malformed_entries_fail_the_scan(self):
        full = [tracking(number, "") for number in range(1, 101)]
        with patch.object(xref, "MAX_LIST_PAGES", 1):
            with self.assertRaisesRegex(ApiError, "pagination cap"):
                scan(XrefApi(full))
        with self.assertRaisesRegex(ValueError, "issue list entry"):
            scan(XrefApi([{"number": "7", "title": "bad", "body": "", "state": "open", "milestone": MILESTONE}]))
        with self.assertRaisesRegex(ValueError, "invalid state"):
            scan(XrefApi([dict(tracking(7, ""), state="merged")]))

    def test_listing_failure_propagates(self):
        path = "/issues?state=all&milestone=10&sort=created&direction=asc&per_page=100&page=1"
        api = XrefApi([], failures={("GET", path): ApiError("boom")})
        with self.assertRaises(ApiError):
            scan(api)
        api = XrefApi([], failures={("GET", "/milestones?state=open&per_page=100&page=1"): ApiError("boom")})
        with self.assertRaises(ApiError):
            scan(api, "*")


class ReviewFollowupTests(unittest.TestCase):
    def test_http_error_updates_quota_and_propagates_unchanged(self):
        opener = MagicMock()
        meter = xref.QuotaMeter(opener)
        for headers, expected in (({"X-RateLimit-Remaining": "12"}, 12), ({}, None),
                                  ({"X-RateLimit-Remaining": "invalid"}, None),
                                  ({"X-RateLimit-Remaining": "-1"}, None),
                                  ({"X-RateLimit-Remaining": "\u00b2"}, None), (None, None)):
            with self.subTest(headers=headers):
                meter.remaining = 999
                error = HTTPError("https://example.invalid", 404, "Not Found", headers, None)
                opener.open.side_effect = error
                with self.assertRaises(HTTPError) as caught:
                    meter.open("request", timeout=5)  # short-wait: the value is only forwarded to a fake opener; nothing waits
                self.assertIs(caught.exception, error)
                self.assertEqual(meter.remaining, expected)
                opener.open.assert_called_with("request", timeout=5)

    def test_http_error_low_quota_stops_scan_before_another_lookup(self):
        def response(payload):
            result = MagicMock()
            result.__enter__.return_value = result
            result.headers = {"X-RateLimit-Remaining": "999"}
            result.read1 = io.BytesIO(json.dumps(payload).encode()).read
            return result

        api = xref.sync.GitHubApi("owner/repository", "token")
        error = HTTPError(api.root + "/issues/200", 404, "Not Found",
                          {"X-RateLimit-Remaining": "12"}, io.BytesIO())
        opener = MagicMock()
        opener.open.side_effect = [response([tracking(1, "- [ ] missing #200 #201\n")]),
                                   error, response({"number": 201, "state": "open"})]
        api.opener = meter = xref.QuotaMeter(opener)
        budget = budgeted(api)
        budget.quota = meter
        report = xref.scan(budget, "10")
        self.assertEqual(report.stops, ("quota",))
        self.assertTrue(report.truncated)
        self.assertEqual(report.unresolved, (200,))
        self.assertEqual(opener.open.call_count, 2)
        self.assertEqual(meter.remaining, 12)
        self.assertTrue(error.fp.closed)

    def test_quoted_blank_line_ends_item(self):
        self.assertEqual(xref.unticked_items("> - [ ] unfinished\n>\n> See #200"), ["unfinished"])

    def test_inline_only_continuation_keeps_lazy_reference_but_fence_does_not(self):
        body = "- [ ] first #1\n  `code`\nlazy #200\n"
        self.assertEqual(xref.unticked_items(body), ["first #1 \0 lazy #200"])
        fenced = "- [ ] first #1\n  ```\n  code\n  ```\nlazy #200\n"
        self.assertEqual(xref.unticked_items(fenced), ["first #1"])
        report = scan(XrefApi([tracking(2, body)],
                             {1: ("issue", "closed", None), 200: ("issue", "open", None)}))
        self.assertFalse(report.findings[0].complete)
        self.assertEqual(report.findings[0].pending, ((200, "open"),))
        self.assertNotIn("\x01", xref.render(report, "10"))
        self.assertNotIn("\x01", xref.cell(report.findings[0].text))
        self.assertEqual(xref.cell("literal \x01"), "literal \ufffd")
        self.assertEqual(xref.unticked_items("- [ ] literal \x01 #1\n"), ["literal \ufffd #1"])

    def test_indented_examples_at_document_start_and_after_blank_are_not_items(self):
        for prefix in ("", "paragraph\n\n", "# Heading\n", "---\n", "```\n```\n"):
            for indent in ("    ", "\t"):
                with self.subTest(prefix=prefix, indent=indent):
                    self.assertEqual(xref.unticked_items(prefix + indent + "- [ ] example #200\n"), [])

    def test_indented_examples_use_list_container_offsets(self):
        for parent, code_indent, nested_indent in (("- parent", 6, 4), ("1. parent", 7, 5),
                                                    ("123. parent", 9, 7), ("-", 6, 4),
                                                    ("-     parent", 6, 4), ("-   parent", 8, 6)):
            with self.subTest(parent=parent):
                code = parent + "\n\n" + " " * code_indent + "- [ ] example #200\n"
                self.assertEqual(xref.unticked_items(code), [])
                nested = parent + "\n\n" + " " * nested_indent + "- [ ] nested #201\n"
                self.assertEqual(xref.unticked_items(nested), ["nested #201"])
        self.assertEqual(xref.unticked_items("- a\n  - b\n\n        - [ ] code #200\n"
                                            "    - [ ] nested #201\n"), ["nested #201"])
        self.assertEqual(xref.unticked_items("- parent\n    # Heading\n      - [ ] code #200\n"), [])
        self.assertEqual(xref.unticked_items("- parent\n    ---\n      - [ ] code #200\n"), [])

    def test_list_padding_over_four_spaces_makes_indented_code_not_a_task(self):
        for body in ("-     [ ] example #200\n", "+     [ ] example #200\n", "1.     [ ] example #200\n",
                     "12)      [ ] example #200\n", "-\t\t[ ] example #200\n", "-" + " " * 40 + "[ ] example #200\n",
                     "  -     [ ] example #200\n", "> -     [ ] example #200\n",
                     "- parent\n  -     [ ] example #200\n", "1. parent\n   1.     [ ] example #200\n",
                     "-     [ ] example #200\n  lazy #201\n"):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [])
        self.assertEqual(xref.unticked_items("-     [ ] example #200\n- [ ] real #201\n"), ["real #201"])
        self.assertEqual(xref.unticked_items("-     [ ] example #200\n\n- [ ] real #201\n"), ["real #201"])

    def test_list_padding_up_to_four_spaces_stays_a_task(self):
        for body, text in (("- [ ] a #200", "a #200"), ("-  [ ] a #200", "a #200"),
                           ("-   [ ] a #200", "a #200"), ("-    [ ] a #200", "a #200"),
                           ("-\t[ ] a #200", "a #200"), ("1.    [ ] a #200", "a #200"),
                           ("> -    [ ] a #200", "a #200"), ("- parent\n  -    [ ] a #200", "a #200")):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [text])

    def test_indented_code_checkbox_references_cost_no_lookup(self):
        api = XrefApi([tracking(1, "-     [ ] example #200\n\n- [ ] real #201\n")],
                      {200: ("issue", "closed", None), 201: ("issue", "closed", None)})
        report = scan(api)
        self.assertEqual(api.lookups(), ["/issues/201"])
        self.assertEqual(report.unticked, 1)
        self.assertEqual([finding.text for finding in report.findings], ["real #201"])

    def test_indented_examples_inside_quotes_are_not_items(self):
        for body in (">     - [ ] ex #200\n", "> >     - [ ] ex #200\n",
                     "> - parent\n>\n>       - [ ] ex #200\n"):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [])
        self.assertEqual(xref.unticked_items("> - parent\n>\n>     - [ ] nested #201\n"), ["nested #201"])

    def test_indented_paragraph_continuation_cannot_start_an_item(self):
        for body in ("paragraph\n    - [ ] text #5\n", "- a\n      - [ ] x #5\n",
                     "> paragraph\n>     - [ ] text #5\n"):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [])
        # The indentation still belongs to a paragraph, so its visible reference
        # continues a preceding task rather than disappearing as code.
        self.assertEqual(xref.unticked_items("- [ ] first #1\n      - [ ] text #5\n"),
                         ["first #1 - [ ] text #5"])

    def test_indented_code_masks_multiple_lines_blanks_and_container_exit(self):
        body = ("    - [ ] example #200\n    continued #201\n\n    - [ ] more #202\n"
                "\n- [ ] real #203\n  - [ ] nested #204\n")
        self.assertEqual(xref.unticked_items(body), ["real #203", "nested #204"])
        self.assertEqual(xref.unticked_items("- parent\n\n      - [ ] code #200\n\n"
                                            "      - [ ] more #201\n- [ ] real #202\n"), ["real #202"])

    def test_indented_example_references_cost_no_lookup(self):
        api = XrefApi([tracking(1, "    - [ ] example #200\n\n- [ ] real #201\n")],
                      {200: ("issue", "closed", None), 201: ("issue", "closed", None)})
        report = scan(api)
        self.assertEqual(api.lookups(), ["/issues/201"])
        self.assertEqual(report.unticked, 1)
        self.assertEqual([finding.text for finding in report.findings], ["real #201"])

    def test_quote_depth_decrease_is_lazy_and_same_depth_continues(self):
        self.assertEqual(xref.unticked_items("> - [ ] quoted item \x231\nplain text #200\n"),
                         ["quoted item \x231 plain text #200"])
        self.assertEqual(xref.unticked_items("> - [ ] quoted item \x231\n> same depth #200\n"),
                         ["quoted item \x231 same depth #200"])
        self.assertEqual(xref.unticked_items("> - [ ] quoted item \x231\n>   ```\n>   hidden #2\n"
                                            ">   ```\n>   after fence #200\n"),
                         ["quoted item \x231 after fence #200"])
        self.assertEqual(xref.unticked_items("> > - [ ] deeper #1\n> shallower #200\n"),
                         ["deeper #1 shallower #200"])

    def test_quote_lazy_issue_example_and_container_depths(self):
        self.assertEqual(xref.unticked_items("> - [ ] ship #200\nand #201"), ["ship #200 and #201"])
        for body in ("> > - [ ] a #1\n> b #200", "> > - [ ] a #1\nb #200",
                     "> > - [ ] a #1\n>   b #200", "> > - [ ] a #1\n  b #200",
                     "> - parent\n>   - [ ] a #1\n  b #200",
                     "> - [ ] a #1\n    b #200", "> - [ ] a #1\n    - [ ] b #200"):
            with self.subTest(body=body):
                suffix = "- [ ] b #200" if "    - [ ] b" in body else "b #200"
                self.assertEqual(xref.unticked_items(body), ["a #1 " + suffix])

    def test_quote_depth_drop_real_boundaries_end_paragraph(self):
        self.assertEqual(xref.unticked_items("> - [ ] a #1\nlazy #200\n2. stop #201"), ["a #1 lazy #200"])
        for boundary in ("\n", ">\n", "# h #200", "***", "- b #200", "-", "2. b #200", "2.",
                         "> > b #200", "```\nhidden #200\n```"):
            with self.subTest(boundary=boundary):
                self.assertEqual(xref.unticked_items("> - [ ] a #1\n" + boundary + "\nlater #201"), ["a #1"])
        self.assertEqual(xref.unticked_items("> - [ ] a #1\n2. [ ] separate #200"),
                         ["a #1", "separate #200"])

    def test_quote_inside_list_preserves_ancestor_offsets(self):
        self.assertEqual(xref.unticked_items("- parent\n  > note\n\n    - [ ] task \x23200"), ["task \x23200"])
        for parent, quote, offset in (("- parent", "  > note", 2),
                                      ("- parent\n  - child", "    > note", 4),
                                      ("1. parent", "   > note", 3),
                                      ("1. parent\n   1. child", "      > note", 6),
                                      ("- parent", "  > > note", 2)):
            with self.subTest(parent=parent, quote=quote):
                prefix = parent + "\n" + quote + "\n\n"
                for extra in (2, 3):
                    self.assertEqual(xref.unticked_items(prefix + " " * (offset + extra) + "- [ ] task \x23200"),
                                     ["task \x23200"])
                self.assertEqual(xref.unticked_items(prefix + " " * (offset + 4) + "- [ ] code #200"), [])
        self.assertEqual(xref.unticked_items("- parent\n  > note\n > outside\n\n    - [ ] code #200"), [])

    def test_deep_lists_survive_quotes_and_many_blank_lines(self):
        depth = 120
        body = "\n".join("  " * level + "- parent" for level in range(depth))
        body += "\n  " + "> " * 80 + "note\n" + "\n" * 8000
        body += "    - [ ] nested #200"
        self.assertEqual(xref.unticked_items(body), ["nested #200"])

    def test_html_comment_blocks_hide_retired_items(self):
        self.assertEqual(xref.unticked_items("<!--\n- [ ] retired #200\n-->"), [])
        for body in ("<!--\n- [ ] retired #200\n\n- [ ] swallowed #201",
                     "> <!--\n> - [ ] retired #200\n> -->",
                     "- parent\n  <!--\n  - [ ] retired #200\n  -->"):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [])
        self.assertEqual(xref.unticked_items("> <!--\n> - [ ] retired #200\n-->\n- [ ] real #201"), ["real #201"])
        self.assertEqual(xref.unticked_items("- parent\n  <!--\n- [ ] real #201"), ["real #201"])

    def test_one_line_comment_blocks_interrupt_lazy_items(self):
        for comment in ("<!-- x -->", "<!-->", "<!--->"):
            with self.subTest(comment=comment):
                self.assertEqual(xref.unticked_items("> - [ ] a #1\n" + comment + "\nlazy #200"), ["a #1"])
                self.assertEqual(xref.unticked_items(comment + "\n- [ ] real #201"), ["real #201"])

    def test_inline_comments_hide_references_and_allow_literal_unclosed_openers(self):
        self.assertEqual(xref.unticked_items("- [ ] ship <!-- retired #200 --> now #201"), ["ship now #201"])
        for comment in ("<!-->", "<!--->", "<!-- #200 -- -- #201 -->"):
            with self.subTest(comment=comment):
                self.assertEqual(xref.unticked_items("- [ ] " + comment), [""])
        self.assertEqual(xref.unticked_items("- [ ] a <!-- unclosed #200"), ["a <!-- unclosed #200"])
        self.assertEqual(xref.unticked_items("- [ ] a <!-- #200 --> b <!-- unclosed #201"),
                         ["a b <!-- unclosed #201"])

    def test_inline_comment_spans_lazy_continuation(self):
        self.assertEqual(xref.unticked_items("> - [ ] ship <!-- retired #200\nand #201 --> now #202"), ["ship now #202"])

    def test_escaped_comment_openers_stay_visible(self):
        # An odd run of backslashes escapes the opener, so GitHub renders it
        # literally and the references after it are visible.
        for body, text, numbers in (
                ("- [ ] #200 and \\<!-- #201 -->", "#200 and \\<!-- #201 -->", [200, 201]),
                ("- [ ] #200 and \\\\\\<!-- #201 -->", "#200 and \\\\\\<!-- #201 -->", [200, 201]),
                ("- [ ] a #200\n\\<!-- #201 -->", "a #200 \\<!-- #201 -->", [200, 201]),
                ("- [ ] \\<!-- #201", "\\<!-- #201", [201])):
            with self.subTest(body=body):
                (item,) = xref.unticked_items(body)
                self.assertEqual(item, text)
                self.assertEqual(xref.item_references(item), numbers)

    def test_even_backslashes_and_later_openers_still_start_comments(self):
        self.assertEqual(xref.unticked_items("- [ ] #200 \\\\<!-- #201 --> x"), ["#200 \\\\ x"])
        self.assertEqual(xref.unticked_items("- [ ] \\<!-- a --> b <!-- #201 --> c #202"),
                         ["\\<!-- a --> b c #202"])
        self.assertEqual(xref.unticked_items("- [ ] \\<!-- a <!-- #201 --> c #202"), ["\\<!-- a c #202"])
        self.assertEqual(xref.unticked_items("- [ ] a <!-- #201 --> \\<!-- #202 -->"),
                         ["a \\<!-- #202 -->"])

    def test_removed_comments_separate_neighbouring_references(self):
        for body, text in (("- [ ] #200<!-- note -->#201", "#200 #201"),
                           ("- [ ] #200<!---->#201", "#200 #201"),
                           ("- [ ] #200<!--a-->#201<!--b-->#202", "#200 #201 #202"),
                           ("- [ ] #200<!-- note\n-->#201", "#200 #201"),
                           ("- [ ] ship<!-- x -->now", "ship now")):
            with self.subTest(body=body):
                (item,) = xref.unticked_items(body)
                self.assertEqual(item, text)
        self.assertEqual(xref.item_references(xref.unticked_items("- [ ] #200<!-- note -->#201")[0]), [200, 201])

    def test_escaped_opener_and_joined_comment_references_keep_item_incomplete(self):
        api = XrefApi([tracking(1, "- [ ] #200 and \\<!-- #201 -->\n- [ ] #202<!-- note -->#203\n")],
                      {200: ("issue", "closed", None), 201: ("issue", "open", None),
                       202: ("issue", "closed", None), 203: ("issue", "open", None)})
        report = scan(api)
        self.assertEqual([finding.pending for finding in report.findings],
                         [((201, "open"),), ((203, "open"),)])
        self.assertFalse(any(finding.complete for finding in report.findings))
        self.assertEqual(api.lookups(), ["/issues/200", "/issues/201", "/issues/202", "/issues/203"])

    def test_backtick_inside_comment_does_not_pair_with_later_span_opener(self):
        # Comments and code spans parse in source order: a backtick inside a
        # comment is comment text, so it cannot hide the visible reference
        # between the comment and a later span.
        for body, text, numbers in (
                ("- [ ] #200 <!-- `old --> #201 and `new`", "#200 #201 and \0", [200, 201]),
                ("- [ ] #200 <!-- `old --> #201 and `new` #202", "#200 #201 and \0 #202", [200, 201, 202]),
                ("- [ ] #200 <!-- ``old --> #201 and ``new``", "#200 #201 and \0", [200, 201]),
                ("- [ ] #200 <!-- `old\n--> #201 and `new`", "#200 #201 and \0", [200, 201])):
            with self.subTest(body=body):
                (item,) = xref.unticked_items(body)
                self.assertEqual(item, text)
                self.assertEqual(xref.item_references(item), numbers)

    def test_backtick_in_comment_block_does_not_hide_the_next_item(self):
        self.assertEqual(xref.unticked_items("<!-- `old\n-->\n- [ ] real #201 and `new`"), ["real #201 and \0"])

    def test_comment_openers_inside_code_spans_stay_literal_and_spans_still_hide(self):
        # The earlier construct wins in either order: a span that opens first
        # keeps the comment opener literal, and a closed span still hides its
        # references.
        for body, text in (("- [ ] a `<!-- ` #200 `-->` b", "a \0 #200 \0 b"),
                           ("- [ ] a `#200` <!-- #201 --> b", "a \0 b"),
                           ("- [ ] a <!-- `x` #200 --> b `#201`", "a b \0"),
                           ("- [ ] a <!-- unclosed `x #200 and `y` #201", "a <!-- unclosed \0y` #201")):
            with self.subTest(body=body):
                self.assertEqual(xref.unticked_items(body), [text])

    def test_backtick_in_comment_keeps_report_incomplete(self):
        api = XrefApi([tracking(1, "- [ ] #200 <!-- `old --> #201 and `new`\n")],
                      {200: ("issue", "closed", None), 201: ("issue", "open", None)})
        report = scan(api)
        self.assertEqual([finding.pending for finding in report.findings], [((201, "open"),)])
        self.assertFalse(any(finding.complete for finding in report.findings))

    def test_indented_code_comment_opener_starts_no_comment(self):
        # Block structure comes first: an opener inside indented code is code,
        # so it cannot extend through the task and leave its spans unmasked.
        for body, text in (
                ("    <!-- example\n- [ ] #200 and `#201` <!-- note -->", "#200 and \0"),
                ("    <!-- example\n- [ ] #200 and `#201`", "#200 and \0"),
                ("```\n<!-- example\n```\n- [ ] #200 and `#201` <!-- note -->", "#200 and \0"),
                ("```\n<!--\n```\n- [ ] #200 and `#201`", "#200 and \0")):
            with self.subTest(body=body):
                (item,) = xref.unticked_items(body)
                self.assertEqual(item, text)
                self.assertEqual(xref.item_references(item), [200])

    def test_comment_block_across_blank_lines_keeps_the_visible_task(self):
        # A comment block runs to its terminator through blank lines, while an
        # inline span never pairs across a blank line.
        for body, text in (
                ("<!-- retired\n\n`old -->\n- [ ] #200 and `#201`", "#200 and \0"),
                ("<!-- retired\n\n\n  \n`old -->\n- [ ] #200 and `#201`", "#200 and \0"),
                ("<!-- retired\n\nplain -->\n- [ ] #200 and `#201`", "#200 and \0")):
            with self.subTest(body=body):
                (item,) = xref.unticked_items(body)
                self.assertEqual(item, text)
                self.assertEqual(xref.item_references(item), [200])
        self.assertEqual(xref.unticked_items("<!-- retired\n\n- [ ] hidden #202\n\n-->\n- [ ] #200"), ["#200"])

    def test_inline_span_does_not_pair_across_a_blank_line(self):
        self.assertEqual(xref.unticked_items("- [ ] a `x #200\n\n- [ ] b` #201"), ["a `x #200", "b` #201"])
        self.assertEqual(xref.unticked_items("- [ ] a `x\n\ny` #200 `z`"), ["a `x"])
        self.assertEqual(xref.unticked_items("- [ ] a #200 `x\nplain\n\nlater` #201"), ["a #200 `x plain"])

    def test_issue_examples_keep_the_visible_reference_and_hide_the_code_only_one(self):
        for body in ("    <!-- example\n- [ ] #200 and `#201` <!-- note -->",
                     "<!-- retired\n\n`old -->\n- [ ] #200 and `#201`"):
            with self.subTest(body=body):
                api = XrefApi([tracking(1, body)],
                              {200: ("issue", "open", None), 201: ("issue", "closed", None)})
                report = scan(api)
                self.assertEqual(report.unticked, 1)
                self.assertEqual(report.references, 1)
                self.assertEqual(api.lookups(), ["/issues/200"])
                # Only #200 is relevant and open; the code-only #201 is never read as landed work.
                self.assertEqual(report.findings, ())

    def test_comment_blocks_end_items_and_code_delimiters_stay_literal(self):
        self.assertEqual(xref.unticked_items("- [ ] a #1\n  <!--\n  hidden #200\n  -->\n  after #201"),
                         ["a #1"])
        self.assertEqual(xref.unticked_items("```\n<!--\n```\n- [ ] real #200"), ["real #200"])
        self.assertEqual(xref.unticked_items("- [ ] `<!--` real #200"), ["\0 real #200"])
        self.assertEqual(xref.unticked_items("> - [ ] a #1\n    <!-- #200 -->"), ["a #1"])
        self.assertEqual(xref.unticked_items("    <!--\n\n- [ ] real #200"), ["real #200"])
        self.assertEqual(xref.unticked_items("- [ ] a #1\n      <!-- #200 --> lazy #201"), ["a #1 lazy #201"])
        for boundary in ("# heading #200", "---", "<!-- #200 -->"):
            with self.subTest(boundary=boundary):
                self.assertEqual(xref.unticked_items(
                    "- [ ] a #1\n  ```\n  hidden #2\n  ```\n  " + boundary + "\n  after #201"), ["a #1"])

    def test_quote_lazy_reference_keeps_report_incomplete_and_comments_cost_no_lookup(self):
        api = XrefApi([tracking(1, "> - [ ] ship #200\nand #201\n\n- [ ] <!-- retired #202 -->")],
                      {200: ("issue", "closed", None), 201: ("issue", "open", None)})
        report = scan(api)
        (finding,) = report.findings
        self.assertEqual(finding.text, "ship #200 and #201")
        self.assertFalse(finding.complete)
        self.assertEqual(finding.pending, ((201, "open"),))
        self.assertEqual(report.unticked, 2)
        self.assertEqual(api.lookups(), ["/issues/200", "/issues/201"])

    def test_combined_budgets_fit_and_detector_rejects_excess(self):
        def assert_safe():
            self.assertLessEqual(xref.MAX_REQUESTS + xref.sync.MAX_REQUESTS, xref.TOKEN_LIMIT)
            self.assertGreaterEqual(xref.QUOTA_RESERVE, xref.sync.MAX_REQUESTS)
            self.assertGreaterEqual(xref.TOKEN_LIMIT - xref.MAX_REQUESTS, xref.QUOTA_RESERVE)

        assert_safe()
        for target, name, value in ((xref, "MAX_REQUESTS", xref.TOKEN_LIMIT - xref.sync.MAX_REQUESTS + 1),
                                    (xref.sync, "MAX_REQUESTS", xref.TOKEN_LIMIT - xref.MAX_REQUESTS + 1),
                                    (xref, "QUOTA_RESERVE", xref.sync.MAX_REQUESTS - 1)):
            with self.subTest(name=name), patch.object(target, name, value):
                with self.assertRaises(AssertionError):
                    assert_safe()

    def milestone_api(self, count):
        return XrefApi([tracking(number, "", milestone={"number": number, "state": "open"})
                        for number in range(1, count + 1)])

    def large_scan(self, api):
        budget = xref.sync.RequestBudget(api)
        budget.remaining = 1000
        return xref.scan(budget, "*")

    def test_exactly_full_milestone_page_reads_empty_final_page(self):
        api = self.milestone_api(100)
        report = self.large_scan(api)
        self.assertEqual(report.scanned, 100)
        self.assertFalse(report.listing_cut)
        self.assertEqual(api.paths()[:2], ["/milestones?state=open&per_page=100&page=1",
                                          "/milestones?state=open&per_page=100&page=2"])
        self.assertEqual(len(api.calls), 102)

    def test_multiple_milestone_pages_scan_every_milestone(self):
        api = self.milestone_api(150)
        report = self.large_scan(api)
        self.assertEqual(report.scanned, 150)
        self.assertFalse(report.listing_cut)
        self.assertEqual(len(api.calls), 152)
        self.assertIn("milestone=150&", api.paths()[-1])

    def test_milestone_pagination_cap_refuses_incomplete_listing(self):
        with patch.object(xref, "MAX_LIST_PAGES", 1):
            with self.assertRaisesRegex(ApiError, "milestone pagination cap exhausted"):
                self.large_scan(self.milestone_api(100))

    def test_milestone_page_bound_is_partial_for_request_cap_and_quota(self):
        for reason in ("request cap", "quota"):
            with self.subTest(reason=reason):
                source = self.milestone_api(100)
                api = MeteredApi(source.listing, left=xref.QUOTA_RESERVE + 1 if reason == "quota" else None)
                budget = budgeted(api)
                budget.quota = api.quota
                if reason == "request cap":
                    budget.remaining = 1
                report = xref.scan(budget, "*")
                self.assertTrue(report.listing_cut)
                self.assertEqual(report.stops, (reason,))
                self.assertEqual((report.scanned, report.requests), (0, 1))
                self.assertIn("partial report", xref.render(report, "*"))
                self.assertIn("issue listing is incomplete", xref.render(report, "*"))

    def test_milestone_pages_deduplicate_in_first_seen_order(self):
        api = self.milestone_api(100)
        original = api.request

        def request(method, path, data=None):
            result = original(method, path, data)
            if path == "/milestones?state=open&per_page=100&page=2":
                return [{"number": 99, "state": "open"}, {"number": 101, "state": "open"}]
            return result

        with patch.object(api, "request", side_effect=request):
            report = self.large_scan(api)
        issue_pages = [path for path in api.paths() if path.startswith("/issues?")]
        self.assertEqual(report.scanned, 100)
        self.assertEqual([parse_qs(urlsplit(path).query)["milestone"][0] for path in issue_pages],
                         [str(number) for number in range(1, 102)])

    def test_later_milestone_page_is_validated_and_failures_propagate(self):
        path = "/milestones?state=open&per_page=100&page=2"
        for payload in ({}, [None], [{"number": "1", "state": "open"}],
                        [{"number": 1, "state": "invalid"}],
                        [{"number": 1, "state": "open"}] * 101, ApiError("later page failed")):
            with self.subTest(payload=payload):
                api = self.milestone_api(100)
                original = api.request

                def request(method, requested, data=None):
                    if requested == path:
                        if isinstance(payload, Exception):
                            raise payload
                        return payload
                    return original(method, requested, data)

                with patch.object(api, "request", side_effect=request):
                    with self.assertRaisesRegex((ValueError, ApiError), "milestone list|later page failed"):
                        self.large_scan(api)


class RequestBoundTests(unittest.TestCase):
    def many(self, count):
        body = "\n".join(f"- [ ] item #{number}" for number in range(1000, 1000 + count))
        references = {number: ("pull", "closed", merged_pr()) for number in range(1000, 1000 + count)}
        return XrefApi([tracking(1, body)], references)

    def metered(self, count, left):
        source = self.many(count)
        api = MeteredApi(source.listing, source.references, left=left)
        budget = budgeted(api)
        budget.quota = api.quota
        return api, budget

    def test_request_budget_is_never_exceeded_and_stops_before_a_half_lookup(self):
        api = self.many(12)
        budget = xref.sync.RequestBudget(api)
        budget.remaining = 6
        report = xref.scan(budget, "10")
        self.assertTrue(report.truncated)
        self.assertEqual(len(api.calls), 5)
        self.assertEqual(budget.remaining, 1)
        self.assertEqual(len(report.findings), 2)

    def test_default_cap_bounds_requests_for_a_large_milestone(self):
        api = self.many(xref.MAX_REQUESTS)
        report = scan(api)
        self.assertTrue(report.truncated)
        self.assertLessEqual(len(api.calls), xref.MAX_REQUESTS)
        self.assertEqual(report.references, (xref.MAX_REQUESTS - 1) // 2)

    def test_fixed_cap_is_modest_and_leaves_the_quota_reserve_in_a_fresh_bucket(self):
        self.assertEqual((xref.TOKEN_LIMIT, xref.MAX_REQUESTS, xref.QUOTA_RESERVE), (1000, 40, 960))
        self.assertGreaterEqual(xref.TOKEN_LIMIT - xref.MAX_REQUESTS, xref.QUOTA_RESERVE)

    def test_report_stops_before_a_request_that_would_cut_into_the_reserve(self):
        api, budget = self.metered(12, xref.QUOTA_RESERVE + 4)
        report = xref.scan(budget, "10")
        # One listing request leaves reserve + 3; one full lookup (2) fits, the next would leave 1 spare.
        self.assertEqual(len(api.calls), 1 + 2)
        self.assertGreaterEqual(api.quota.remaining, xref.QUOTA_RESERVE)
        self.assertTrue(report.truncated)
        self.assertEqual(report.stops, ("quota",))
        text = xref.render(report, "10")
        self.assertIn("partial report", text)
        self.assertIn("shared hourly API quota", text)
        self.assertNotIn("request cap of", text)

    def test_report_makes_no_request_when_the_quota_is_already_at_the_reserve(self):
        api, budget = self.metered(3, xref.QUOTA_RESERVE)
        report = xref.scan(budget, "10")
        self.assertEqual(api.calls, [])
        self.assertTrue(report.listing_cut)
        self.assertEqual(report.stops, ("quota",))
        self.assertIn("issue listing is incomplete", xref.render(report, "10"))

    def test_unknown_quota_leaves_only_the_fixed_cap_in_force(self):
        api, budget = self.metered(3, None)
        report = xref.scan(budget, "10")
        self.assertEqual((report.stops, report.truncated, len(report.findings)), ((), False, 3))

    def test_quota_meter_records_the_rate_limit_header_of_each_response(self):
        class Response:
            def __init__(self, headers):
                self.headers = headers

        class Opener:
            def __init__(self, headers):
                self.headers = headers
                self.requests = []

            def open(self, request, timeout=None):
                self.requests.append((request, timeout))
                return Response(self.headers)

        meter = xref.QuotaMeter(Opener({"X-RateLimit-Remaining": "742"}))
        self.assertIsNone(meter.remaining)
        self.assertEqual(meter.open("request", timeout=5).headers, {"X-RateLimit-Remaining": "742"})  # short-wait: the value is only forwarded to a fake opener; nothing waits
        self.assertEqual((meter.remaining, meter.opener.requests), (742, [("request", 5)]))
        for headers in ({}, {"X-RateLimit-Remaining": "soon"}, {"X-RateLimit-Remaining": "-1"},
                        {"X-RateLimit-Remaining": "\u00b2"}):
            meter.opener.headers = headers
            meter.open("request")
            self.assertIsNone(meter.remaining)

    def test_listing_cut_by_the_cap_is_a_partial_report_not_an_error(self):
        api = XrefApi([tracking(number, "- [ ] x #200\n") for number in range(1, 251)],
                      {200: ("pull", "closed", merged_pr())})
        budget = xref.sync.RequestBudget(api)
        budget.remaining = 2
        report = xref.scan(budget, "10")
        self.assertTrue(report.listing_cut)
        self.assertEqual(report.scanned, 200)
        self.assertEqual(len(api.calls), 2)
        text = xref.render(report, "10")
        self.assertIn("partial report", text)
        self.assertIn("issue listing is incomplete", text)

    def test_references_cut_by_the_cap_are_a_partial_report(self):
        api = self.many(12)
        budget = xref.sync.RequestBudget(api)
        budget.remaining = 6
        text = xref.render(xref.scan(budget, "10"), "10")
        self.assertIn("partial report", text)
        self.assertIn("some references were not checked", text)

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


class MarkdownInjectionTests(unittest.TestCase):
    HOSTILE = [
        "![tracker](https://evil.example/pixel.png)",
        "[click me](https://evil.example/phish)",
        "![ref image][r]",
        '<img src="https://evil.example/p.png"> <a href="x">y</a>',
        "https://evil.example/a.png www.evil.example/b.png person@evil.example",
        "`code` *bold* _em_ ~~gone~~ a|b \\ & &lt;",
    ]

    @staticmethod
    def literal(rendered):
        return html.unescape(re.sub(r"\\(.)", r"\1", rendered))

    def test_cell_renders_hostile_text_as_literal_characters(self):
        for text in self.HOSTILE:
            with self.subTest(text=text):
                rendered = xref.cell(text, 500)
                self.assertEqual(self.literal(rendered), text)
                # No Markdown or HTML construct can start: every active character is escaped.
                self.assertIsNone(re.search(r"(?<!\\)(?:\\\\)*[\[\]()!<>:@`*_~]", rendered), rendered)
                self.assertNotIn("://", rendered)
                self.assertNotIn("<", rendered)
                self.assertNotIn("](", rendered)
                self.assertNotIn("![", rendered)
                self.assertNotRegex(rendered, r"(?i)(^|[^A-Za-z0-9])www\.")

    def test_masked_code_placeholder_is_literal_text(self):
        self.assertEqual(xref.cell("a \0 b"), "a \\[code\\] b")

    def test_step_summary_row_has_no_live_image_link_or_html(self):
        title = "![x](https://evil.example/t.png)"
        item = "[go](https://evil.example/i) <img src=https://evil.example/e.png> #200"
        report = scan(XrefApi([tracking(1, "- [ ] " + item + "\n", title=title)],
                              {200: ("pull", "closed", merged_pr())}))
        row = [line for line in xref.render(report, "10").splitlines() if line.startswith("| #1 |")][0]
        for live in ("![", "](", "<img", "://"):
            self.assertNotIn(live, row)
        self.assertIn("\\!\\[x\\]\\(https\\:\\/\\/evil", row)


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

    def test_client_opener_is_wrapped_to_read_the_rate_limit_headers(self):
        api = XrefApi([tracking(1, "- [x] done\n")])
        original = api.opener = object()
        code, _, _, _ = self.run_main(api)
        self.assertEqual(code, 0)
        self.assertIsInstance(api.opener, xref.QuotaMeter)
        self.assertIs(api.opener.opener, original)

    def test_clean_run_emits_no_warning_annotation(self):
        code, output, _, _ = self.run_main(XrefApi([tracking(1, "- [x] done #1\n")]))
        self.assertEqual(code, 0)
        self.assertNotIn("::warning", output)

    def test_listing_failure_is_an_error_but_not_a_write(self):
        api = XrefApi([], failures={("GET", "/milestones?state=open&per_page=100&page=1"): ApiError("boom")})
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
