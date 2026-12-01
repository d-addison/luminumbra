"""Offline regressions for devel issue closing, REST failures and workflow trust."""

from contextlib import redirect_stderr, redirect_stdout
import copy
from http.client import IncompleteRead
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import MagicMock, Mock, patch
from urllib.error import HTTPError, URLError


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("devel_issue_sync", Path(__file__).with_name("devel_issue_sync.py"))
sync = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(sync)


SHA = "1234567890abcdef" + "0" * 24
OTHER_SHA = "a" * 40
LOOKUP = f"/commits/{SHA}/pulls?per_page=100&page=1"


def event():
    return {"ref": "refs/heads/devel", "repository": {"full_name": "owner/repository"},
            "deleted": False, "forced": False, "commits": [], "after": SHA}


def pull(body="Closes #1", milestone=None):
    return {"number": 70, "body": body, "merged_at": "2026-01-01T00:00:00Z", "state": "closed",
            "merge_commit_sha": SHA, "milestone": milestone,
            "base": {"ref": "devel", "repo": {"full_name": "owner/repository"}}}


def issue(number=1, state="open", milestone=None):
    return {"number": number, "state": state, "milestone": milestone}


class FakeApi:
    def __init__(self, issues=None, failures=None, pulls=None):
        self.issues = {1: issue()} if issues is None else issues
        self.failures = {} if failures is None else failures
        self.pulls = {LOOKUP: [pull()]} if pulls is None else pulls
        self.calls = []

    def request(self, method, path, data=None):
        self.calls.append((method, path, copy.deepcopy(data)))
        if (method, path) in self.failures:
            raise self.failures[method, path]
        if method == "GET" and path.startswith("/commits/"):
            return copy.deepcopy(self.pulls.get(path, []))
        if method == "GET":
            return copy.deepcopy(self.issues[int(path.rsplit("/", 1)[1])])
        if method == "PATCH":
            self.issues[int(path.rsplit("/", 1)[1])].update(data)
        return {}


class ParsingTests(unittest.TestCase):
    def test_keywords_case_boundaries_multiple_and_deduplication(self):
        self.assertEqual(sync.closing_issues(
            "FIXES #1, cLoSeS\t#2; Resolves\n#3; fixes #1; encloses #4; fixed #5; closes #0006"),
            [1, 2, 3, 6])

    def test_colon_forms_accept_optional_whitespace_but_require_a_separator(self):
        self.assertEqual(sync.closing_issues(
            "Closes: #42; fixes:#7; resolves :#8; CLOSES : #9; fixes #10; closes\t#11; "
            "closes#12; fixes:other/repository#13; resolves: owner/repository#14; "
            "`closes:#15`; encloses:#16"), [42, 7, 8, 9, 10, 11])

    def test_cross_repository_and_unrelated_references(self):
        self.assertEqual(sync.closing_issues(
            "fixes other/repository#1; closes owner/repository#2; resolves #3; #4; "
            "fixes https://github.com/owner/repository/issues/5; closes #6"), [3, 6])

    def test_keyword_boundaries_and_whitespace_follow_unicode_regex_semantics(self):
        self.assertEqual(sync.closing_issues("préfixes #1; fixes\u00a0#2; resolves #٣"), [2, 3])

    def test_code_spans_with_equal_delimiters_multiline_and_unmatched_runs(self):
        cases = [
            ("`closes #1` fixes #2", [2]),
            ("``literal ` closes #1`` resolves #2", [2]),
            ("```closes #1``` fixes #2", [2]),
            ("`code\nfixes #1\n` closes #2", [2]),
            ("unmatched ` closes #1", [1]),
            ("closes `literal` #1; fixes #2", [2]),
            ("clo`literal`ses #1; fixes #2", [2]),
            ("``closes #1` fixes #2`` resolves #3", [3]),
            (r"\`closes #1\` fixes #2", [1, 2]),
            (r"\\`closes #1` fixes #2", [2]),
            (r"`code\` closes #1", [1]),
            (r"\``closes #1` fixes #2", [2]),
            (r"\```closes #1`` fixes #2", [2]),
            (r"`code\`` closes #1` fixes #2", [2]),
            ("`unmatched\n\ncloses #1 `other`", [1]),
            ("`unmatched\r\n \t\r\ncloses #1 `other`", [1]),
            ("closes\n\n#1", [1]),
            ("`literal\0closes #1` fixes #2", [2]),
        ]
        for body, expected in cases:
            with self.subTest(body=body):
                self.assertEqual(sync.closing_issues(body), expected)

    def test_fences_indentation_quotes_longer_closers_and_unclosed_blocks(self):
        cases = [
            ("```python\ncloses #1\n```\nfixes #2", [2]),
            ("~~~text\nresolves #1\n~~~\nfixes #2", [2]),
            ("  ````\nfixes #1\n```\ncloses #2\n`````\ncloses #3", [3]),
            ("> ```\n> fixes #1\n> ```\ncloses #2", [2]),
            ("- ~~~\n  fixes #1\n  ~~~\ncloses #2", [2]),
            ("1. ````\n   fixes #1\n   `````\ncloses #2", [2]),
            ("- - ~~~\n    fixes #1\n    ~~~\ncloses #2", [2]),
            ("```\nfixes #1\n~~~\ncloses #2", []),
            ("~~~\nfixes #1\n~~~ trailing\ncloses #2\n~~~\nfixes #3", [3]),
            ("fixes\n```\ncode\n```\n#1; closes #2", [2]),
            ("`unmatched\n```\nfixes #1\n```\ncloses #2 `unmatched", [2]),
            ("~~~\r\nfixes #1\r\n~~~\r\ncloses\r\n#2", [2]),
        ]
        for body, expected in cases:
            with self.subTest(body=body):
                self.assertEqual(sync.closing_issues(body), expected)

    def test_cap_is_first_twenty_unique_references_in_body_order(self):
        for count in (0, 19, 20, 21, 25):
            messages = []
            body = " ".join(f"fixes #{number} closes #{number}" for number in range(1, count + 1))
            self.assertEqual(sync.closing_issues(body, messages.append), list(range(1, min(count, 20) + 1)))
            self.assertEqual(bool(messages), count > 20)

    def test_invalid_numbers_are_refused_before_mutation(self):
        for digits in ("0", "000", str(1 << 63), "9" * 5000):
            api = FakeApi(pulls={LOOKUP: [pull("closes #1; fixes #" + digits)]})
            with self.subTest(digits=digits[:30]):
                self.assertEqual(sync.sync_issues(event(), api, log=lambda _: None), 1)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])


class SyncTests(unittest.TestCase):
    def run_sync(self, api=None, payload=None, **kwargs):
        api = FakeApi() if api is None else api
        messages = []
        result = sync.sync_issues(event() if payload is None else payload, api, log=messages.append, **kwargs)
        return result, api, messages

    def test_close_comment_and_repeat_skip_are_idempotent(self):
        result, api, _ = self.run_sync()
        self.assertEqual(result, 0)
        self.assertEqual(api.calls, [
            ("GET", LOOKUP, None),
            ("GET", "/issues/1", None),
            ("POST", "/issues/1/comments", {"body": "Landed on devel in #70 (1234567890)."}),
            ("PATCH", "/issues/1", {"state": "closed"})])
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.calls, [("GET", LOOKUP, None), ("GET", "/issues/1", None)])

    def test_closed_issues_and_pull_requests_never_get_writes(self):
        api = FakeApi({1: issue(state="closed"), 2: {**issue(2), "pull_request": {}}},
                      pulls={LOOKUP: [pull("closes #1 fixes #2", {"number": 4})]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual([call[0] for call in api.calls], ["GET", "GET", "GET"])
        self.assertIn("already closed", messages[0])
        self.assertIn("pull request", messages[1])

    def test_milestone_inheritance_preserves_existing_milestones(self):
        for existing in (None, {"number": 8}):
            for inherited in (None, {"number": 4}):
                with self.subTest(existing=existing, inherited=inherited):
                    api = FakeApi({1: issue(milestone=existing)}, pulls={LOOKUP: [pull(milestone=inherited)]})
                    result, api, _ = self.run_sync(api)
                    self.assertEqual(result, 0)
                    expected = {"state": "closed"}
                    if existing is None and inherited is not None:
                        expected["milestone"] = 4
                    self.assertEqual(api.calls[3], ("PATCH", "/issues/1", expected))

    def test_dry_run_prints_conditional_actions_without_issue_api_calls(self):
        for milestone in (None, {"number": 4}):
            api = FakeApi(pulls={LOOKUP: [pull(milestone=milestone)]})
            result, _, messages = self.run_sync(api, dry_run=True)
            self.assertEqual(result, 0)
            self.assertIn("DRY RUN owner/repository#1", messages[0])
            self.assertIn("skip closed issues and pull requests", messages[0])
            self.assertIn("Landed on devel in #70 (1234567890).", messages[0])
            self.assertEqual("inherit milestone 4 if missing" in messages[0], milestone is not None)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_cap_bounds_requests_even_with_many_ignored_and_duplicate_references(self):
        body = "`closes #99` fixes other/repository#98 " * 100
        body += " ".join(f"fixes #{number} closes #{number}" for number in range(1, 26))
        api = FakeApi({number: issue(number) for number in range(1, 21)}, pulls={LOOKUP: [pull(body)]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(len(api.calls), 61)
        self.assertEqual([path for method, path, _ in api.calls if method == "GET"],
                         [LOOKUP] + [f"/issues/{number}" for number in range(1, 21)])
        self.assertIn("stopping after the first 20", messages[0])

    def test_each_request_failure_fails_batch_but_other_issues_continue(self):
        for method, path, calls_before_next in (("GET", "/issues/1", 2),
                                               ("POST", "/issues/1/comments", 3),
                                               ("PATCH", "/issues/1", 4)):
            with self.subTest(method=method):
                api = FakeApi({1: issue(), 2: issue(2)}, {(method, path): sync.ApiError("network unavailable")},
                              pulls={LOOKUP: [pull("fixes #1 closes #2")]})
                result, api, messages = self.run_sync(api)
                self.assertEqual(result, 1)
                self.assertEqual(api.calls[calls_before_next], ("GET", "/issues/2", None))
                self.assertEqual(api.issues[2]["state"], "closed")
                self.assertIn("ERROR issue #1", messages[0])
                self.assertIn("network unavailable", messages[0])
                self.assertEqual(api.issues[1]["state"], "open")

    def test_unknown_or_partial_issue_metadata_refuses_writes_and_continues(self):
        invalid = [None, [], {}, {"number": 2}, {**issue(), "number": True}, {**issue(), "state": "unknown"},
                   {"number": 1, "state": "open"}, {**issue(), "milestone": {}},
                   {**issue(), "milestone": {"number": -1}}]
        for response in invalid:
            with self.subTest(response=response):
                api = FakeApi({1: response, 2: issue(2)}, pulls={LOOKUP: [pull("closes #1 fixes #2")]})
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 1)
                self.assertEqual([call for call in api.calls if call[1] == "/issues/1"],
                                 [("GET", "/issues/1", None)])
                self.assertEqual(api.issues[2]["state"], "closed")

    def test_empty_and_null_body_do_no_issue_api_work(self):
        for body in (None, "", "No closing references"):
            result, api, messages = self.run_sync(FakeApi(pulls={LOOKUP: [pull(body)]}))
            self.assertEqual(result, 0)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])
            self.assertEqual(messages, ["No closing issue references."])

    def test_invalid_event_metadata_refuses_all_writes(self):
        invalid = [None, [], {}, {**event(), "repository": {"full_name": "owner/../elsewhere"}}]
        for key in event():
            payload = event()
            del payload[key]
            invalid.append(payload)
        for key, value in (("repository", {"full_name": "owner/.."}), ("repository", {"full_name": 1}),
                           ("deleted", 1), ("forced", None), ("commits", None), ("commits", [{}]),
                           ("commits", [None]), ("commits", [{"id": "bad"}]), ("after", "abc")):
            invalid.append({**event(), key: value})
        for payload in invalid:
            api = Mock()
            with self.subTest(payload=str(payload)[:150]), self.assertRaises(ValueError):
                sync.sync_issues(payload, api)
            api.request.assert_not_called()

    def test_maximal_body_and_issue_numbers_are_accepted(self):
        body = "x" * sync.MAX_BODY_CHARS
        api = FakeApi(pulls={LOOKUP: [pull(body)]})
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(sync.closing_issues(f"closes #{sync.MAX_NUMBER}"), [sync.MAX_NUMBER])


class PushTests(unittest.TestCase):
    def run_sync(self, payload=None, api=None):
        api = FakeApi() if api is None else api
        messages = []
        result = sync.sync_issues(event() if payload is None else payload, api, log=messages.append)
        return result, api, messages

    def test_after_sha_closes_only_issues_in_landed_body(self):
        payload = {**event(), "head_commit": {"message": "Closes #2"},
                   "commits": [{"id": SHA, "message": "Closes #2"}]}
        api = FakeApi({1: issue(), 2: issue(2)}, pulls={LOOKUP: [pull("Closes #1; `fixes #2`")]})
        result, api, _ = self.run_sync(payload, api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1]["state"], "closed")
        self.assertEqual(api.issues[2]["state"], "open")
        self.assertEqual(api.calls[0], ("GET", LOOKUP, None))

    def test_non_landed_or_foreign_pull_requests_are_ignored(self):
        for key, value in (("state", "open"), ("merged_at", None),
                           ("base", {"ref": "main", "repo": {"full_name": "owner/repository"}}),
                           ("base", {"ref": "devel", "repo": {"full_name": "other/repository"}}),
                           ("merge_commit_sha", OTHER_SHA)):
            with self.subTest(key=key, value=value):
                result, api, _ = self.run_sync(api=FakeApi(pulls={LOOKUP: [{**pull(), key: value}]}))
                self.assertEqual(result, 0)
                self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_other_ref_deleted_forced_and_over_cap_pushes_are_logged_without_requests(self):
        too_many = [{"id": f"{number:040x}"} for number in range(51)]
        cases = [{**event(), "ref": "refs/heads/main"}, {**event(), "deleted": True},
                 {**event(), "forced": True}, {**event(), "commits": too_many},
                 {**event(), "commits": too_many[:-1]}]  # after is the 51st unique SHA.
        for payload in cases:
            with self.subTest(payload=str(payload)[:150]):
                result, api, messages = self.run_sync(payload)
                self.assertEqual(result, 0)
                self.assertEqual(api.calls, [])
                self.assertTrue(messages)

    def test_commit_deduplication_and_exact_cap_include_after(self):
        commits = [{"id": f"{number:040x}"} for number in range(49)]
        commits.extend([{"id": SHA}, {"id": SHA.upper()}])
        result, api, _ = self.run_sync({**event(), "commits": commits})
        self.assertEqual(result, 0)
        self.assertEqual(len([call for call in api.calls if call[1].startswith("/commits/")]), 50)
        self.assertEqual(api.issues[1]["state"], "closed")

    def test_two_shas_and_repeated_pages_process_same_pull_once(self):
        payload = {**event(), "commits": [{"id": OTHER_SHA}]}
        other_lookup = f"/commits/{OTHER_SHA}/pulls?per_page=100&page=1"
        api = FakeApi(pulls={other_lookup: [{**pull(), "merge_commit_sha": OTHER_SHA}],
                            LOOKUP: [pull(), pull()]})
        result, api, _ = self.run_sync(payload, api)
        self.assertEqual(result, 0)
        self.assertEqual(len([call for call in api.calls if call[0] == "POST"]), 1)
        self.assertEqual(len([call for call in api.calls if call[1].startswith("/commits/")]), 2)

    def test_pagination_reads_later_pages_and_empty_results(self):
        page_two = f"/commits/{SHA}/pulls?per_page=100&page=2"
        ignored = {**pull(), "merged_at": None}
        for second_page in ([], [pull()]):
            with self.subTest(second_page=second_page):
                api = FakeApi(pulls={LOOKUP: [ignored] * 100, page_two: second_page})
                result, api, _ = self.run_sync(api=api)
                self.assertEqual(result, 0)
                self.assertEqual(api.calls[:2], [("GET", LOOKUP, None), ("GET", page_two, None)])
                self.assertEqual(api.issues[1]["state"], "closed" if second_page else "open")
        result, api, _ = self.run_sync(api=FakeApi(pulls={}))
        self.assertEqual(result, 0)
        self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_lookup_failures_or_partial_metadata_prevent_all_writes(self):
        bad_pulls = [None, {}, {**pull(), "number": True}, {**pull(), "number": -1},
                     {**pull(), "body": []}, {**pull(), "body": "x" * 65537},
                     {**pull(), "milestone": {}}, {**pull(), "milestone": {"number": True}},
                     {**pull(), "base": None}, {**pull(), "base": {"ref": "devel"}}]
        for key in pull():
            partial = pull()
            del partial[key]
            bad_pulls.append(partial)
        responses = [None, {}, [pull()] * 101] + [[pull(), bad] for bad in bad_pulls]
        for response in responses:
            with self.subTest(response=str(response)[:100]):
                result, api, messages = self.run_sync(api=FakeApi(pulls={LOOKUP: response}))
                self.assertEqual(result, 1)
                self.assertEqual(api.calls, [("GET", LOOKUP, None)])
                self.assertIn("ERROR discovering", messages[0])
        for error in (sync.ApiError("offline"), sync.ApiError("deadline expired"), sync.ApiError("partial read")):
            api = FakeApi(failures={("GET", LOOKUP): error})
            self.assertEqual(self.run_sync(api=api)[0], 1)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_discovery_budget_and_context_cap_refuse_before_writes(self):
        for cap in (0, 1):
            with self.subTest(cap=cap), patch.object(sync, "MAX_REQUESTS", cap):
                api = FakeApi(pulls={LOOKUP: [pull()] * 100})
                result, api, messages = self.run_sync(api=api)
                self.assertEqual(result, 1)
                self.assertLessEqual(len(api.calls), cap)
                self.assertTrue(messages)
        for count in (50, 51):
            with self.subTest(merged_pulls=count):
                pulls = [{**pull(), "number": number} for number in range(1, count + 1)]
                result, api, _ = self.run_sync(api=FakeApi(pulls={LOOKUP: pulls}))
                self.assertEqual(result, int(count > 50))
                if count > 50:
                    self.assertEqual(api.calls, [("GET", LOOKUP, None)])
                else:
                    self.assertEqual(api.issues[1]["state"], "closed")

    def test_write_budget_is_shared_with_discovery(self):
        for cap, expected_methods in ((1, ["GET"]), (2, ["GET", "GET"]),
                                      (3, ["GET", "GET", "POST"]),
                                      (4, ["GET", "GET", "POST", "PATCH"])):
            with self.subTest(cap=cap), patch.object(sync, "MAX_REQUESTS", cap):
                result, api, _ = self.run_sync()
                self.assertEqual(result, int(cap < 4))
                self.assertEqual([method for method, _, _ in api.calls], expected_methods)
                self.assertEqual(api.issues[1]["state"], "closed" if cap == 4 else "open")


class RestTests(unittest.TestCase):
    def setUp(self):
        self.api = sync.GitHubApi("owner/repository", "test-token")
        self.opener = MagicMock()
        self.api.opener = self.opener

    def response(self, payload):
        response = Mock()
        response.read1 = io.BytesIO(payload).read
        self.opener.open.return_value.__enter__.return_value = response
        return response

    def test_authenticated_rest_requests_use_fixed_origin_and_bounded_timeout(self):
        for method, data in (("GET", None), ("PATCH", {"state": "closed"}), ("POST", {"body": "comment"})):
            self.response(b'{"number":1}')
            self.assertEqual(self.api.request(method, "/issues/1", data), {"number": 1})
            args, kwargs = self.opener.open.call_args
            request = args[0]
            self.assertEqual(request.full_url, "https://api.github.com/repos/owner/repository/issues/1")
            self.assertEqual(request.method, method)
            self.assertEqual(request.get_header("Authorization"), "Bearer test-token")
            self.assertEqual(request.get_header("X-github-api-version"), "2022-11-28")
            self.assertEqual(None if request.data is None else json.loads(request.data), data)
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 20)

    def test_network_http_partial_read_and_malformed_responses_are_clear_errors(self):
        for error in (URLError("offline"), TimeoutError("deadline"),
                      HTTPError("https://api.github.com", 403, "forbidden", {}, None),
                      IncompleteRead(b'{"number":')):
            with self.subTest(error=error):
                self.opener.open.side_effect = error
                with self.assertRaisesRegex(sync.ApiError, "GET /issues/1 failed"):
                    self.api.request("GET", "/issues/1")
        self.opener.open.side_effect = None
        for payload in (b"", b'{"number":', b"[]", b"null", b"\xff"):
            with self.subTest(payload=payload):
                self.response(payload)
                with self.assertRaises(sync.ApiError):
                    self.api.request("GET", "/issues/1")
        response = self.response(b"{}")
        response.read1 = Mock(side_effect=IncompleteRead(b"partial"))
        with self.assertRaises(sync.ApiError):
            self.api.request("GET", "/issues/1")

    def test_rest_accepts_commit_pull_arrays_without_weakening_issue_shapes(self):
        self.response(json.dumps([pull()]).encode("utf-8"))
        self.assertEqual(self.api.request("GET", LOOKUP), [pull()])
        self.response(b"[]")
        self.assertEqual(self.api.request("GET", LOOKUP), [])
        for method, path in (("GET", "/issues/1"), ("POST", "/issues/1/comments"), ("PATCH", "/issues/1")):
            with self.subTest(method=method), self.assertRaises(sync.ApiError):
                self.response(b"[]")
                self.api.request(method, path)
        with self.assertRaises(sync.ApiError):
            self.response(b"{}")
            self.api.request("GET", LOOKUP)

    def test_response_limit_and_expired_deadline_refuse_further_work(self):
        self.response(b" " * (sync.MAX_RESPONSE_BYTES - 2) + b"{}")
        self.assertEqual(self.api.request("GET", "/issues/1"), {})
        self.response(b" " * (sync.MAX_RESPONSE_BYTES + 1))
        with self.assertRaisesRegex(sync.ApiError, "exceeds 1 MiB"):
            self.api.request("GET", "/issues/1")
        self.opener.reset_mock()
        with patch.object(sync.time, "monotonic", return_value=self.api.deadline + 1):
            with self.assertRaisesRegex(sync.ApiError, "deadline expired"):
                self.api.request("GET", "/issues/1")
        self.opener.open.assert_not_called()

    def test_deadline_is_checked_during_streaming(self):
        self.response(b"{}")
        with patch.object(sync.time, "monotonic", side_effect=[self.api.deadline - 1, self.api.deadline + 1]):
            with self.assertRaisesRegex(sync.ApiError, "deadline expired"):
                self.api.request("GET", "/issues/1")

    def test_redirects_refused_and_missing_token_rejected(self):
        with self.assertRaises(HTTPError):
            sync.NoRedirect().redirect_request(Mock(full_url="https://api.github.com"), None,
                                               302, "redirect", {}, "https://elsewhere.invalid")
        with self.assertRaisesRegex(ValueError, "missing GITHUB_TOKEN"):
            sync.GitHubApi("owner/repository", "")


class EntryPointTests(unittest.TestCase):
    def test_dry_run_cli_reads_event_and_only_looks_up_landed_pulls(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event file \u03a9.json"
            path.write_text(json.dumps(event()), encoding="utf-8")
            output = io.StringIO()
            api = FakeApi(pulls={LOOKUP: [pull(milestone={"number": 4})]})
            with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token"}, clear=True), patch.object(
                    sync, "GitHubApi", return_value=api), redirect_stdout(output):
                self.assertEqual(sync.main(["--dry-run"]), 0)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])
            self.assertIn("inherit milestone 4", output.getvalue())

    def test_cli_ignored_pushes_do_not_construct_api(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            cases = [{**event(), "ref": "refs/heads/main"}, {**event(), "deleted": True},
                     {**event(), "forced": True},
                     {**event(), "commits": [{"id": f"{number:040x}"} for number in range(51)]}]
            for payload in cases:
                path.write_text(json.dumps(payload), encoding="utf-8")
                with self.subTest(payload=str(payload)[:100]), patch.dict(
                        os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                        sync, "GitHubApi") as api, redirect_stdout(io.StringIO()):
                    self.assertEqual(sync.main([]), 0)
                api.assert_not_called()

    def test_cli_calls_fake_api_and_propagates_issue_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            path.write_text(json.dumps(event()), encoding="utf-8")
            for fails in (False, True):
                api = FakeApi(failures={("GET", "/issues/1"): sync.ApiError("offline")} if fails else {})
                with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token"},
                                clear=True), patch.object(sync, "GitHubApi", return_value=api) as constructor, redirect_stdout(io.StringIO()):
                    self.assertEqual(sync.main([]), int(fails))
                constructor.assert_called_once_with("owner/repository", "test-token")
                self.assertTrue(api.calls)

    def test_missing_unreadable_partial_and_oversized_event_files(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            for content in (None, b'{"pull_request":', b"x" * 101):
                if content is not None:
                    path.write_bytes(content)
                with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                        sync, "MAX_EVENT_BYTES", 100), patch.object(sync, "GitHubApi") as api, redirect_stderr(io.StringIO()) as output:
                    self.assertEqual(sync.main(["--dry-run"]), 1)
                self.assertIn("ERROR devel issue sync", output.getvalue())
                api.assert_not_called()
            with patch.dict(os.environ, {}, clear=True), redirect_stderr(io.StringIO()):
                self.assertEqual(sync.main([]), 1)
            with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                    sync.os, "open", side_effect=PermissionError("unreadable")), redirect_stderr(io.StringIO()):
                self.assertEqual(sync.main([]), 1)

    def test_event_descriptor_is_regular_bounded_and_used_after_validation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            content = json.dumps(event()).encode("utf-8")
            path.write_bytes(content)
            with patch.object(sync, "MAX_EVENT_BYTES", len(content)):
                self.assertEqual(sync.read_event(path), event())
            metadata = os.stat(path)
            # Inspect the opened descriptor, including wrong type and a file
            # that grows past its initial stat size. No path is checked/reopened.
            with patch.object(sync.os, "fstat", return_value=Mock(st_mode=0)):
                with self.assertRaisesRegex(ValueError, "regular file"):
                    sync.read_event(path)
            with patch.object(sync.os, "fstat", return_value=metadata), patch.object(sync, "MAX_EVENT_BYTES", len(content) - 1):
                with self.assertRaisesRegex(ValueError, "exceeds 25 MiB"):
                    sync.read_event(path)
            with patch.object(sync.os, "fstat", return_value=Mock(st_mode=metadata.st_mode, st_size=1)), patch.object(
                    sync, "MAX_EVENT_BYTES", len(content) - 1):
                with self.assertRaisesRegex(ValueError, "exceeds 25 MiB"):
                    sync.read_event(path)


class WiringTests(unittest.TestCase):
    def test_workflow_runs_only_trusted_base_with_exact_permissions_and_trigger(self):
        workflow = (ROOT / ".github/workflows/devel-issue-sync.yml").read_text(encoding="utf-8")
        trigger = workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        self.assertEqual(trigger.strip(), "push:\n    branches: [devel]")
        permissions = workflow.split("\npermissions:\n", 1)[1].split("\nconcurrency:\n", 1)[0]
        self.assertEqual(permissions.strip(), "issues: write\n  pull-requests: read\n  contents: read")
        self.assertEqual(workflow.count("permissions:"), 1)
        self.assertNotIn("pull_request_target", workflow)
        concurrency = workflow.split("\nconcurrency:\n", 1)[1].split("\njobs:\n", 1)[0]
        self.assertEqual(concurrency.strip(), "group: devel-issue-sync\n  cancel-in-progress: false")
        self.assertIn("    timeout-minutes: 5\n", workflow)
        self.assertIn("          ref: ${{ github.sha }}\n", workflow)
        self.assertIn("          sparse-checkout: tools/ci/devel_issue_sync.py\n", workflow)
        self.assertIn("          persist-credentials: false\n", workflow)
        self.assertIn("          sparse-checkout-cone-mode: false\n", workflow)
        self.assertEqual(re.findall(r"^\s+run: (.+)$", workflow, re.MULTILINE),
                         ["python3 -I -B tools/ci/devel_issue_sync.py"])
        actions = re.findall(r"uses: (\S+)", workflow)
        self.assertEqual(len(actions), 1)
        self.assertRegex(actions[0], r"^actions/checkout@[0-9a-f]{40}$")
        self.assertIn("uses: " + actions[0], (ROOT / ".github/workflows/base-retarget.yml").read_text(encoding="utf-8"))
        self.assertNotIn(".head", workflow)
        self.assertNotIn("${{ github.event.", workflow)
        self.assertIn("          GITHUB_TOKEN: ${{ github.token }}", workflow)

    def test_registration_reaches_standalone_and_ctest_on_all_platforms(self):
        spec = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(paths)
        suite = "tools/ci/test_devel_issue_sync.py"
        self.assertEqual(paths.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "tools/ci/devel_issue_sync.py", ".github/workflows/devel-issue-sync.yml"):
            self.assertTrue(paths.needs_python(path))
            self.assertTrue(paths.needs_cpp(path))
        self.assertIn("tools/ci/devel_issue_sync.py", paths.PYTHON_MODULES)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME DevelIssueSyncContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    "${CMAKE_SOURCE_DIR}/' + suite + '")', cmake)


if __name__ == "__main__":
    unittest.main()
