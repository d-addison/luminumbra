#!/usr/bin/env python3
"""Contract tests for check_workflow_trusted_checkout.py. Run as: python3 tools/ci/test_check_workflow_trusted_checkout.py"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import math
import os
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest import mock
from pathlib import Path
sys.path.append(str(Path(__file__).resolve().parent))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = HERE / "workflow_trusted_checkout_fixtures"


# Child deadlines below are nominal; a loaded host can starve a correct child past them
# (#1902). LUMINUMBRA_TEST_TIMEOUT_SCALE multiplies them (tools/ci/ci_paths.py python-tests
# sets 10). The result never exceeds _CHILD_TIMEOUT_CAP seconds, so a genuine hang still fails.
_TIMEOUT_SCALE_VARIABLE = "LUMINUMBRA_TEST_TIMEOUT_SCALE"
_CHILD_TIMEOUT_CAP = 600


def child_timeout(nominal: float, environ=os.environ) -> float:
    raw = str(environ.get(_TIMEOUT_SCALE_VARIABLE, "")).strip()
    if not raw:
        return nominal
    try:
        scale = float(raw)
    except ValueError:
        scale = math.nan
    if not math.isfinite(scale) or scale < 1:
        raise ValueError(_TIMEOUT_SCALE_VARIABLE + " must be a finite number of at least 1")
    return min(nominal * scale, _CHILD_TIMEOUT_CAP)


SPEC = importlib.util.spec_from_file_location("check_workflow_trusted_checkout", HERE / "check_workflow_trusted_checkout.py")
assert SPEC is not None and SPEC.loader is not None
checker = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = checker
SPEC.loader.exec_module(checker)

SELF_HOSTED = "[self-hosted, windows, x64]"
WINDOWS_PROOF_IF = (
    "${{ github.event_name != 'pull_request' || (github.event.pull_request.head.repo.full_name == "
    "github.repository && contains(github.event.pull_request.labels.*.name, 'windows-proof')) }}"
)


def workflow(jobs: str, *, permissions: str = "permissions:\n  contents: read\n", on: str = "on:\n  workflow_dispatch:\n") -> str:
    return on + permissions + "jobs:\n" + textwrap.indent(textwrap.dedent(jobs), "  ")


def privileged_job(ref: str, *, extra_steps: str = "", before: str = "", job_if: str = "", name: str = "build") -> str:
    """One self-hosted job whose checkout uses `ref`; `before` steps run ahead of the checkout."""
    condition = f"    if: {job_if}\n" if job_if else ""
    return (
        f"{name}:\n{condition}    runs-on: {SELF_HOSTED}\n    steps:\n"
        + textwrap.indent(textwrap.dedent(before), "      ")
        + f"      - name: Check out\n        uses: actions/checkout@v4\n        with:\n          ref: {ref}\n"
        + textwrap.indent(textwrap.dedent(extra_steps), "      ")
    )


def findings(text: str) -> list:
    return checker.check_text(text, "wf.yml").findings


PROOF_STEP = """\
- name: Prove trusted history
  shell: pwsh
  env:
    REQUESTED: ${{ inputs.commit }}
    GH_REPO: ${{ github.repository }}
  run: |
    $ErrorActionPreference = 'Stop'
    if ($env:REQUESTED -cnotmatch '^[0-9a-f]{40}$') {
      throw 'bad sha'
    }
    $uri = "https://api.github.com/repos/$env:GH_REPO/compare/$($env:REQUESTED)...main?per_page=1"
    $result = Invoke-RestMethod -Uri $uri
    if ($result.status -notin @('ahead', 'identical')) { throw 'untrusted commit' }
"""


class GuardValueContractTests(unittest.TestCase):
    """Guards must prove the complete immutable value under the checkout's condition."""

    def document(self, expression="${{ inputs.commit }}"):
        proof = PROOF_STEP
        return checker.load_yaml(workflow(privileged_job(expression, before=proof)))

    def result(self, document):
        return checker.analyze("wf.yml", document).findings

    def test_merge_and_review_payload_sources(self):
        for source in ("pull_request.merge_commit_sha", "pull_request.head.ref", "workflow_run.head_sha",
                       "workflow_run.head_branch", "workflow_run.pull_requests.*.head.sha",
                       "merge_group.head_sha", "merge_group.head_ref", "review.commit_id",
                       "comment.commit_id", "comment.original_commit_id", "issue.pull_request.head.sha"):
            with self.subTest(source=source):
                self.assertEqual(len(findings(workflow(privileged_job("${{ github.event." + source + " }}")))), 1)
        for ref in ("${{ github.sha }}", "${{ github.ref }}", "${{ github.ref_name }}", "''",
                    "${{ github.event.pull_request.head.sha }}"):
            for condition in ("", WINDOWS_PROOF_IF):
                with self.subTest(event="merge_group", ref=ref, condition=condition):
                    self.assertEqual(len(findings(workflow(privileged_job(ref, job_if=condition),
                                                           on="on: merge_group\n"))), 1)

    def test_checkout_status_and_ignored_guard_failures(self):
        wide = "success() && " + " && ".join("inputs.x" + str(i) for i in range(13))
        for condition in (None, "success()", "${{ inputs.enabled }}", "always()", "${{ !cancelled() }}",
                          "FAILURE ()", "success() && !CANCELLED()", "success() || failure()",
                          "!success()", "success() || inputs.enabled", "success() && inputs.enabled",
                          "(success()) && !inputs.disabled", "success() && inputs.commit != ''",
                          "success() &&", wide):
            document = self.document()
            checkout = document["jobs"]["build"]["steps"][-1]
            if condition is not None:
                checkout["if"] = condition
            with self.subTest(condition=condition):
                self.assertEqual(len(self.result(document)), int(condition is not None and (any(
                    name in condition.lower() for name in ("always", "cancelled", "failure"))
                    or condition in ("!success()", "success() || inputs.enabled", "success() &&", wide))))
        for owner in ("step", "job"):
            for value in (True, "${{ true }}", "${{ inputs.ignore }}", None, "", False, "${{ false }}", "${{false}}"):
                document = self.document()
                job = document["jobs"]["build"]
                (job["steps"][0] if owner == "step" else job)["continue-on-error"] = value
                with self.subTest(owner=owner, value=value):
                    self.assertEqual(len(self.result(document)), int(value not in (False, "${{ false }}", "${{false}}")))

    def test_exact_complete_expression_and_environment_scope(self):
        for expression in ("${{ inputs.commit && 'main' }}", "${{ inputs.commit || 'main' }}",
                           "${{ format('{0}', inputs.commit) }}", "${{ fromJSON(inputs.commit) }}",
                           "prefix-${{ inputs.commit }}"):
            document = self.document()
            document["jobs"]["build"]["steps"][0]["env"]["REQUESTED"] = expression
            with self.subTest(expression=expression):
                self.assertEqual(len(self.result(document)), 1)
                document["jobs"]["build"]["steps"][-1]["with"]["ref"] = expression
                self.assertEqual(len(self.result(document)), 1)
        document = self.document()
        document["jobs"]["build"]["steps"][-1]["with"]["ref"] = "${{  inputs.commit  }}"
        self.assertEqual(self.result(document), [])
        for level in ("job", "workflow"):
            for mutation in (None, "guard-override", "checkout-override", "null-guard", "null-checkout",
                             "write-env", "action", "nested-env", "missing", "ambiguous", "unmodelled"):
                document = self.document("${{ env.TARGET }}")
                job = document["jobs"]["build"]
                guard, checkout = job["steps"]
                guard["env"]["REQUESTED"] = "${{ env.TARGET }}"
                scope = job if level == "job" else document
                scope["env"] = {"TARGET": "${{ inputs.commit }}"}
                if mutation == "guard-override":
                    guard["env"]["TARGET"] = "${{ inputs.other }}"
                elif mutation == "checkout-override":
                    checkout["env"] = {"TARGET": "${{ inputs.other }}"}
                elif mutation == "null-guard":
                    guard["env"]["TARGET"] = None
                elif mutation == "null-checkout":
                    checkout["env"] = {"TARGET": None}
                elif mutation == "write-env":
                    job["steps"].insert(1, {"run": 'echo "TARGET=$OTHER" >> "$GITHUB_ENV"'})
                elif mutation == "action":
                    job["steps"].insert(1, {"uses": "other/action@v1"})
                elif mutation == "nested-env":
                    scope["env"] = {"TARGET": "${{ env.ALIAS }}", "ALIAS": "${{ inputs.commit }}"}
                elif mutation == "missing":
                    guard["env"]["TARGET"] = "${{ inputs.commit }}"
                    scope.pop("env")
                elif mutation == "ambiguous":
                    scope["env"]["target"] = "main"
                elif mutation == "unmodelled":
                    checkout["env"] = []
                with self.subTest(level=level, mutation=mutation):
                    self.assertEqual(len(self.result(document)), int(mutation is not None))

    def test_history_requires_sha_validation_and_label_requires_head_sha(self):
        branch = workflow(privileged_job("${{ inputs.commit }}", before=PROOF_STEP.replace(
            "    if ($env:REQUESTED -cnotmatch '^[0-9a-f]{40}$') {\n      throw 'bad sha'\n    }\n", "")))
        self.assertEqual(len(findings(branch)), 1)
        self.assertEqual(self.result(self.document()), [])
        for ref in ("github.head_ref", "github.event.pull_request.head.ref", "github.event.pull_request.head.sha",
                    "github.event.pull_request.merge_commit_sha", "github.ref", "github.sha"):
            text = workflow(privileged_job("${{ " + ref + " }}", job_if=WINDOWS_PROOF_IF), on="on: pull_request\n")
            with self.subTest(ref=ref):
                self.assertEqual(len(findings(text)), int(ref != "github.event.pull_request.head.sha"))

    def test_guard_across_jobs_requires_successful_needs_and_global_scope(self):
        for dependency in (None, "prove", ["prove"], "missing", "${{ inputs.job }}"):
            for condition in (None, "success()", "always()", "${{ !cancelled() }}", "failure()", "!success()"):
                document = self.document()
                job = document["jobs"]["build"]
                guard = job["steps"].pop(0)
                document["jobs"]["prove"] = {"runs-on": "ubuntu-24.04", "steps": [guard]}
                if dependency is not None:
                    job["needs"] = dependency
                if condition is not None:
                    job["if"] = condition
                with self.subTest(dependency=dependency, condition=condition):
                    clean = dependency in ("prove", ["prove"]) and condition in (None, "success()")
                    self.assertEqual(len(self.result(document)), int(not clean))
        for ignored in ("step", "job"):
            document = self.document()
            job = document["jobs"]["build"]
            guard = job["steps"].pop(0)
            producer = {"runs-on": "ubuntu-24.04", "steps": [guard]}
            (guard if ignored == "step" else producer)["continue-on-error"] = True
            document["jobs"]["prove"] = producer
            job["needs"] = "prove"
            self.assertEqual(len(self.result(document)), 1)
        document = self.document("${{ env.TARGET }}")
        job = document["jobs"]["build"]
        guard = job["steps"].pop(0)
        guard["env"]["REQUESTED"] = "${{ env.TARGET }}"
        job["env"] = {"TARGET": "${{ inputs.commit }}"}
        document["jobs"]["prove"] = {"runs-on": "ubuntu-24.04", "env": job["env"], "steps": [guard]}
        job["needs"] = "prove"
        self.assertEqual(len(self.result(document)), 1)

    def test_all_history_paths_require_complete_fatal_sha_validation(self):
        validation = '[[ "$REQUESTED" =~ ^[0-9a-fA-F]{40}$ ]]'
        scripts = ('git merge-base --is-ancestor "$REQUESTED" origin/main',
                   '''status=$(gh api "repos/d-addison/luminumbra/compare/$REQUESTED...main" --jq '.status')
if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi''',
                   '''comparison=$(curl --fail --silent --show-error "https://api.github.com/repos/d-addison/luminumbra/compare/$REQUESTED...main")
status=$(jq -er '.status' <<< "$comparison")
if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi''')
        for script in scripts:
            for prefix, suffix, expected in ((validation + "\n", "", 0), ("", "", 1),
                                              (validation + " || true\n", "", 1),
                                              (validation.replace("REQUESTED", "OTHER") + "\n", "", 1),
                                              (validation.replace("{40}", "{1,40}") + "\n", "", 1),
                                              (validation[:-1] + "\n", "", 1),
                                              (validation + "\n", '\necho "TARGET=main" >> "$GITHUB_ENV"', 1)):
                document = self.document()
                guard = document["jobs"]["build"]["steps"][0]
                guard.update(shell="bash", run=prefix + script + suffix)
                with self.subTest(script=script, prefix=prefix, suffix=suffix):
                    self.assertEqual(len(self.result(document)), expected)

    def test_runtime_environment_changes_cannot_hide_behind_trusted_declarations(self):
        for declared in ("main", "${{ inputs.commit }}", "", None):
            document = self.document("${{ env.TARGET }}")
            job = document["jobs"]["build"]
            job["env"] = {"TARGET": declared}
            job["steps"][0]["env"]["REQUESTED"] = "${{ env.TARGET }}"
            job["steps"].insert(1, {"env": {"OTHER": "${{ inputs.other }}"},
                                   "run": 'echo "TARGET=$OTHER" >> "$GITHUB_ENV"'})
            with self.subTest(declared=declared):
                self.assertEqual(len(self.result(document)), 1)
        # An explicit trusted step binding wins over the mutable job binding.
        job["steps"][-1]["env"] = {"TARGET": "main"}
        self.assertEqual(self.result(document), [])

    def test_event_exclusion_is_proved_under_both_job_and_step_conditions(self):
        for owner in ("job", "step"):
            for condition, expected in (("github.event_name != 'pull_request'", 0),
                                        ("github.event_name == 'push'", 0),
                                        ("github.event_name != 'pull_request' || inputs.bypass", 1),
                                        ("(((", 1), ("", 1),
                                        (" && ".join("inputs.x" + str(i) for i in range(13)), 1)):
                document = checker.load_yaml(workflow(privileged_job("${{ github.sha }}"), on="on: pull_request\n"))
                job = document["jobs"]["build"]
                (job if owner == "job" else job["steps"][0])["if"] = condition
                with self.subTest(owner=owner, condition=condition):
                    self.assertEqual(len(self.result(document)), expected)


class ReaderTests(unittest.TestCase):
    def assert_flow_rejected(self, text, *, direct=False):
        # Bound every malformed-flow regression, including private-reader EOF
        # paths that formerly appended forever. The child imports this checkout.
        parse = "module._Reader('')._flow_value(sys.argv[2], 0, 0)" if direct else "module.load_yaml(sys.argv[2])"
        program = (
            "import importlib.util, sys; "
            "spec = importlib.util.spec_from_file_location('checker', sys.argv[1]); "
            "module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)\n"
            f"try: {parse}\n"
            "except module.YamlError: pass\n"
            "else: raise AssertionError('malformed flow collection accepted')\n"
        )
        result = subprocess.run(
            [sys.executable, "-I", "-B", "-c", program, str(HERE / "check_workflow_trusted_checkout.py"), text],
            capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_flow_boundaries_and_separators(self):
        for text in ('x: ["a" "b"]', 'x: {a: "b" c: "d"}', 'x: [,]',
                     'x: {,}', 'x: [1,,2]', 'x: {a: 1,,b: 2}', 'x: {a: 1, a: 2}',
                     'x: ["unterminated]', 'x: [${{ inputs.commit]', 'x: [!tag]', 'x: [:]'):
            with self.subTest(text=text):
                self.assert_flow_rejected(text)
        self.assertEqual(checker.load_yaml('x: [[], {}, {a: }, {b}, "}", ${{ inputs.commit }},]'),
                         {"x": [[], {}, {"a": None}, {"b": None}, "}", "${{ inputs.commit }}"]})
        self.assertEqual(checker.load_yaml('x: [\n  {a: [1, 2]},\n  3,\n]\n'),
                         {"x": [{"a": ["1", "2"]}, "3"]})
        for text in ("", "}", "]", ",", ":", "[", "{", "{a:", "['", "[${{ x", "[!x]"):
            with self.subTest(value=text):
                self.assert_flow_rejected(text, direct=True)
        with self.assertRaises(checker.YamlError):
            checker.load_yaml("x: " + "[" * 2000 + "]" * 2000)

    def test_malformed_flow_collections_raise_promptly(self):
        for text in ("name: [}", "x: {a: 1]", "x: [1, 2", "x: {a", "x: [[}]"):
            with self.subTest(text=text):
                self.assert_flow_rejected(text)

    def test_reads_the_block_and_flow_forms_used_by_workflows(self):
        document = checker.load_yaml(
            textwrap.dedent(
                """\
                name: Demo  # trailing comment
                on:
                  push:
                    branches: [main, devel]
                jobs:
                  a:
                    runs-on: [self-hosted, 'win dows']
                    env: {A: "x y", B: 'it''s'}
                    steps:
                      - name: One
                        run: |
                          echo "a: b"
                          # kept
                          exit 0
                      - uses: actions/checkout@v4
                        with:
                          ref: ${{ inputs.commit }}
                      - run: >-
                          folded
                          text
                      - run: 'multi
                          line'
                    list:
                    - x
                    - y: 1
                      z: ~
                """
            )
        )
        self.assertEqual(document["name"], "Demo")
        self.assertEqual(document["on"]["push"]["branches"], ["main", "devel"])
        job = document["jobs"]["a"]
        self.assertEqual(job["runs-on"], ["self-hosted", "win dows"])
        self.assertEqual(job["env"], {"A": "x y", "B": "it's"})
        self.assertEqual(job["steps"][0]["run"], 'echo "a: b"\n# kept\nexit 0\n')
        self.assertEqual(job["steps"][1]["with"]["ref"], "${{ inputs.commit }}")
        self.assertEqual(job["steps"][2]["run"], "folded text")
        self.assertEqual(job["steps"][3]["run"], "multi line")
        self.assertEqual(job["list"], ["x", {"y": "1", "z": None}])

    def test_rejects_constructs_it_does_not_model(self):
        for text in ("a: &anchor 1\n", "a: *alias\n", "a: !tag x\n", "a: 1\na: 2\n", "a: 1\n---\nb: 2\n", "a:\n  b: 1\n   c: 2\n"):
            with self.subTest(text=text), self.assertRaises(checker.YamlError):
                checker.load_yaml(text)

    def test_reads_every_repository_workflow_without_a_yaml_package(self):
        for path in checker.workflow_files(ROOT):
            with self.subTest(path=path.name):
                self.assertIsInstance(checker.load_yaml(path.read_text(encoding="utf-8"))["jobs"], dict)

    def test_agrees_with_a_full_yaml_parser_on_every_workflow_and_fixture(self):
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML is unavailable")

        def reference(value):
            if isinstance(value, dict):
                return {("on" if key is True else str(key)): reference(item) for key, item in value.items()}
            if isinstance(value, list):
                return [reference(item) for item in value]
            if value is None or isinstance(value, bool):
                return value
            return " ".join(str(value).split())

        def mine(value):
            if isinstance(value, dict):
                return {key: mine(item) for key, item in value.items()}
            if isinstance(value, list):
                return [mine(item) for item in value]
            return " ".join(value.split()) if isinstance(value, str) else value

        for path in checker.workflow_files(ROOT) + sorted(FIXTURES.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            with self.subTest(path=path.name):
                self.assertEqual(mine(checker.load_yaml(text)), reference(yaml.safe_load(text)))


class TaintSourceTests(unittest.TestCase):
    SOURCES = (
        "${{ inputs.commit }}",
        "${{ github.event.inputs.commit }}",
        "${{ github.event.pull_request.head.sha }}",
        "${{ github.head_ref }}",
        "${{ github.event.workflow_run.head_sha }}",
        "${{ github.event.client_payload.sha }}",
        "${{ inputs['commit'] }}",
        "${{ github.event.pull_request.head.sha || github.sha }}",
        "${{ format('{0}', inputs.commit) }}",
    )

    def test_each_untrusted_source_in_a_privileged_checkout_ref_is_reported(self):
        for source in self.SOURCES:
            with self.subTest(source=source):
                result = findings(workflow(privileged_job(source)))
                self.assertEqual(len(result), 1)
                self.assertEqual(result[0].field, "ref")
                self.assertEqual(result[0].job, "build")
                self.assertEqual(result[0].step, "Check out")

    def test_repository_is_also_a_checkout_sink(self):
        text = workflow(
            f"""\
            build:
              runs-on: {SELF_HOSTED}
              steps:
                - uses: actions/checkout@v4
                  with:
                    repository: ${{{{ github.event.pull_request.head.repo.full_name }}}}
            """
        )
        result = findings(text)
        self.assertEqual([item.field for item in result], ["repository"])
        self.assertEqual(result[0].atoms, ("github.event.pull_request.head.repo.full_name",))

    def test_trusted_values_are_quiet(self):
        for ref in (
            "${{ github.sha }}",
            "${{ github.event.pull_request.base.sha }}",
            "devel",
            "${{ github.event_name == 'schedule' && 'devel' || github.sha }}",
            "${{ github.event_name == 'x' && 'inputs.commit' || github.sha }}",
        ):
            with self.subTest(ref=ref):
                self.assertEqual(findings(workflow(privileged_job(ref))), [])

    def test_finding_names_workflow_job_step_and_source_expression(self):
        text = findings(workflow(privileged_job("${{ inputs.commit }}")))[0].render()
        for part in ("wf.yml", "job 'build'", "step 'Check out'", "${{ inputs.commit }}", "self-hosted"):
            self.assertIn(part, text)


class CheckoutInputTests(unittest.TestCase):
    def test_ref_input_names_are_case_insensitive(self):
        for name in ("Ref", "REF", "rEf", "ref"):
            for flow in (True, False):
                text = workflow(privileged_job("${{ inputs.commit }}"))
                text = text.replace("ref: ${{ inputs.commit }}", name + ": ${{ inputs.commit }}")
                if flow:
                    text = text.replace("with:\n            " + name + ": ${{ inputs.commit }}",
                                        "with: {" + name + ": ${{ inputs.commit }}}")
                with self.subTest(name=name, flow=flow):
                    self.assertEqual([item.field for item in findings(text)], ["ref"])
                    self.assertEqual(findings(text.replace("${{ inputs.commit }}", "devel")), [])
                    guarded = workflow(privileged_job("${{ inputs.commit }}", before=PROOF_STEP))
                    self.assertEqual(findings(guarded.replace("ref:", name + ":")), [])

    def test_repository_input_names_are_case_insensitive(self):
        for name in ("REPOSITORY", "Repository", "repository"):
            text = workflow(privileged_job("${{ github.event.pull_request.head.repo.full_name }}"))
            text = text.replace("ref:", name + ":")
            with self.subTest(name=name):
                self.assertEqual([item.field for item in findings(text)], ["repository"])

    def test_checkout_owner_and_repository_are_case_insensitive(self):
        for action in ("Actions/Checkout@v4", "ACTIONS/CHECKOUT@v4", "actions/Checkout@v4"):
            text = workflow(privileged_job("${{ inputs.commit }}"))
            with self.subTest(action=action):
                self.assertEqual(len(findings(text.replace("actions/checkout@v4", action))), 1)
        for action in ("other/checkout@v4", "actions/checkout-extra@v4", "./Actions/Checkout", "actions/checkout/path@v4"):
            with self.subTest(action=action):
                self.assertEqual(findings(text.replace("actions/checkout@v4", action)), [])

    def test_case_collisions_in_any_input_fail_closed_even_with_guards(self):
        for block in ("{ref: devel, Ref: main}", "{Ref: main, ref: devel}",
                      "{repository: base/repo, REPOSITORY: base/repo}",
                      "{fetch-depth: 1, FETCH-DEPTH: 1}", "{ref: null, REF: ''}"):
            for guard in ("", WINDOWS_PROOF_IF):
                text = workflow(privileged_job("devel", before=PROOF_STEP, job_if=guard))
                text = text.replace("with:\n            ref: devel", "with: " + block)
                with self.subTest(block=block, guard=guard):
                    result = findings(text)
                    self.assertEqual(len(result), 1)
                    self.assertEqual(result[0].field, "with")
                    self.assertIn("ambiguous", result[0].render())


class PullRequestDefaultTests(unittest.TestCase):
    DEFAULTS = (None, {}, {"ref": None}, {"ref": ""}, {"Ref": "  "}, {"ref": "${{ '' }}"},
                {"repository": "${{ github.repository }}"}, {"ref": "", "repository": "base/repo"})
    CONTEXT_REFS = ("github.sha", "github.ref", "github.ref_name", "github.head_ref")
    EVENTS = ("pull_request", "pull_request_review", "pull_request_review_comment", "workflow_call")

    def document(self, inputs=None, *, event="pull_request", condition="", before=""):
        document = checker.load_yaml(workflow(privileged_job("devel", job_if=condition, before=before), on="on: " + event + "\n"))
        checkout = document["jobs"]["build"]["steps"][-1]
        checkout.pop("with")
        if inputs is not None:
            checkout["with"] = inputs
        return document

    def result(self, document):
        return checker.analyze("wf.yml", document).findings

    def test_missing_and_empty_refs_are_untrusted_on_each_pull_request_event(self):
        for event in self.EVENTS:
            for inputs in self.DEFAULTS:
                with self.subTest(event=event, inputs=inputs):
                    result = self.result(self.document(inputs, event=event))
                    self.assertEqual([item.field for item in result], ["ref"])
                    self.assertEqual((result[0].job, result[0].step), ("build", "Check out"))

    def test_context_refs_are_untrusted_on_each_pull_request_event(self):
        for event in self.EVENTS:
            for ref in self.CONTEXT_REFS:
                for expression in ("${{ " + ref + " }}", "${{ " + ref.upper() + " }}",
                                   "${{ " + ref.replace(".", "['") + "'] }}",
                                   "${{ format('{0}', " + ref + ") }}"):
                    for name in ("ref", "Ref"):
                        with self.subTest(event=event, expression=expression, name=name):
                            self.assertEqual(len(self.result(self.document({name: expression}, event=event))), 1)
                for literal in (ref, ref.replace(".", "[") + "]"):
                    with self.subTest(event=event, literal=literal):
                        self.assertEqual(self.result(self.document({"ref": "${{ '" + literal + "' }}"}, event=event)), [])

    def test_defaults_and_context_refs_need_privilege(self):
        for inputs in self.DEFAULTS + tuple({"ref": "${{ " + ref + " }}"} for ref in self.CONTEXT_REFS):
            document = self.document(inputs)
            self.assertEqual(len(self.result(document)), 1)
            job = document["jobs"]["build"]
            job["runs-on"] = "ubuntu-24.04"
            self.assertEqual(self.result(document), [])
            job["permissions"] = {"contents": "write"}
            self.assertEqual(len(self.result(document)), 1)

    def test_non_pull_request_defaults_remain_quiet(self):
        self.assertEqual(len(self.result(self.document())), 1)
        for event in ("push", "workflow_dispatch", "schedule", "release", "workflow_run", "pull_request_target"):
            for inputs in self.DEFAULTS + tuple({"ref": "${{ " + ref + " }}"} for ref in self.CONTEXT_REFS[:-1]):
                with self.subTest(event=event, inputs=inputs):
                    self.assertEqual(self.result(self.document(inputs, event=event)), [])
        head = {"ref": "${{ github.event.pull_request.head.sha }}"}
        self.assertEqual(len(self.result(self.document(head, event="pull_request_target"))), 1)

    def test_trigger_forms_and_mixed_events_keep_default_taint(self):
        for trigger in ("pull_request", ["push", "pull_request"], {"pull_request": None},
                        {"push": None, "pull_request_review": {"types": ["submitted"]}},
                        {"workflow_call": None, "push": None}, {"pull_request_target": None, "pull_request": None}):
            document = self.document()
            document["on"] = trigger
            with self.subTest(trigger=trigger):
                self.assertEqual(len(self.result(document)), 1)
        for trigger in (None, [], {}, {"unknown_event": None}):
            document["on"] = trigger
            with self.subTest(trigger=trigger):
                self.assertEqual(self.result(document), [])

    def test_label_guard_never_covers_defaults_or_mutable_context_refs(self):
        inputs_list = self.DEFAULTS + tuple({"ref": "${{ " + ref + " }}"} for ref in self.CONTEXT_REFS)
        strict = ("github.event.pull_request.head.repo.full_name == github.repository && "
                  "contains(github.event.pull_request.labels.*.name, 'windows-proof')")
        for event in self.EVENTS:
            for inputs in inputs_list:
                for condition in (WINDOWS_PROOF_IF, strict):
                    with self.subTest(event=event, inputs=inputs, condition=condition):
                        self.assertEqual(len(self.result(self.document(inputs, event=event, condition=condition))), 1)

    def test_incomplete_and_unmodelled_label_guards_do_not_clear_defaults(self):
        for condition in ("", "(((", "contains(github.event.pull_request.labels.*.name, 'windows-proof')",
                          "github.event.pull_request.head.repo.full_name == github.repository",
                          WINDOWS_PROOF_IF[4:-3] + " || inputs.bypass"):
            with self.subTest(condition=condition):
                self.assertEqual(len(self.result(self.document(condition=condition))), 1)

    def test_history_proof_cannot_clear_a_default_ref(self):
        for ref in self.CONTEXT_REFS:
            proof = PROOF_STEP.replace("inputs.commit", ref)
            with self.subTest(ref=ref):
                self.assertEqual(len(self.result(self.document(before=proof))), 1)
                self.assertEqual(self.result(self.document({"ref": "${{ " + ref + " }}"}, before=proof)), [])
                partial = proof.replace("if ($result.status", "# if ($result.status")
                self.assertEqual(len(self.result(self.document({"ref": "${{ " + ref + " }}"}, before=partial))), 1)

    def test_context_taint_is_traced_through_env_and_outputs(self):
        for ref in self.CONTEXT_REFS:
            document = self.document({"ref": "${{ env.TARGET }}"})
            job = document["jobs"]["build"]
            job["env"] = {"TARGET": "${{ " + ref + " }}"}
            self.assertEqual(len(self.result(document)), 1)
            job["if"] = WINDOWS_PROOF_IF
            self.assertEqual(len(self.result(document)), 1)
            job.pop("if")
            job["steps"].insert(0, {"id": "pick", "env": job.pop("env"), "run": 'echo "sha=$TARGET" >> "$GITHUB_OUTPUT"'})
            job["steps"][-1]["with"]["ref"] = "${{ needs.plan.outputs.commit }}"
            document["jobs"]["plan"] = {"runs-on": "ubuntu-24.04", "steps": [job["steps"].pop(0)],
                                       "outputs": {"commit": "${{ steps.pick.outputs.sha }}"}}
            self.assertEqual(len(self.result(document)), 1)


class TransitiveTaintTests(unittest.TestCase):
    def test_needs_output_that_reaches_a_step_output_that_reads_an_input(self):
        text = workflow(
            f"""\
            plan:
              runs-on: ubuntu-24.04
              outputs:
                commit: ${{{{ steps.pick.outputs.sha }}}}
              steps:
                - id: pick
                  env:
                    REQUESTED: ${{{{ inputs.commit }}}}
                  run: echo "sha=$REQUESTED" >> "$GITHUB_OUTPUT"
            """
        ) + textwrap.indent(privileged_job("${{ needs.plan.outputs.commit }}").replace("build:", "build:\n    needs: plan", 1), "  ")
        result = findings(text)
        self.assertEqual(len(result), 1)
        self.assertEqual(result[0].atoms, ("inputs.commit",))
        self.assertEqual(result[0].expression, "${{ needs.plan.outputs.commit }}")

    def test_needs_chain_across_two_jobs(self):
        text = workflow(
            """\
            first:
              runs-on: ubuntu-24.04
              outputs:
                sha: ${{ github.event.pull_request.head.sha }}
              steps:
                - run: echo
            second:
              needs: first
              runs-on: ubuntu-24.04
              outputs:
                sha: ${{ needs.first.outputs.sha }}
              steps:
                - run: echo
            """
        ) + textwrap.indent(privileged_job("${{ needs.second.outputs.sha }}").replace("build:", "build:\n    needs: second", 1), "  ")
        result = findings(text)
        self.assertEqual([item.atoms for item in result], [("github.event.pull_request.head.sha",)])

    def test_step_output_in_the_same_job_from_inline_expression_in_run(self):
        text = workflow(
            privileged_job(
                "${{ steps.pick.outputs.sha }}",
                before="""\
                - id: pick
                  run: echo "sha=${{ github.head_ref }}" >> "$GITHUB_OUTPUT"
                """,
            )
        )
        self.assertEqual([item.atoms for item in findings(text)], [("github.head_ref",)])

    def test_step_output_from_with_input_of_an_action_step(self):
        text = workflow(
            privileged_job(
                "${{ steps.pick.outputs.value }}",
                before="""\
                - id: pick
                  uses: some/action@v1
                  with:
                    ref: ${{ github.event.workflow_run.head_branch }}
                """,
            )
        )
        self.assertEqual([item.atoms for item in findings(text)],
                         [("github.event.workflow_run.head_branch", "unresolved steps.pick.outputs.value")])

    def test_env_context_at_step_job_and_workflow_level(self):
        for scope in ("step", "job", "workflow"):
            with self.subTest(scope=scope):
                step_env = "        env:\n          TARGET: ${{ inputs.commit }}\n" if scope == "step" else ""
                job_env = "    env:\n      TARGET: ${{ inputs.commit }}\n" if scope == "job" else ""
                top_env = "env:\n  TARGET: ${{ inputs.commit }}\n" if scope == "workflow" else ""
                text = (
                    "on:\n  workflow_dispatch:\npermissions:\n  contents: read\n" + top_env + "jobs:\n  build:\n"
                    f"    runs-on: {SELF_HOSTED}\n" + job_env + "    steps:\n      - uses: actions/checkout@v4\n"
                    + step_env + "        with:\n          ref: ${{ env.TARGET }}\n"
                )
                self.assertEqual([item.atoms for item in findings(text)], [("inputs.commit",)])

    def test_matrix_values_from_an_untrusted_expression(self):
        text = workflow(
            f"""\
            build:
              runs-on: {SELF_HOSTED}
              strategy:
                matrix:
                  sha: ${{{{ fromJSON(inputs.shas) }}}}
              steps:
                - uses: actions/checkout@v4
                  with:
                    ref: ${{{{ matrix.sha }}}}
            """
        )
        self.assertEqual([item.atoms for item in findings(text)], [("inputs.shas",)])

    def test_trusted_chains_are_quiet(self):
        text = workflow(
            """\
            plan:
              runs-on: ubuntu-24.04
              outputs:
                commit: ${{ steps.plan.outputs.commit }}
              steps:
                - id: plan
                  env:
                    QUALIFIED: ${{ github.sha }}
                  run: echo "commit=$QUALIFIED" >> "$GITHUB_OUTPUT"
            """
        ) + textwrap.indent(privileged_job("${{ needs.plan.outputs.commit }}").replace("build:", "build:\n    needs: plan", 1), "  ")
        self.assertEqual(findings(text), [])

    def test_a_cycle_does_not_loop_and_unresolved_outputs_are_not_trusted(self):
        cycle = workflow(
            """\
            a:
              runs-on: ubuntu-24.04
              outputs:
                x: ${{ needs.a.outputs.x }}
              steps:
                - run: echo
            """
        ) + textwrap.indent(privileged_job("${{ needs.a.outputs.x }}"), "  ")
        self.assertEqual(len(findings(cycle)), 1)
        missing = workflow(privileged_job("${{ needs.ghost.outputs.sha }}"))
        self.assertEqual([item.atoms for item in findings(missing)], [("unresolved needs.ghost.outputs.sha",)])


class PrivilegeTests(unittest.TestCase):
    def run_job(self, header: str, *, top: str = "permissions:\n  contents: read\n") -> list:
        text = workflow(
            f"build:\n{textwrap.indent(header, '  ')}\n  steps:\n    - uses: actions/checkout@v4\n      with:\n"
            "        ref: ${{ inputs.commit }}\n",
            permissions=top,
        )
        return findings(text)

    def test_non_privileged_job_is_quiet_even_with_an_untrusted_ref(self):
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04"), [])
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04\npermissions:\n  contents: read\n  actions: read"), [])
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04\npermissions: {}"), [])
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04\npermissions: read-all"), [])

    def test_self_hosted_runner_forms_are_privileged(self):
        for header in (
            "runs-on: self-hosted",
            "runs-on: [self-hosted, linux]",
            "runs-on:\n  - Self-Hosted\n  - linux",
            "runs-on:\n  group: ci-runners",
        ):
            with self.subTest(header=header):
                self.assertEqual(len(self.run_job(header)), 1)

    def test_runs_on_expression_that_selects_labels_is_privileged(self):
        result = self.run_job("runs-on: ${{ fromJSON(inputs.runner) }}")
        self.assertEqual(len(result), 1)
        self.assertIn("can select runner labels", result[0].reasons[0])

    def test_matrix_runner_is_privileged_only_when_a_value_is_not_a_hosted_label(self):
        hosted = (
            "runs-on: ${{ matrix.os }}\nstrategy:\n  matrix:\n    os: [ubuntu-24.04, windows-2025]"
        )
        self.assertEqual(self.run_job(hosted), [])
        selfhosted = "runs-on: ${{ matrix.os }}\nstrategy:\n  matrix:\n    os: [ubuntu-24.04, self-hosted]"
        self.assertEqual(len(self.run_job(selfhosted)), 1)
        self.assertEqual(len(self.run_job("runs-on: ${{ matrix.os }}")), 1)

    def test_any_write_permission_is_privileged_including_id_token(self):
        for scope in ("contents", "id-token", "attestations", "issues", "pull-requests"):
            with self.subTest(scope=scope):
                result = self.run_job(f"runs-on: ubuntu-24.04\npermissions:\n  {scope}: write")
                self.assertEqual(len(result), 1)
                self.assertIn(f"permissions: {scope}: write", result[0].reasons)
        self.assertEqual(len(self.run_job("runs-on: ubuntu-24.04\npermissions: write-all")), 1)

    def test_workflow_level_write_is_inherited_and_a_job_block_overrides_it(self):
        top = "permissions:\n  contents: write\n"
        self.assertEqual(len(self.run_job("runs-on: ubuntu-24.04", top=top)), 1)
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04\npermissions:\n  contents: read", top=top), [])

    def test_undeclared_permissions_fall_back_to_the_default_token_and_are_privileged(self):
        self.assertEqual(len(self.run_job("runs-on: ubuntu-24.04", top="")), 1)
        self.assertEqual(self.run_job("runs-on: ubuntu-24.04\npermissions:\n  contents: read", top=""), [])

    def test_jobs_without_steps_are_skipped(self):
        text = workflow(
            "call:\n  uses: ./.github/workflows/other.yml\n  with:\n    runner: ${{ inputs.runner }}\n"
            "  permissions:\n    id-token: write\n"
        )
        self.assertEqual(findings(text), [])


class StepGuardTests(unittest.TestCase):
    def test_guard_step_before_the_checkout_that_proves_main_history_is_quiet(self):
        self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=PROOF_STEP))), [])

    def test_bash_merge_base_guard_is_quiet(self):
        guard = """\
        - name: Prove trusted history
          shell: bash
          env:
            COMMIT: ${{ inputs.commit }}
          run: |
            [[ "$COMMIT" =~ ^[0-9a-fA-F]{40}$ ]]
            git fetch --no-tags origin main
            git merge-base --is-ancestor "$COMMIT" origin/main
        """
        self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=guard))), [])

    def bash_findings(self, script, shell="bash", runner="ubuntu-24.04", defaults="", extra_env=""):
        script = '[[ "$REQUESTED_COMMIT" =~ ^[0-9a-fA-F]{40}$ ]]\n' + script
        guard = (
            "- name: Prove trusted history\n"
            + (f"  shell: {shell}\n" if shell is not None else "")
            + "  env:\n    REQUESTED_COMMIT: ${{ inputs.commit }}\n"
            + textwrap.indent(extra_env, "    ")
            + "  run: |\n"
            + textwrap.indent(script + "\n", "    ")
        )
        job = privileged_job("${{ inputs.commit }}", before=guard).replace(SELF_HOSTED, runner)
        return findings(workflow(job, permissions="permissions: write-all\n" + defaults))

    def test_bash_proof_must_be_a_fatal_command_using_the_received_value(self):
        proof = 'git merge-base --is-ancestor "$REQUESTED_COMMIT" origin/main'
        for script in (
            proof + " || true", proof + " || :", proof + " || echo bad",
            proof + "; true", proof + " && echo ok", proof + " | cat", proof + " &",
            "set +e\n" + proof, "set +o errexit\n" + proof,
            "if " + proof + "; then echo ok; fi",
            "if ! " + proof + "; then echo bad; fi",
            "echo $REQUESTED_COMMIT\n" + proof.replace("REQUESTED_COMMIT", "OTHER"),
            "(\n" + proof + "\n)", "for x in 1; do\n" + proof + "\ndone",
            "exit 0\n" + proof, "REQUESTED_COMMIT=main\n" + proof,
            "echo '\n" + proof + "\n'", "cat <<'EOF'\n" + proof + "\nEOF",
            "if ! " + proof + "; then exit 0; fi",
            "if ! " + proof + "; then false; echo ok; fi",
            "if ! " + proof + "; then exit 256; fi",
            "if ! " + proof + "; then\n  exit 0\nfi",
            "if ! " + proof + "; then\n  echo bad\nfi",
            "if ! " + proof + "; then\n  exit 1\nelse\n  true\nfi",
            proof.replace('"$REQUESTED_COMMIT"', '"$REQUESTED_COMMIT'),
            proof.replace('origin/main', 'origin/main"'),
            proof.replace('origin/main', 'origin/maintopic'),
        ):
            with self.subTest(script=script):
                self.assertEqual(len(self.bash_findings(script)), 1)
        for script in (proof, "if ! " + proof + "; then exit 1; fi",
                       "if ! " + proof + "; then\n  exit 2\nfi",
                       "if ! " + proof + "; then\n  false\nfi",
                       "set -euo pipefail\n" + proof.replace('"$REQUESTED_COMMIT"', '"${REQUESTED_COMMIT}"'),
                       proof.replace('origin/main', "'refs/remotes/origin/devel'")):
            with self.subTest(script=script):
                self.assertEqual(self.bash_findings(script), [])

    def test_effective_shell_must_enforce_the_proof(self):
        proof = 'git merge-base --is-ancestor "$REQUESTED_COMMIT" origin/main'
        for shell in ("bash {0}", "sh {0}", "bash -e {0}", "pwsh", "sh", "${{ inputs.shell }}"):
            with self.subTest(shell=shell):
                self.assertEqual(len(self.bash_findings(proof, shell=shell)), 1)
        self.assertEqual(self.bash_findings(proof, shell=None), [])
        for runner in ("windows-2022", "macos-14", "${{ inputs.runner }}", "[self-hosted, x64]"):
            with self.subTest(runner=runner):
                self.assertEqual(len(self.bash_findings(proof, shell=None, runner=runner)), 1)
        self.assertEqual(self.bash_findings(proof, shell=None, runner="[self-hosted, linux, x64]"), [])
        defaults = "defaults:\n  run:\n    shell: bash {0}\n"
        self.assertEqual(len(self.bash_findings(proof, shell=None, defaults=defaults)), 1)
        self.assertEqual(self.bash_findings(proof, shell="bash", defaults=defaults), [])

    def test_job_shell_overrides_workflow_default_and_step_overrides_job(self):
        proof = 'git merge-base --is-ancestor "$REQUESTED_COMMIT" origin/main'
        for default, step_shell, expected in (("bash", None, 0), ("bash {0}", None, 1),
                                             ("pwsh", None, 1), ("bash {0}", "bash", 0)):
            with self.subTest(default=default, step_shell=step_shell):
                step = {"run": '[[ "$REQUESTED_COMMIT" =~ ^[0-9a-fA-F]{40}$ ]]\n' + proof, "env": {"REQUESTED_COMMIT": "${{ inputs.commit }}"}}
                if step_shell is not None:
                    step["shell"] = step_shell
                job = {"runs-on": "windows-2022", "defaults": {"run": {"shell": default}},
                       "steps": [step, {"uses": "actions/checkout@v4", "with": {"ref": "${{ inputs.commit }}"}}]}
                document = {"permissions": "write-all", "defaults": {"run": {"shell": "bash {0}"}}, "jobs": {"job": job}}
                self.assertEqual(len(checker.analyze("wf.yml", document).findings), expected)

    def test_bash_api_status_must_be_from_the_compare_response_and_exit_on_rejection(self):
        gh = '''status=$(gh api "repos/d-addison/luminumbra/compare/$REQUESTED_COMMIT...main" --jq '.status')'''
        curl = '''comparison=$(curl --fail --silent --show-error "https://api.github.com/repos/d-addison/luminumbra/compare/$REQUESTED_COMMIT...main")\nstatus=$(jq -er '.status' <<< "$comparison")'''
        reject = 'if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi'
        for request in (gh, curl):
            script = request + "\n" + reject
            with self.subTest(request=request):
                self.assertEqual(self.bash_findings(script), [])
                self.assertEqual(self.bash_findings(script.replace("then exit 1; fi", "then\n  exit 2\nfi")), [])
            for bad in (request, request + "\ntrue", script.replace("exit 1", "exit 0"),
                        script.replace("exit 1", "exit 256"), script.replace("exit 1", "echo bad"),
                        script.replace('"$status"', '"$other"'), "set +e\n" + script,
                        script.replace("$REQUESTED_COMMIT", "$OTHER") + "\necho $REQUESTED_COMMIT",
                        script.replace("then exit 1; fi", "then\n  exit 0\nfi"),
                        request + "\n" + reject[:-1], request + "\n" + reject.replace(" != ", " == ")):
                with self.subTest(bad=bad):
                    self.assertEqual(len(self.bash_findings(bad)), 1)
        self.assertEqual(len(self.bash_findings((curl + "\n" + reject).replace("api.github.com", "example.invalid"))), 1)

    def test_api_proof_requires_the_request_and_a_fatal_response_check(self):
        for guard in (
            PROOF_STEP.replace("    if ($result.status", "    # if ($result.status"),
            PROOF_STEP.replace("Invoke-RestMethod -Uri $uri", "Invoke-RestMethod -Uri $uri -ErrorAction SilentlyContinue"),
            PROOF_STEP.replace("Invoke-RestMethod -Uri $uri", "Invoke-RestMethod -Uri $uri -ErrorAction Ignore"),
            PROOF_STEP.replace("Invoke-RestMethod -Uri $uri", "Invoke-RestMethod -Uri $uri -ErrorAction Continue"),
            PROOF_STEP.replace("    $ErrorActionPreference = 'Stop'\n", ""),
            PROOF_STEP.replace("    $result =", "    try {\n    $result =") + "    } catch {}\n",
            PROOF_STEP.replace("throw 'untrusted commit'", "Write-Host 'untrusted commit'"),
            PROOF_STEP.replace("throw 'untrusted commit'", "exit 0"),
            PROOF_STEP.replace("$result.status", "$other.status"),
            PROOF_STEP.replace("-notin", "-in"),
            PROOF_STEP.replace("$($env:REQUESTED)", "main") + "    Write-Host $env:REQUESTED\n",
            PROOF_STEP.replace("    $result =", "    $uri = 'https://example.invalid'\n    $result ="),
            PROOF_STEP.replace("    if ($result", "    $result = @{status='ahead'}\n    if ($result"),
            PROOF_STEP.replace("    $uri =", "    exit 0\n    $uri ="),
            PROOF_STEP.replace("  shell: pwsh", "  shell: pwsh {0}"),
            PROOF_STEP.replace("-Uri $uri", "-Uri $other"),
            PROOF_STEP.replace("$uri =", "$env:REQUESTED = 'main'\n    $uri ="),
            PROOF_STEP.replace("throw 'untrusted commit'", 'throw "$(exit 0)"'),
            PROOF_STEP.replace("throw 'untrusted commit'", 'throw "bad"; exit 0'),
            PROOF_STEP.replace("main?", "maintopic?"),
            PROOF_STEP.replace("api.github.com", "example.invalid"),
            PROOF_STEP + "    trap { continue }\n",
            PROOF_STEP.replace(
                "    if ($result.status -notin @('ahead', 'identical')) { throw 'untrusted commit' }",
                "    if ($result.status -notin @('ahead', 'identical')) {\n      throw 'untrusted commit'\n    }\n    trap { continue }"),
        ):
            with self.subTest(guard=guard):
                self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=guard)))), 1)
        self.assertEqual(len(self.bash_findings('curl "https://api.github.com/repos/x/compare/$REQUESTED_COMMIT...main"')), 1)
        self.assertEqual(len(self.bash_findings('gh api "repos/x/compare/$REQUESTED_COMMIT...devel"')), 1)
        for ending in ("exit 1", "exit -1", 'throw "bad $env:REQUESTED"'):
            with self.subTest(ending=ending):
                guard = PROOF_STEP.replace("throw 'untrusted commit'", ending)
                self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=guard))), [])
        explicit_stop = PROOF_STEP.replace("Invoke-RestMethod -Uri $uri", "Invoke-RestMethod -Uri $uri -ErrorAction Stop")
        self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=explicit_stop))), [])
        different_case = PROOF_STEP.replace("$($env:REQUESTED)", "$($env:requested)")
        linux_job = privileged_job("${{ inputs.commit }}", before=different_case).replace(
            SELF_HOSTED, "ubuntu-24.04").replace("    steps:\n", "    env:\n      requested: main\n    steps:\n")
        self.assertEqual(len(findings(workflow(linux_job, permissions="permissions: write-all\n"))), 1)
        self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=PROOF_STEP.replace(
            "...main?", "...MAIN?"))))), 1)
        for length in range(1, len(PROOF_STEP.splitlines())):
            partial = "\n".join(PROOF_STEP.splitlines()[:length]) + "\n"
            with self.subTest(partial=partial):
                self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=partial)))), 1)

    def test_missing_or_unknown_guard_metadata_is_not_trusted(self):
        proof = ('[[ "$REQUESTED_COMMIT" =~ ^[0-9a-fA-F]{40}$ ]]\n'
                 'git merge-base --is-ancestor "$REQUESTED_COMMIT" origin/main')
        variants = ({"run": None}, {"run": ""}, {"env": None}, {"env": {}},
                    {"env": {"BAD-NAME": "${{ inputs.commit }}"}}, {"shell": None},
                    {"env": {"REQUESTED_COMMIT": "${{ inputs.commit }}", "requested_commit": "main"}},
                    {"continue-on-error": "${{ inputs.ignore }}"}, {"if": "always()"})
        for patch in variants:
            step = {"shell": "bash", "run": proof, "env": {"REQUESTED_COMMIT": "${{ inputs.commit }}"}, **patch}
            job = {"runs-on": "ubuntu-24.04", "steps": [step, {"uses": "actions/checkout@v4", "with": {"ref": "${{ inputs.commit }}"}}]}
            with self.subTest(patch=patch):
                self.assertEqual(len(checker.analyze("wf.yml", {"permissions": "write-all", "jobs": {"j": job}}).findings), 1)
        for defaults in (None, [], {"run": None}, {"run": []}, {"run": {"shell": []}}):
            step = {"run": proof, "env": {"REQUESTED_COMMIT": "${{ inputs.commit }}"}}
            job = {"runs-on": "ubuntu-24.04", "defaults": defaults,
                   "steps": [step, {"uses": "actions/checkout@v4", "with": {"ref": "${{ inputs.commit }}"}}]}
            with self.subTest(defaults=defaults):
                self.assertEqual(len(checker.analyze("wf.yml", {"permissions": "write-all", "jobs": {"j": job}}).findings), 1)

    def test_guard_that_checks_a_different_value_is_still_red(self):
        different = PROOF_STEP.replace("${{ inputs.commit }}", "${{ inputs.other }}")
        result = findings(workflow(privileged_job("${{ inputs.commit }}", before=different)))
        self.assertEqual([item.atoms for item in result], [("inputs.commit",)])

    def test_guard_that_receives_the_value_but_never_reads_it_is_red(self):
        unused = PROOF_STEP.replace("$($env:REQUESTED)", "deadbeef")
        self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=unused)))), 1)

    def test_guard_placed_after_the_checkout_is_still_red(self):
        text = workflow(privileged_job("${{ inputs.commit }}", extra_steps=PROOF_STEP))
        self.assertEqual(len(findings(text)), 1)

    def test_guard_in_another_job_is_still_red(self):
        other = "prove:\n  runs-on: ubuntu-24.04\n  steps:\n" + textwrap.indent(PROOF_STEP, "    ")
        text = workflow(other) + textwrap.indent(privileged_job("${{ inputs.commit }}"), "  ")
        self.assertEqual(len(findings(text)), 1)

    def test_a_check_that_does_not_prove_trusted_history_is_red(self):
        format_only = """\
        - name: Validate format
          shell: pwsh
          env:
            REQUESTED_COMMIT: ${{ inputs.commit }}
          run: |
            if ($env:REQUESTED_COMMIT -cnotmatch '^[0-9a-f]{40}$') { throw 'bad sha' }
        """
        self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=format_only)))), 1)
        wrong_branch = PROOF_STEP.replace("...main?", "...feature?")
        self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=wrong_branch)))), 1)
        commented = PROOF_STEP.replace("    $uri", "    # compare/x...main\n    $uri").replace("compare/$(", "compare-$(")
        self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=commented)))), 1)

    def test_a_guard_that_can_be_skipped_or_ignored_is_red(self):
        for variant in (
            PROOF_STEP.replace("  shell: pwsh\n", "  shell: pwsh\n  continue-on-error: true\n"),
            PROOF_STEP.replace("  shell: pwsh\n", "  shell: pwsh\n  if: github.event_name == 'push'\n"),
        ):
            with self.subTest(variant=variant):
                self.assertEqual(len(findings(workflow(privileged_job("${{ inputs.commit }}", before=variant)))), 1)
        always = PROOF_STEP.replace("  shell: pwsh\n", "  shell: pwsh\n  if: ${{ success() }}\n")
        self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=always))), [])

    def test_guard_may_receive_the_traced_reference_itself(self):
        text = workflow(
            """\
            plan:
              runs-on: ubuntu-24.04
              outputs:
                commit: ${{ inputs.commit }}
              steps:
                - run: echo
            """
        ) + textwrap.indent(
            privileged_job(
                "${{ needs.plan.outputs.commit }}",
                before=PROOF_STEP.replace("${{ inputs.commit }}", "${{ needs.plan.outputs.commit }}"),
            ).replace("build:", "build:\n    needs: plan", 1),
            "  ",
        )
        self.assertEqual(findings(text), [])

    def test_guard_covers_only_the_values_it_receives(self):
        text = workflow(
            privileged_job("${{ inputs.commit }}", before=PROOF_STEP).replace(
                "ref: ${{ inputs.commit }}", "ref: ${{ inputs.commit }}\n          repository: ${{ inputs.repo }}"
            )
        )
        result = findings(text)
        self.assertEqual([(item.field, item.atoms) for item in result], [("repository", ("inputs.repo",))])


class LabelGuardTests(unittest.TestCase):
    PR_HEAD = "${{ github.event.pull_request.head.sha }}"
    PR_TRIGGER = "on:\n  pull_request:\n"

    def run_if(self, condition: str, ref: str = PR_HEAD, on: str = PR_TRIGGER) -> list:
        return findings(workflow(privileged_job(ref, job_if=condition), on=on))

    def test_windows_proof_pattern_is_quiet(self):
        self.assertEqual(self.run_if(WINDOWS_PROOF_IF), [])
        self.assertEqual(len(self.run_if(WINDOWS_PROOF_IF, "${{ github.head_ref }}")), 1)

    def test_only_exact_trust_labels_authorize_pull_request_heads(self):
        for label, expected in (("windows-proof", 0), ("bug", 1), ("Windows-Proof", 1),
                                ("windows -proof", 1), (" windows-proof", 1),
                                ("windows-proof ", 1), ("windows-proof-extra", 1), ("", 1)):
            condition = (
                "github.event.pull_request.head.repo.full_name == github.repository && "
                f"contains(github.event.pull_request.labels.*.name, '{label}')"
            )
            for ref in (self.PR_HEAD, "", "${{ github.sha }}"):
                with self.subTest(label=label, ref=ref):
                    self.assertEqual(len(self.run_if(condition, ref)), expected if ref == self.PR_HEAD else 1)

    def test_untrusted_label_disjunction_does_not_authorize_checkout(self):
        repo = "github.event.pull_request.head.repo.full_name == github.repository"
        bug = "contains(github.event.pull_request.labels.*.name, 'bug')"
        trust = "contains(github.event.pull_request.labels.*.name, 'windows-proof')"
        for labels in (f"{bug} || {trust}", f"{trust} || {bug}"):
            with self.subTest(labels=labels):
                self.assertEqual(len(self.run_if(f"{repo} && ({labels})")), 1)
        self.assertEqual(self.run_if(f"{repo} && {bug} && {trust}"), [])

    def test_trust_label_syntax_keeps_context_case_and_spacing_support(self):
        condition = (
            "GITHUB.EVENT.PULL_REQUEST.HEAD.REPO.FULL_NAME == GITHUB.REPOSITORY && "
            "CONTAINS ( GITHUB . EVENT . PULL_REQUEST . LABELS . * . NAME , 'windows-proof' )"
        )
        self.assertEqual(self.run_if(condition), [])

    def test_extra_conjuncts_keep_the_guard(self):
        condition = "${{ " + WINDOWS_PROOF_IF[4:-3] + " && needs.changes.result == 'success' && !cancelled() }}"
        self.assertEqual(self.run_if(condition), [])

    def test_missing_label_is_red(self):
        condition = "github.event.pull_request.head.repo.full_name == github.repository"
        self.assertEqual(len(self.run_if(condition)), 1)

    def test_missing_same_repository_check_is_red(self):
        condition = "contains(github.event.pull_request.labels.*.name, 'windows-proof')"
        self.assertEqual(len(self.run_if(condition)), 1)

    def test_label_or_same_repository_is_red(self):
        condition = (
            "github.event.pull_request.head.repo.full_name == github.repository || "
            "contains(github.event.pull_request.labels.*.name, 'windows-proof')"
        )
        self.assertEqual(len(self.run_if(condition)), 1)

    def test_an_unrelated_disjunct_defeats_the_guard(self):
        condition = "(" + WINDOWS_PROOF_IF[4:-3] + ") || github.event.pull_request.draft == false"
        self.assertEqual(len(self.run_if(condition)), 1)

    def test_a_job_without_an_if_is_red(self):
        self.assertEqual(len(self.run_if("")), 1)

    def test_label_guard_does_not_cover_dispatch_or_payload_sources(self):
        for ref in ("${{ inputs.commit }}", "${{ github.event.client_payload.sha }}", "${{ github.event.workflow_run.head_sha }}"):
            with self.subTest(ref=ref):
                self.assertEqual(len(self.run_if(WINDOWS_PROOF_IF, ref)), 1)

    def test_pull_request_target_trigger_needs_the_guard_to_hold_there_too(self):
        both = "on:\n  pull_request:\n  pull_request_target:\n"
        self.assertEqual(len(self.run_if(WINDOWS_PROOF_IF, on=both)), 1)
        strict = (
            "github.event.pull_request.head.repo.full_name == github.repository && "
            "contains(github.event.pull_request.labels.*.name, 'windows-proof')"
        )
        self.assertEqual(self.run_if(strict, on=both), [])

    def test_unparsable_conditions_are_not_trusted(self):
        for condition in ("(((", "github.event.pull_request.head.repo.full_name == github.repository &&", "&& x"):
            with self.subTest(condition=condition):
                self.assertFalse(checker.label_guard_holds(condition))

    def test_label_guard_and_step_guard_compose_per_source(self):
        text = workflow(
            privileged_job(
                "${{ github.event.pull_request.head.sha }}",
                before=PROOF_STEP,
                job_if=WINDOWS_PROOF_IF,
            ).replace(
                "ref: ${{ github.event.pull_request.head.sha }}",
                "ref: ${{ github.event.pull_request.head.sha }}\n          repository: ${{ inputs.commit }}",
            ),
            on=self.PR_TRIGGER,
        )
        self.assertEqual(findings(text), [])


class FixtureAndRepositoryTests(unittest.TestCase):
    def test_pre_guard_native_smoke_is_red(self):
        result = checker.check_text((FIXTURES / "native_smoke_unguarded.yml").read_text(encoding="utf-8"), "native-smoke.yml")
        self.assertEqual(result.privileged_checkouts, 1)
        self.assertEqual(len(result.findings), 1)
        finding = result.findings[0]
        self.assertEqual((finding.job, finding.step, finding.field), ("smoke", "Check out qualified commit", "ref"))
        self.assertEqual(finding.expression, "${{ inputs.commit }}")
        self.assertIn("permissions: id-token: write", finding.reasons)
        self.assertIn("runs-on names self-hosted", finding.reasons)

    def test_guarded_native_smoke_is_quiet(self):
        result = checker.check_text((FIXTURES / "native_smoke_guarded.yml").read_text(encoding="utf-8"), "native-smoke.yml")
        self.assertEqual(result.privileged_checkouts, 1)
        self.assertEqual(result.findings, [])

    def test_repository_pwsh_shape_requires_complete_headers_and_fatal_status_check(self):
        text = (FIXTURES / "native_smoke_guarded.yml").read_text(encoding="utf-8")
        for fragment in ("$ErrorActionPreference = 'Stop'", "'^[0-9a-fA-F]{40}$'",
                         '/compare/$($env:REQUESTED_COMMIT)...main?per_page=1',
                         "$comparison = Invoke-RestMethod -Uri $uri -Headers $headers -Method Get",
                         "if ($comparison.status -notin @('ahead', 'identical') -or $comparison.behind_by -ne 0)"):
            self.assertIn(fragment, text)
        self.assertEqual(checker.check_text(text).findings, [])
        document = checker.load_yaml(text)
        job = document["jobs"]["smoke"]
        guard, checkout = job["steps"][:2]
        lines = guard["run"].splitlines()
        # Every truncated setup/request/status branch must fail closed, including
        # EOF inside the SHA validator and the request's header mapping.
        for length in range(len(lines)):
            partial = {**guard, "run": "\n".join(lines[:length])}
            partial_document = {**document, "jobs": {"smoke": {**job, "steps": [partial, checkout]}}}
            with self.subTest(length=length):
                self.assertEqual(len(checker.analyze("wf.yml", partial_document).findings), 1)
        for old, new in (("Authorization =", "Unknown ="), ("-ne 0", "-eq 0"),
                         ("throw 'commit must be a full 40-hex SHA'", "exit 0"),
                         ('throw "commit $env:REQUESTED_COMMIT is not on trusted main history (status $($comparison.status))"', "exit 0")):
            with self.subTest(old=old):
                self.assertNotEqual(text.replace(old, new), text)
                self.assertEqual(len(checker.check_text(text.replace(old, new)).findings), 1)

    def test_guard_removed_from_the_guarded_fixture_turns_it_red(self):
        text = (FIXTURES / "native_smoke_guarded.yml").read_text(encoding="utf-8")
        self.assertIn("/compare/", text)
        self.assertEqual(len(checker.check_text(text.replace("/compare/", "/commits/"), "x.yml").findings), 1)

    def test_every_workflow_on_this_tree_is_quiet(self):
        files = checker.workflow_files(ROOT)
        if not files:
            self.skipTest("no .github/workflows in this tree")
        for path in files:
            with self.subTest(path=path.name):
                result = checker.check_text(path.read_text(encoding="utf-8"), path.name)
                self.assertEqual([item.render() for item in result.findings], [])

    def test_every_workflow_on_this_tree_keeps_half_the_analysis_budget_spare(self):
        # A workflow that outgrows the budget fails closed with a finding on every step it
        # touches; this names the workflow and the remedy before that happens.
        files = checker.workflow_files(ROOT)
        if not files:
            self.skipTest("no .github/workflows in this tree")
        half = checker.MAX_TAINT_VISITS // 2
        for path in files:
            with self.subTest(path=path.name), mock.patch.object(checker, "MAX_TAINT_VISITS", half):
                result = checker.check_text(path.read_text(encoding="utf-8"), path.name)
                self.assertFalse(any(checker.BUDGET_ATOM in item.atoms for item in result.findings),
                                 f"{path.name} needs more than half of MAX_TAINT_VISITS "
                                 f"({half}); simplify the workflow or raise the bound with a measurement")

    def test_known_privileged_checkouts_are_examined_and_quiet(self):
        expected = {
            "windows-build.yml": {"changes", "windows-msvc"},
            "release-records.yml": {"capture"},
            "release-cut.yml": {"cut"},
        }
        for name, jobs in expected.items():
            path = ROOT / ".github" / "workflows" / name
            if not path.is_file():
                self.skipTest("workflow missing from this tree")
            document = checker.load_yaml(path.read_text(encoding="utf-8"))
            for job_id in jobs:
                with self.subTest(workflow=name, job=job_id):
                    job = document["jobs"][job_id]
                    self.assertTrue(checker.privilege_reasons(job, document.get("permissions"), "permissions" in document))
                    self.assertTrue(any(checker._is_checkout(step) for step in job["steps"]))
        # performance.yml checks out the pull request head, but only in an unprivileged hosted job.
        performance = checker.load_yaml((ROOT / ".github" / "workflows" / "performance.yml").read_text(encoding="utf-8"))
        job = performance["jobs"]["server-smoke-comparison"]
        self.assertEqual(checker.privilege_reasons(job, performance.get("permissions"), True), [])

    def test_windows_build_checkout_chain_reaches_no_untrusted_source(self):
        path = ROOT / ".github" / "workflows" / "windows-build.yml"
        if not path.is_file():
            self.skipTest("workflow missing from this tree")
        document = checker.load_yaml(path.read_text(encoding="utf-8"))
        taint = checker._Taint(document)
        # The revision is read from the workspace after the label-guarded head checkout, so it
        # carries exactly that immutable head SHA and nothing unresolved.
        self.assertEqual(taint.reference_atoms("needs.changes.outputs.head_sha", "windows-msvc", None),
                         {"github.event.pull_request.head.sha"})
        self.assertTrue(checker.label_guard_holds(document["jobs"]["windows-msvc"]["if"]))
        self.assertEqual(checker.check_text(path.read_text(encoding="utf-8"), path.name).findings, [])


def step_chain(length: int, seed: str = "1") -> str:
    """Steps s0..s<length>; every output of a step joins BOTH outputs of its predecessor."""
    text = f'- id: s0\n  run: |\n    echo "a={seed}" >> "$GITHUB_OUTPUT"\n    echo "b={seed}" >> "$GITHUB_OUTPUT"\n'
    for index in range(1, length + 1):
        joined = "${{ steps.s%d.outputs.a }}${{ steps.s%d.outputs.b }}" % (index - 1, index - 1)
        text += (f'- id: s{index}\n  run: |\n    echo "a={joined}" >> "$GITHUB_OUTPUT"\n'
                 f'    echo "b={joined}" >> "$GITHUB_OUTPUT"\n')
    return text


def job_chain(length: int, seed: str = "1") -> str:
    """Jobs j0..j<length>; every job output joins BOTH outputs of the job it needs."""
    text = f"j0:\n  runs-on: ubuntu-24.04\n  outputs:\n    a: {seed}\n    b: {seed}\n  steps:\n    - run: echo\n"
    for index in range(1, length + 1):
        joined = "${{ needs.j%d.outputs.a }}${{ needs.j%d.outputs.b }}" % (index - 1, index - 1)
        text += (f"j{index}:\n  needs: j{index - 1}\n  runs-on: ubuntu-24.04\n  outputs:\n    a: {joined}\n"
                 f"    b: {joined}\n  steps:\n    - run: echo\n")
    return text


class TaintWorkBudgetTests(unittest.TestCase):
    """Taint tracing resolves each node once and fails closed when its work budget is spent."""

    def test_step_chain_with_two_references_per_step_is_linear_and_resolves(self):
        text = workflow(privileged_job("${{ steps.s30.outputs.a }}", before=step_chain(30)))
        taint = checker._Taint(checker.load_yaml(text))
        self.assertEqual(taint.reference_atoms("steps.s30.outputs.a", "build", None), set())
        self.assertFalse(taint.exceeded)
        # Two outputs per step plus slack; exponential traversal would need about 2**30 visits.
        self.assertLessEqual(taint.visits, 4 * 31)
        self.assertEqual(findings(text), [])

    def test_step_chain_still_carries_an_untrusted_seed_to_the_checkout(self):
        text = workflow(privileged_job("${{ steps.s30.outputs.b }}", before=step_chain(30, "${{ inputs.commit }}")))
        taint = checker._Taint(checker.load_yaml(text))
        self.assertEqual(taint.reference_atoms("steps.s30.outputs.b", "build", None), {"inputs.commit"})
        self.assertLessEqual(taint.visits, 4 * 31)
        self.assertEqual([item.atoms for item in findings(text)], [("inputs.commit",)])

    def test_job_output_chain_is_linear_and_carries_the_seed(self):
        for seed, expected in (("1", []), ("${{ inputs.commit }}", [("inputs.commit",)])):
            with self.subTest(seed=seed):
                consumer = privileged_job("${{ needs.j25.outputs.a }}").replace("build:", "build:\n    needs: j25", 1)
                text = workflow(job_chain(25, seed)) + textwrap.indent(consumer, "  ")
                document = checker.load_yaml(text)
                taint = checker._Taint(document)
                self.assertEqual(taint.reference_atoms("needs.j25.outputs.a", "build", None),
                                 {atom for atom, in expected})
                self.assertLessEqual(taint.visits, 4 * 26)
                self.assertEqual([item.atoms for item in checker.analyze("wf.yml", document).findings], expected)

    def test_exhausting_the_work_budget_is_a_finding_never_a_pass(self):
        text = workflow(privileged_job("${{ steps.s30.outputs.a }}", before=step_chain(30)))
        taint = checker._Taint(checker.load_yaml(text), budget=10)
        atoms = taint.reference_atoms("steps.s30.outputs.a", "build", None)
        self.assertTrue(taint.exceeded)
        self.assertIn(checker.BUDGET_ATOM, atoms)
        with mock.patch.object(checker, "MAX_TAINT_VISITS", 10):
            result = findings(text)
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result))

    def test_identity_chain_writing_each_predecessor_twice_is_linear(self):
        # Every step writes its predecessor's output twice; an unmemoized identity check
        # would need 2**35 evaluations for this chain.
        head = "${{ github.event.pull_request.head.sha }}"
        text = f'- id: s0\n  run: echo "a={head}" >> "$GITHUB_OUTPUT"\n'
        for index in range(1, 36):
            previous = "${{ steps.s%d.outputs.a }}" % (index - 1)
            text += (f'- id: s{index}\n  run: |\n    echo "a={previous}" >> "$GITHUB_OUTPUT"\n'
                     f'    echo "a={previous}" >> "$GITHUB_OUTPUT"\n')
        document = checker.load_yaml(workflow(privileged_job("${{ steps.s35.outputs.a }}", before=text)))
        taint = checker._Taint(document)
        self.assertTrue(taint.exact_head_sha("${{ steps.s35.outputs.a }}", "build", None))
        self.assertFalse(taint.exceeded)
        self.assertLessEqual(taint.visits, 4 * 36)
        limited = checker._Taint(document, budget=10)
        self.assertFalse(limited.exact_head_sha("${{ steps.s35.outputs.a }}", "build", None))
        self.assertTrue(limited.exceeded)

    def test_memoized_results_do_not_leak_between_scopes(self):
        text = workflow(
            """\
            build:
              runs-on: [self-hosted]
              steps:
                - id: first
                  env:
                    VALUE: ${{ inputs.commit }}
                  run: echo "v=$VALUE" >> "$GITHUB_OUTPUT"
                - id: second
                  env:
                    VALUE: fixed
                  run: echo "v=$VALUE" >> "$GITHUB_OUTPUT"
            """
        )
        taint = checker._Taint(checker.load_yaml(text))
        self.assertEqual(taint.reference_atoms("steps.first.outputs.v", "build", None), {"inputs.commit"})
        self.assertEqual(taint.reference_atoms("steps.second.outputs.v", "build", None), set())


class UnprovenStepOutputTests(unittest.TestCase):
    """A step output is untrusted unless its exact value comes from recognized trusted expressions."""

    def checkout_of(self, script, *, shell="bash", env=""):
        before = (f"- id: pick\n  shell: {shell}\n" + textwrap.indent(env, "  ") + "  run: |\n"
                  + textwrap.indent(script, "    "))
        return findings(workflow(privileged_job("${{ steps.pick.outputs.sha }}", before=before)))

    def test_scripts_that_read_the_event_payload_or_run_commands_are_unresolved(self):
        for script in (
            '''sha=$(jq -r '.pull_request.head.sha' "$GITHUB_EVENT_PATH")\necho "sha=$sha" >> "$GITHUB_OUTPUT"\n''',
            '''echo "sha=$(jq -r '.pull_request.head.sha' "$GITHUB_EVENT_PATH")" >> "$GITHUB_OUTPUT"\n''',
            '''python3 tools/pick.py --github-output "$GITHUB_OUTPUT"\n''',
            '''cat <<EOF >> "$GITHUB_OUTPUT"\nsha=abc\nEOF\n''',
            '''out="$GITHUB_OUTPUT"\necho "sha=abc" >> "$out"\n''',
            '''echo hello\n''',
            '''echo "other=1" >> "$GITHUB_OUTPUT"\n''',
            '''echo "sha=abc" >> "$GITHUB_OUTPUT"\npython3 tools/pick.py --github-output "$GITHUB_OUTPUT"\n''',
        ):
            with self.subTest(script=script):
                result = self.checkout_of(script)
                self.assertEqual(len(result), 1)
                self.assertEqual(result[0].atoms, ("unresolved steps.pick.outputs.sha",))

    def test_powershell_event_payload_output_is_unresolved(self):
        script = ('$sha = (Get-Content $env:GITHUB_EVENT_PATH | ConvertFrom-Json).pull_request.head.sha\n'
                  '"sha=$sha" >> $env:GITHUB_OUTPUT\n')
        self.assertEqual(len(self.checkout_of(script, shell="pwsh")), 1)

    def test_reassigned_environment_variable_is_unresolved(self):
        env = "env:\n  SHA: ${{ github.sha }}\n"
        for script in ('SHA=$(jq -r .pull_request.head.sha "$GITHUB_EVENT_PATH")\necho "sha=$SHA" >> "$GITHUB_OUTPUT"\n',
                       'eval "$PICK"\necho "sha=$SHA" >> "$GITHUB_OUTPUT"\n'):
            with self.subTest(script=script):
                expected = [("unresolved steps.pick.outputs.sha",)]
                self.assertEqual([item.atoms for item in self.checkout_of(script, env=env)], expected)

    def test_unresolved_output_propagates_through_job_outputs(self):
        producer = """\
            pick:
              runs-on: ubuntu-24.04
              outputs:
                sha: ${{ steps.read.outputs.sha }}
              steps:
                - id: read
                  run: |
                    sha=$(jq -r '.pull_request.head.sha' "$GITHUB_EVENT_PATH")
                    echo "sha=$sha" >> "$GITHUB_OUTPUT"
            """
        consumer = privileged_job("${{ needs.pick.outputs.sha }}").replace("build:", "build:\n    needs: pick", 1)
        result = findings(workflow(producer) + textwrap.indent(consumer, "  "))
        self.assertEqual([item.atoms for item in result], [("unresolved steps.read.outputs.sha",)])

    def test_recognized_trusted_writes_stay_quiet(self):
        env = "env:\n  COMMIT: ${{ github.sha }}\n"
        for script, step_env in (
            ('echo "sha=${{ github.sha }}" >> "$GITHUB_OUTPUT"\n', ""),
            ('echo "sha=$COMMIT" >> "$GITHUB_OUTPUT"\n', env),
            ('echo "sha=${COMMIT}" >> "$GITHUB_OUTPUT"\n', env),
            ("printf 'other=1\\nsha=${{ github.sha }}\\n' >> \"$GITHUB_OUTPUT\"\n", ""),
            ('echo "sha=$GITHUB_SHA" >> "$GITHUB_OUTPUT"\n', ""),
        ):
            with self.subTest(script=script):
                self.assertEqual(self.checkout_of(script, env=step_env), [])

    def test_recognized_write_of_an_untrusted_value_is_still_traced(self):
        env = "env:\n  COMMIT: ${{ inputs.commit }}\n"
        for script, step_env in (('echo "sha=${{ inputs.commit }}" >> "$GITHUB_OUTPUT"\n', ""),
                                 ('echo "sha=$COMMIT" >> "$GITHUB_OUTPUT"\n', env)):
            with self.subTest(script=script):
                self.assertEqual([item.atoms for item in self.checkout_of(script, env=step_env)], [("inputs.commit",)])


PREPARE_JOB = """\
prep:
  runs-on: ubuntu-24.04
{condition}  outputs:
    sha: ${{{{ steps.rev.outputs.sha }}}}
  steps:
{checkout}    - id: rev
{shell}      run: |
{script}"""
HEAD_CHECKOUT = "    - uses: actions/checkout@v4\n      with:\n        ref: ${{ github.event.pull_request.head.sha }}\n"
PULL_REQUEST = "on:\n  pull_request:\n"
DISPATCH = "on:\n  workflow_dispatch:\n"


def prepare_job(script='echo "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n', *, checkout=HEAD_CHECKOUT,
                condition="", shell="", between=""):
    return PREPARE_JOB.format(
        condition=f"  if: {condition}\n" if condition else "", checkout=checkout + between,
        shell=f"      shell: {shell}\n" if shell else "", script=textwrap.indent(script, "        "))


def consumer_of_prepared(job_if=""):
    job = privileged_job("${{ needs.prep.outputs.sha }}", job_if=job_if)
    return textwrap.indent(job.replace("build:", "build:\n    needs: prep", 1), "  ")


class WorkspaceDerivedOutputTests(unittest.TestCase):
    """An output computed from the workspace carries the refs the job checked out before reading it."""

    def result(self, prepare, *, job_if="", on=PULL_REQUEST):
        return findings(workflow(textwrap.indent(prepare, ""), on=on) + consumer_of_prepared(job_if))

    def test_unprivileged_pull_request_head_checkout_cannot_feed_a_privileged_checkout(self):
        for script, shell in (
            ('echo "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n', ""),
            ('rev=$(git rev-parse HEAD)\necho "sha=$rev" >> "$GITHUB_OUTPUT"\n', ""),
            ('$rev = git rev-parse HEAD\n"sha=$rev" >> $env:GITHUB_OUTPUT\n', "pwsh"),
        ):
            with self.subTest(script=script):
                result = self.result(prepare_job(script, shell=shell))
                self.assertEqual(len(result), 1)
                self.assertIn("github.event.pull_request.head.sha", result[0].atoms)
                self.assertEqual(result[0].expression, "${{ needs.prep.outputs.sha }}")

    def test_dispatch_input_checkout_in_the_producer_taints_its_revision(self):
        checkout = "    - uses: actions/checkout@v4\n      with:\n        ref: ${{ inputs.commit }}\n"
        result = self.result(prepare_job(checkout=checkout), on=DISPATCH)
        self.assertEqual(len(result), 1)
        self.assertIn("inputs.commit", result[0].atoms)

    def test_revision_with_no_provable_checkout_or_with_a_moved_head_is_unresolved(self):
        devel = "    - uses: actions/checkout@v4\n      with:\n        ref: devel\n"
        for prepare in (prepare_job(checkout=""),
                        prepare_job(checkout=devel, between='    - run: git checkout "$OTHER"\n'),
                        prepare_job(checkout=devel + "        path: sub\n")):
            with self.subTest(prepare=prepare):
                result = self.result(prepare, on=DISPATCH)
                self.assertEqual(len(result), 1)
                self.assertTrue(all(atom.startswith("unresolved") for atom in result[0].atoms))

    def test_revision_from_a_trusted_checkout_is_quiet(self):
        for checkout in ("    - uses: actions/checkout@v4\n      with:\n        ref: devel\n",
                         "    - uses: actions/checkout@v4\n"):
            with self.subTest(checkout=checkout):
                self.assertEqual(self.result(prepare_job(checkout=checkout), on=DISPATCH), [])

    def test_trust_label_guard_credits_only_a_label_guarded_head_producer(self):
        guarded = prepare_job(condition=WINDOWS_PROOF_IF)
        self.assertEqual(self.result(guarded, job_if=WINDOWS_PROOF_IF), [])
        # The consumer guard alone is not enough: the producer ran pull request code unguarded.
        self.assertEqual(len(self.result(prepare_job(), job_if=WINDOWS_PROOF_IF)), 1)
        # The producer guard alone is not enough: the consumer has no trust-label condition.
        self.assertEqual(len(self.result(guarded)), 1)
        # A label never authorizes a revision that also depends on a dispatch input.
        mixed = prepare_job(condition=WINDOWS_PROOF_IF,
                            checkout=HEAD_CHECKOUT + "    - uses: actions/checkout@v4\n      with:\n        ref: ${{ inputs.commit }}\n")
        self.assertEqual(len(self.result(mixed, job_if=WINDOWS_PROOF_IF)), 1)


class ApiGuardRepositoryBindingTests(unittest.TestCase):
    """The compare API must be asked about this repository, not a fork the caller names."""

    def pwsh(self, repository, env_repository="${{ github.repository }}"):
        guard = PROOF_STEP.replace("repos/$env:GH_REPO/", f"repos/{repository}/")
        if env_repository is None:
            guard = guard.replace("    GH_REPO: ${{ github.repository }}\n", "")
        else:
            guard = guard.replace("GH_REPO: ${{ github.repository }}", f"GH_REPO: {env_repository}")
        return findings(workflow(privileged_job("${{ inputs.commit }}", before=guard)))

    def test_powershell_guard_repository_binding(self):
        self.assertEqual(self.pwsh("$env:GH_REPO"), [])
        self.assertEqual(self.pwsh("$env:GH_REPO", "d-addison/luminumbra"), [])
        self.assertEqual(self.pwsh("d-addison/luminumbra"), [])
        self.assertEqual(self.pwsh("${{ github.repository }}"), [])
        for repository, env_repository in (("attacker/fork", "${{ github.repository }}"),
                                           ("$env:GH_REPO", "attacker/fork"),
                                           ("$env:GH_REPO", "${{ inputs.repository }}"),
                                           ("$env:GH_REPO", "${{ github.event.pull_request.head.repo.full_name }}"),
                                           ("$env:GH_REPO", None),
                                           ("${{ inputs.repository }}", "${{ github.repository }}")):
            with self.subTest(repository=repository, env=env_repository):
                self.assertEqual(len(self.pwsh(repository, env_repository)), 1)

    def test_bash_api_guard_repository_binding(self):
        validation = 'if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi'

        def gh(repository):
            return f'''status=$(gh api "repos/{repository}/compare/$REQUESTED_COMMIT...main" --jq '.status')\n{validation}'''

        def curl(repository):
            return ('comparison=$(curl --fail --silent --show-error '
                    f'"https://api.github.com/repos/{repository}/compare/$REQUESTED_COMMIT...main")\n'
                    f"status=$(jq -er '.status' <<< \"$comparison\")\n{validation}")

        helper = StepGuardTests("bash_findings")
        bound = "GH_REPO: ${{ github.repository }}\n"
        for request in (gh, curl):
            for repository, extra_env, expected in (
                ("d-addison/luminumbra", "", 0),
                ("${{ github.repository }}", "", 0),
                ("$GH_REPO", bound, 0),
                ("${GH_REPO}", bound, 0),
                ("$GH_REPO", "GH_REPO: d-addison/luminumbra\n", 0),
                ("attacker/fork", "", 1),
                ("attacker/fork", bound, 1),
                ("$GH_REPO", "", 1),
                ("$GH_REPO", "GH_REPO: attacker/fork\n", 1),
                ("$GH_REPO", "GH_REPO: ${{ inputs.repository }}\n", 1),
                ("$GH_REPO", "GH_REPO: ${{ github.event.pull_request.head.repo.full_name }}\n", 1),
                ("$GITHUB_REPOSITORY", "", 1),
            ):
                with self.subTest(request=request.__name__, repository=repository, env=extra_env):
                    self.assertEqual(len(helper.bash_findings(request(repository), extra_env=extra_env)), expected)


class ReleaseCutGuardShapeTests(unittest.TestCase):
    """The privileged cut job's guard is credited in its exact shape and in no near-miss."""

    GUARD_RUN = (
        '          set -euo pipefail\n'
        '          [[ "$DECIDED_SHA" =~ ^[0-9a-f]{40}$ ]]\n'
        '          status=$(gh api "repos/${{ github.repository }}/compare/$DECIDED_SHA...main" --jq \'.status\')\n'
        '          if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi\n'
    )

    @classmethod
    def release_cut(cls) -> str:
        return (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")

    def mutated(self, old: str, new: str) -> list:
        text = self.release_cut()
        self.assertEqual(text.count(old), 1, old)
        return [item for item in checker.check_text(text.replace(old, new), "release-cut.yml").findings
                if item.job == "cut"]

    def test_the_real_guard_text_is_the_shape_under_test(self):
        self.assertIn(self.GUARD_RUN, self.release_cut())
        self.assertEqual([item for item in checker.check_text(self.release_cut(), "release-cut.yml").findings], [])

    def test_removing_the_guard_step_is_a_finding(self):
        text = self.release_cut()
        start = text.index("      - name: Prove the decided commit is on main\n")
        end = text.index("      - name: Check out qualified commit\n")
        result = [item for item in checker.check_text(text[:start] + text[end:], "release-cut.yml").findings
                  if item.job == "cut"]
        self.assertEqual(len(result), 1)
        self.assertEqual(result[0].atoms, ("unresolved steps.decide.outputs.sha",))

    def test_near_misses_are_not_credited(self):
        compare = 'gh api "repos/${{ github.repository }}/compare/$DECIDED_SHA...main"'
        for label, old, new in (
            ("foreign repository", "repos/${{ github.repository }}/compare", "repos/attacker/fork/compare"),
            ("unbound repository variable", "repos/${{ github.repository }}/compare", "repos/$TARGET_REPO/compare"),
            ("missing exit on failure", "then exit 1; fi", "then echo off; fi"),
            ("failure swallowed", "then exit 1; fi", "then exit 0; fi"),
            ("status check widened", '"$status" != identical ]]', '"$status" != identical && "$status" != behind ]]'),
            ("inline expression in the compare", "compare/$DECIDED_SHA...main", "compare/${{ needs.decide.outputs.sha }}...main"),
            ("compare against another ref", "$DECIDED_SHA...main", "$DECIDED_SHA...topic"),
            ("guard on a different value", compare, compare.replace("$DECIDED_SHA", "$GITHUB_SHA")),
            ("no full-sha validation", '          [[ "$DECIDED_SHA" =~ ^[0-9a-f]{40}$ ]]\n', ""),
            ("validation not fatal", '[[ "$DECIDED_SHA" =~ ^[0-9a-f]{40}$ ]]', '[[ "$DECIDED_SHA" =~ ^[0-9a-f]{40}$ ]] || true'),
            ("fatal option dropped", "set -euo pipefail\n          [[", "set +e\n          [["),
            ("guard env bound to a different output", "DECIDED_SHA: ${{ needs.decide.outputs.sha }}",
             "DECIDED_SHA: ${{ needs.decide.outputs.tag }}"),
        ):
            with self.subTest(label=label):
                self.assertEqual(len(self.mutated(old, new)), 1)

    def test_guard_after_the_checkout_is_not_credited(self):
        text = self.release_cut()
        start = text.index("      - name: Prove the decided commit is on main\n")
        end = text.index("      - name: Check out qualified commit\n")
        guard = text[start:end]
        after = text[:start] + text[end:]
        marker = "      - name: Sign tag and dispatch release\n"
        after = after.replace(marker, guard + marker, 1)
        self.assertEqual(len([item for item in checker.check_text(after, "release-cut.yml").findings
                              if item.job == "cut"]), 1)


class OutputScriptCommandTests(unittest.TestCase):
    """#1856: an unmodelled command in an output-producing script can rewrite the output file."""

    def checkout_of(self, script, *, shell="bash"):
        before = f"- id: pick\n  shell: {shell}\n  run: |\n" + textwrap.indent(script, "    ")
        return findings(workflow(privileged_job("${{ steps.pick.outputs.sha }}", before=before)))

    def test_commands_beside_a_trusted_write_leave_the_output_unresolved(self):
        for script in (
            'echo "sha=main" >> "$GITHUB_OUTPUT"\npython3 choose.py\n',
            'python3 choose.py\necho "sha=main" >> "$GITHUB_OUTPUT"\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\n./choose.sh "${{ inputs.commit }}"\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\nmake pick\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\nbash -c \'echo "sha=$X" >> "$0"\' "${GITHUB_OUTPUT}"\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\nif true; then\n  python3 choose.py\nfi\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\necho "$(python3 choose.py)"\n',
            'echo "sha=main" >> "$GITHUB_OUTPUT"\nchoose() {\n  python3 choose.py\n}\n',
            'echo () { python3 choose.py; }\necho "sha=main" >> "$GITHUB_OUTPUT"\n',
        ):
            with self.subTest(script=script):
                result = self.checkout_of(script)
                expected = [("unresolved steps.pick.outputs.sha",)]
                self.assertEqual([item.atoms for item in result], expected)

    def test_powershell_commands_beside_a_trusted_write_are_unresolved(self):
        script = "'sha=main' >> $env:GITHUB_OUTPUT\n.\\choose.ps1\n"
        self.assertEqual([item.atoms for item in self.checkout_of(script, shell="pwsh")],
                         [("unresolved steps.pick.outputs.sha",)])

    def test_inert_lines_around_a_trusted_write_stay_quiet(self):
        for script, shell in (
            ('set -euo pipefail\necho "building"\nsha=main\necho "sha=${{ github.sha }}" >> "$GITHUB_OUTPUT"\n', "bash"),
            ('printf \'a=1\\nsha=${{ github.sha }}\\n\' >> "$GITHUB_OUTPUT"\n', "bash"),
            ("$ErrorActionPreference = 'Stop'\n'sha=${{ github.sha }}' >> $env:GITHUB_OUTPUT\n", "pwsh"),
        ):
            with self.subTest(script=script):
                self.assertEqual(self.checkout_of(script, shell=shell), [])


class WorkspaceProducerStepTests(unittest.TestCase):
    """#1856: the producing step's own commands can move HEAD before it reads the revision."""

    DEVEL = "    - uses: actions/checkout@v4\n      with:\n        ref: devel\n"

    def producer(self, script):
        document = checker.load_yaml(workflow(prepare_job(script, checkout=self.DEVEL), on=DISPATCH))
        taint = checker._Taint(document)
        source = next(step for step in document["jobs"]["prep"]["steps"] if step.get("id") == "rev")
        return taint._workspace_atoms("steps.rev.outputs.sha", "prep", source)

    def test_a_checkout_inside_the_producing_step_makes_the_revision_unresolved(self):
        for script in (
            'git checkout "$REQUESTED"\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n',
            'git -c advice.detachedHead=false checkout "$REQUESTED"\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n',
            'git switch --detach "$REQUESTED"\nrev=$(git rev-parse HEAD)\necho "sha=$rev" >> "$GITHUB_OUTPUT"\n',
            'gh pr checkout 5\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n',
        ):
            with self.subTest(script=script):
                self.assertEqual(self.producer(script), {"unresolved steps.rev.outputs.sha"})

    def test_global_options_with_separate_values_still_move_head(self):
        for command in (
            'git -c core.quotePath=false checkout "$REQUESTED"',
            'git --work-tree "$GITHUB_WORKSPACE" checkout "$REQUESTED"',
            'git -C "/path with spaces" reset --hard "$REQUESTED"',
            'git --git-dir=.git --no-pager switch --detach "$REQUESTED"',
            'git --bogus-option checkout "$REQUESTED"',
        ):
            with self.subTest(command=command):
                script = command + '\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n'
                self.assertEqual(self.producer(script), {"unresolved steps.rev.outputs.sha"})
        quiet = 'git -C "/path with spaces" log -1\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n'
        self.assertEqual(self.producer(quiet), set())

    def test_a_revision_read_without_moving_head_keeps_the_checkout_taint(self):
        self.assertEqual(self.producer('echo "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n'), set())

    def test_the_moved_revision_cannot_feed_a_privileged_checkout(self):
        script = 'git checkout "$REQUESTED"\necho "sha=$(git rev-parse HEAD)" >> "$GITHUB_OUTPUT"\n'
        result = findings(workflow(prepare_job(script, checkout=self.DEVEL), on=DISPATCH) + consumer_of_prepared())
        self.assertEqual([item.atoms for item in result], [("unresolved steps.rev.outputs.sha",)])


class HeadShaIdentityTests(unittest.TestCase):
    """#1856: the trust label credits a proven, unchanged head SHA, not a value that merely carries its taint."""

    HEAD = "github.event.pull_request.head.sha"

    def consumer(self, producer_job_outputs, producer_steps="", *, job_if=WINDOWS_PROOF_IF, producer_env=""):
        producer = (
            "prep:\n  runs-on: ubuntu-24.04\n" + producer_env + "  outputs:\n    sha: " + producer_job_outputs
            + "\n  steps:\n" + textwrap.indent(producer_steps or "- run: echo hello\n", "    ")
        )
        return findings(workflow(producer, on=PULL_REQUEST) + consumer_of_prepared(job_if))

    def test_an_expression_that_only_carries_the_head_sha_taint_is_not_the_head_sha(self):
        for output in (
            "${{ " + self.HEAD + " && 'other-branch' }}",
            "${{ " + self.HEAD + " || 'other-branch' }}",
            "${{ format('{0}-x', " + self.HEAD + ") }}",
            "${{ github.event.pull_request.head.sha }}-suffix",
            "${{ fromJSON(toJSON(" + self.HEAD + ")) }}",
        ):
            with self.subTest(output=output):
                result = self.consumer(output.replace("prep.outputs.sha", "x"))
                self.assertEqual(len(result), 1)
                self.assertEqual(result[0].expression, "${{ needs.prep.outputs.sha }}")

    def test_aliases_that_rewrite_the_head_sha_are_not_credited(self):
        for outputs, steps, env in (
            ("${{ steps.pick.outputs.sha }}",
             "- id: pick\n  run: |\n    echo \"sha=${{ " + self.HEAD + " && 'other-branch' }}\" >> \"$GITHUB_OUTPUT\"\n", ""),
            ("${{ steps.pick.outputs.sha }}",
             "- id: pick\n  env:\n    SHA: ${{ " + self.HEAD + " || 'other-branch' }}\n  run: |\n"
             "    echo \"sha=$SHA\" >> \"$GITHUB_OUTPUT\"\n", ""),
            ("${{ steps.pick.outputs.sha }}",
             "- id: pick\n  env:\n    SHA: ${{ " + self.HEAD + " }}\n  run: |\n"
             "    echo \"sha=${SHA}-other\" >> \"$GITHUB_OUTPUT\"\n", ""),
            ("${{ env.SHA }}", "", "  env:\n    SHA: ${{ " + self.HEAD + " && 'other-branch' }}\n"),
        ):
            with self.subTest(outputs=outputs, steps=steps, env=env):
                self.assertEqual(len(self.consumer(outputs, steps, producer_env=env)), 1)

    def test_an_unchanged_head_sha_through_every_alias_keeps_the_label_credit(self):
        for outputs, steps, env in (
            ("${{ " + self.HEAD + " }}", "", ""),
            ("${{ steps.pick.outputs.sha }}",
             "- id: pick\n  run: |\n    echo \"sha=${{ " + self.HEAD + " }}\" >> \"$GITHUB_OUTPUT\"\n", ""),
            ("${{ steps.pick.outputs.sha }}",
             "- id: pick\n  env:\n    SHA: ${{ " + self.HEAD + " }}\n  run: |\n    echo \"sha=$SHA\" >> \"$GITHUB_OUTPUT\"\n", ""),
        ):
            with self.subTest(outputs=outputs, steps=steps, env=env):
                self.assertEqual(self.consumer(outputs, steps, producer_env=env), [])

    def test_direct_consumer_expressions_that_only_carry_the_taint_are_not_credited(self):
        for ref in ("${{ " + self.HEAD + " && 'other-branch' }}", "${{ " + self.HEAD + " }}-x"):
            with self.subTest(ref=ref):
                self.assertEqual(len(findings(workflow(privileged_job(ref, job_if=WINDOWS_PROOF_IF), on=PULL_REQUEST))), 1)
        self.assertEqual(findings(workflow(privileged_job("${{ " + self.HEAD + " }}", job_if=WINDOWS_PROOF_IF),
                                           on=PULL_REQUEST)), [])

    def test_a_workspace_revision_is_the_head_sha_only_when_the_last_checkout_is(self):
        guarded = prepare_job(condition=WINDOWS_PROOF_IF)
        self.assertEqual(findings(workflow(guarded, on=PULL_REQUEST) + consumer_of_prepared(WINDOWS_PROOF_IF)), [])
        other = HEAD_CHECKOUT + "    - uses: actions/checkout@v4\n      with:\n        ref: other-branch\n"
        result = findings(workflow(prepare_job(condition=WINDOWS_PROOF_IF, checkout=other), on=PULL_REQUEST)
                          + consumer_of_prepared(WINDOWS_PROOF_IF))
        self.assertEqual(len(result), 1)
        skipped = HEAD_CHECKOUT.replace("    - uses", "    - if: ${{ always() }}\n      uses")
        result = findings(workflow(prepare_job(condition=WINDOWS_PROOF_IF, checkout=skipped), on=PULL_REQUEST)
                          + consumer_of_prepared(WINDOWS_PROOF_IF))
        self.assertEqual(len(result), 1)


class InterveningActionHeadShaTests(unittest.TestCase):
    """#1856: an action between the head checkout and `git rev-parse HEAD` can move HEAD."""

    def result(self, between):
        guarded = prepare_job(condition=WINDOWS_PROOF_IF, between=between)
        return findings(workflow(guarded, on=PULL_REQUEST) + consumer_of_prepared(WINDOWS_PROOF_IF))

    def test_the_label_credit_survives_without_an_intervening_action(self):
        self.assertEqual(self.result(""), [])
        self.assertEqual(self.result("    - run: echo between\n"), [])

    def test_any_intervening_action_invalidates_the_identity_proof(self):
        for between in (
            "    - uses: actions/github-script@v7\n      with:\n        script: core.info('x')\n",
            "    - uses: ./.github/actions/prepare\n",
            "    - uses: actions/setup-python@v5\n",
            "    - uses: docker://alpine:3\n",
            "    - run: echo before\n    - uses: some-owner/some-action@v1\n",
        ):
            with self.subTest(between=between):
                result = self.result(between)
                self.assertEqual(len(result), 1)
                self.assertEqual(result[0].expression, "${{ needs.prep.outputs.sha }}")

    def test_an_action_that_cannot_run_on_the_pull_request_event_is_ignored(self):
        skipped = "    - if: github.event_name == 'push'\n      uses: some-owner/some-action@v1\n"
        self.assertEqual(self.result(skipped), [])

    def test_an_action_before_the_last_checkout_does_not_matter(self):
        checkout = "    - uses: some-owner/some-action@v1\n" + HEAD_CHECKOUT
        guarded = prepare_job(condition=WINDOWS_PROOF_IF, checkout=checkout)
        self.assertEqual(findings(workflow(guarded, on=PULL_REQUEST) + consumer_of_prepared(WINDOWS_PROOF_IF)), [])


class InterveningActionWorkspaceAtomsTests(unittest.TestCase):
    """#1856: an action between the last checkout and `git rev-parse HEAD` leaves the revision unresolved."""

    DEVEL = "    - uses: actions/checkout@v4\n      with:\n        ref: devel\n"

    def result(self, between="", checkout=DEVEL):
        return findings(workflow(prepare_job(checkout=checkout, between=between), on=DISPATCH) + consumer_of_prepared())

    def test_a_trusted_checkout_with_no_action_after_it_stays_trusted(self):
        self.assertEqual(self.result(), [])
        self.assertEqual(self.result("    - run: echo between\n"), [])

    def test_an_intervening_action_makes_the_revision_unresolved(self):
        for between in (
            "    - uses: actions/github-script@v7\n      with:\n        script: core.info('x')\n",
            "    - uses: ./.github/actions/prepare\n",
            "    - uses: actions/setup-python@v5\n",
            "    - run: echo before\n    - uses: some-owner/some-action@v1\n",
        ):
            with self.subTest(between=between):
                result = self.result(between)
                self.assertEqual(len(result), 1)
                self.assertEqual(result[0].atoms, ("unresolved steps.rev.outputs.sha",))

    def test_an_action_that_cannot_run_on_a_pull_request_event_or_precedes_the_checkout_is_ignored(self):
        skipped = "    - if: github.event_name == 'push'\n      uses: some-owner/some-action@v1\n"
        self.assertEqual(self.result(skipped), [])
        self.assertEqual(self.result(checkout="    - uses: some-owner/some-action@v1\n" + self.DEVEL), [])

    def test_the_workspace_atoms_of_the_producer_are_unresolved_directly(self):
        document = checker.load_yaml(workflow(prepare_job(between="    - uses: some-owner/some-action@v1\n"), on=DISPATCH))
        source = next(step for step in document["jobs"]["prep"]["steps"] if step.get("id") == "rev")
        self.assertEqual(checker._Taint(document)._workspace_atoms("steps.rev.outputs.sha", "prep", source),
                         {"unresolved steps.rev.outputs.sha"})


class RunnerLabelPrivilegeTests(unittest.TestCase):
    """#1856: a label that is not provably GitHub-hosted can select the repository's persistent runner."""

    def run_job(self, header: str) -> list:
        text = workflow(
            f"build:\n{textwrap.indent(header, '  ')}\n  steps:\n    - uses: actions/checkout@v4\n      with:\n"
            "        ref: ${{ inputs.commit }}\n"
        )
        return findings(text)

    def test_custom_labels_are_privileged(self):
        for header in (
            "runs-on: lum-windows",
            "runs-on: [lum-windows]",
            "runs-on:\n  - ubuntu-24.04\n  - lum-gpu",
            "runs-on:\n  labels: lum-windows",
            "runs-on: ubuntu-24.04-lum",
            "runs-on: ${{ matrix.os }}\nstrategy:\n  matrix:\n    os: [ubuntu-24.04, lum-windows]",
            "runs-on: ${{ matrix.os }}\nstrategy:\n  matrix:\n    include:\n      - os: ubuntu-24.04\n      - os: lum-windows",
            "runs-on: ''",
        ):
            with self.subTest(header=header):
                self.assertEqual(len(self.run_job(header)), 1)

    def test_a_job_without_runs_on_is_privileged(self):
        self.assertEqual(len(self.run_job("timeout-minutes: 5")), 1)

    def test_github_hosted_labels_stay_unprivileged(self):
        for label in ("ubuntu-latest", "ubuntu-24.04", "ubuntu-24.04-arm", "ubuntu-22.04", "windows-latest",
                      "windows-2025", "windows-11-arm", "macos-latest", "macos-14", "macos-15-intel"):
            with self.subTest(label=label):
                self.assertEqual(self.run_job(f"runs-on: {label}"), [])
        hosted = "runs-on: ${{ matrix.os }}\nstrategy:\n  matrix:\n    os: [ubuntu-24.04, windows-2025]"
        self.assertEqual(self.run_job(hosted), [])


class GitRunStepCheckoutTests(unittest.TestCase):
    """#1856: a privileged run step must not check out an untrusted ref with Git commands."""

    ENV = "env:\n  REQUESTED: ${{ inputs.commit }}\n"

    def run_step(self, script, env="", *, shell="bash", before="", job_if="", on=None, header=SELF_HOSTED):
        step = f"- name: Move\n  shell: {shell}\n" + textwrap.indent(env, "  ") + "  run: |\n" + textwrap.indent(script, "    ")
        job = privileged_job("devel", extra_steps=step, before=before, job_if=job_if).replace(SELF_HOSTED, header, 1)
        return findings(workflow(job, **({"on": on} if on else {})))

    def test_git_checkouts_of_untrusted_refs_are_rejected(self):
        for script, env, shell in (
            ('git checkout "$REQUESTED"\n', self.ENV, "bash"),
            ('git checkout ${{ inputs.commit }}\n', "", "bash"),
            ('git -c advice.detachedHead=false checkout --detach "$REQUESTED"\n', self.ENV, "bash"),
            ('git switch --detach "${REQUESTED}"\n', self.ENV, "bash"),
            ('git reset --hard "$REQUESTED"\n', self.ENV, "bash"),
            ('git merge --ff-only "$REQUESTED"\n', self.ENV, "bash"),
            ('git cherry-pick "$REQUESTED"\n', self.ENV, "bash"),
            ('git worktree add ../work "$REQUESTED"\n', self.ENV, "bash"),
            ('git fetch --depth=1 origin "$REQUESTED"\ngit checkout FETCH_HEAD\n', self.ENV, "bash"),
            ('git fetch origin "+${{ inputs.commit }}:refs/pr"\ngit checkout refs/pr\n', "", "bash"),
            ('ref="$REQUESTED"\ngit checkout "$ref"\n', self.ENV, "bash"),
            ('git checkout "$(cat requested.txt)"\n', "", "bash"),
            ('git checkout "$PICK"\n', "", "bash"),
            ('git checkout $env:REQUESTED\n', self.ENV, "pwsh"),
            ('git checkout $env:UNBOUND\n', "", "pwsh"),
            ('gh pr checkout ${{ github.event.pull_request.number }}\n', "", "bash"),
        ):
            with self.subTest(script=script, env=env):
                result = self.run_step(script, env, shell=shell, on="on:\n  pull_request:\n")
                self.assertGreaterEqual(len(result), 1)
                self.assertEqual({item.field for item in result}, {"run"})
                self.assertIn("run command", result[0].render())

    def test_dispatch_input_checkout_atoms_are_reported(self):
        result = self.run_step('git checkout "$REQUESTED"\n', self.ENV)
        self.assertEqual([item.atoms for item in result], [("inputs.commit",)])

    def test_trusted_literals_and_fetches_without_a_checkout_are_quiet(self):
        for script, env in (
            ('git checkout main\n', ""),
            ('git fetch --no-tags origin main devel\ngit checkout devel\n', ""),
            ('git fetch origin "$REQUESTED"\n', self.ENV),
            ('git checkout "$BASE"\n', "env:\n  BASE: ${{ github.sha }}\n"),
            ('ref=devel\ngit checkout "$ref"\n', ""),
            ('git checkout -- "$GITHUB_WORKSPACE/file"\n', ""),
            ('git ls-files -z | git checkout-index --force -z --stdin\n', ""),
            ('echo "$REQUESTED"\ngit log --oneline -n 1\n', self.ENV),
        ):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script, env), [])

    def test_unprivileged_jobs_are_quiet(self):
        self.assertEqual(self.run_step('git checkout "$REQUESTED"\n', self.ENV, header="ubuntu-24.04"), [])

    def test_a_trusted_history_guard_credits_the_exact_value(self):
        script = 'git checkout "$REQUESTED"\n'
        self.assertEqual(self.run_step(script, self.ENV, before=PROOF_STEP), [])
        other = self.ENV.replace("inputs.commit", "inputs.other")
        self.assertEqual(len(self.run_step(script, other, before=PROOF_STEP)), 1)

    def test_the_trust_label_credits_only_an_unchanged_head_sha(self):
        on = "on:\n  pull_request:\n"
        head = "env:\n  PR_HEAD: ${{ github.event.pull_request.head.sha }}\n"
        self.assertEqual(self.run_step('git checkout "$PR_HEAD"\n', head, job_if=WINDOWS_PROOF_IF, on=on), [])
        self.assertEqual(len(self.run_step('git checkout "$PR_HEAD"\n', head)), 1)
        branch = "env:\n  PR_HEAD: ${{ github.event.pull_request.head.ref }}\n"
        self.assertEqual(len(self.run_step('git checkout "$PR_HEAD"\n', branch, job_if=WINDOWS_PROOF_IF, on=on)), 1)
        rewritten = "env:\n  PR_HEAD: ${{ github.event.pull_request.head.sha && 'other' }}\n"
        self.assertEqual(len(self.run_step('git checkout "$PR_HEAD"\n', rewritten, job_if=WINDOWS_PROOF_IF, on=on)), 1)


class GitSubstitutionAndLocalRefTests(unittest.TestCase):
    """Issue #1856: substitutions and local refs cannot hide an untrusted revision."""

    ENV = GitRunStepCheckoutTests.ENV
    run_step = GitRunStepCheckoutTests.run_step

    def test_backticks_invalidate_a_later_workspace_revision(self):
        for script in ('ignored=`git checkout "$REQUESTED"`',
                       'ignored="`git checkout "$REQUESTED"`"',
                       r'ignored=`echo \`git checkout "$REQUESTED"\``',
                       'ignored=`git checkout "$REQUESTED"',
                       'ignored=`\ngit checkout "$REQUESTED"\n`'):
            with self.subTest(script=script):
                between = ('    - shell: bash\n      env:\n        REQUESTED: ${{ inputs.commit }}\n'
                           '      run: |\n' + textwrap.indent(script + '\n', '        '))
                producer = prepare_job(checkout=WorkspaceProducerStepTests.DEVEL, between=between)
                result = findings(workflow(producer, on=DISPATCH) + consumer_of_prepared())
                self.assertEqual([item.atoms for item in result], [("unresolved steps.rev.outputs.sha",)])

    def test_substitutions_and_inline_shells_never_silently_pass(self):
        for script in ('ignored=`git checkout "$REQUESTED"`',
                       r'ignored=`echo \`git checkout "$REQUESTED"\``',
                       'ignored=`echo trusted', 'echo "`echo trusted`"',
                       'ignored=`&tail',
                       'ignored=$(git checkout "$REQUESTED")',
                       'eval \'git checkout "$REQUESTED"\'',
                       'sh -c \'git checkout "$REQUESTED"\'',
                       'bash -c \'git checkout "$REQUESTED"\''):
            with self.subTest(script=script):
                self.assertTrue(self.run_step(script + '\n', self.ENV))
                self.assertTrue(checker._moves_head(script))

    def test_literal_and_escaped_backticks_are_inert(self):
        for script, shell in (("echo '`git checkout main`'", 'bash'),
                              (r'echo \`git checkout main\`', 'bash'),
                              (r'echo "\`git checkout main\`"', 'bash'),
                              ('echo "literal`&text"', 'pwsh'),
                              ('# `git checkout main`', 'bash')):
            with self.subTest(script=script, shell=shell):
                self.assertEqual(self.run_step(script + '\n', shell=shell), [])

    def test_implicit_fetch_and_branch_then_literal_checkout(self):
        before = ('- run: git fetch origin\n'
                  '- run: git branch review "origin/${{ github.event.pull_request.head.ref }}"\n')
        result = self.run_step('git checkout review\n', before=before)
        self.assertTrue(result)
        self.assertIn('github.event.pull_request.head.ref', result[-1].atoms)

    def test_local_ref_writers_propagate_across_steps(self):
        for writer in ('branch review', 'branch -f review', 'branch --force review',
                       'update-ref refs/heads/review', 'tag review', 'tag -f review',
                       'tag -m --list review', 'tag --trailer --list review',
                       'switch -c review', 'switch -C review', 'checkout -b review',
                       'checkout -B review', 'worktree add -b review ../review'):
            for consumer in ('checkout review', 'switch review', 'worktree add ../other review'):
                with self.subTest(writer=writer, consumer=consumer):
                    before = '- run: git ' + writer + ' "${{ inputs.commit }}"\n'
                    result = self.run_step('git ' + consumer + '\n', before=before)
                    self.assertTrue(any('inputs.commit' in item.atoms and consumer in item.expression
                                        for item in result), result)

    def test_ref_aliases_remote_fetches_and_revision_suffixes(self):
        for script in ('git fetch origin\ngit checkout origin/review',
                       'git fetch\ngit checkout FETCH_HEAD',
                       'git fetch --all\ngit switch review',
                       'git fetch origin\ngit branch review origin/feature\ngit checkout review~1',
                       'git fetch origin\nbase=origin/feature\ngit branch review "$base"\ngit checkout review',
                       'git branch review "${{ inputs.commit }}"\ngit tag candidate review\ngit checkout candidate',
                       'git update-ref refs/heads/review "${{ inputs.commit }}"\ngit checkout refs/heads/review',
                       'git symbolic-ref refs/heads/review refs/remotes/origin/feature\ngit fetch origin\ngit checkout review',
                       'git fetch origin feature:refs/heads/review\ngit checkout review',
                       'git fetch origin\ngit branch -m origin/feature review\ngit checkout review'):
            with self.subTest(script=script):
                self.assertTrue(self.run_step(script + '\n'))

    def test_trusted_ref_writers_and_unrelated_refs_stay_clean(self):
        for script in ('git branch review main\ngit checkout review',
                       'git branch -f review devel\ngit switch review',
                       'git update-ref refs/heads/review ' + 'a' * 40 + '\ngit checkout review',
                       'git tag candidate devel\ngit worktree add ../review candidate',
                       'git fetch origin main:refs/heads/review\ngit checkout review',
                       'git fetch origin\ngit checkout main',
                       'git branch review "${{ inputs.commit }}"\ngit checkout devel',
                       'git fetch origin main devel\ngit branch review origin/devel\ngit checkout review'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n'), [])

    def test_literal_ref_aliases_and_opaque_consumers_cannot_launder_a_local_ref(self):
        before = '- run: git branch review "${{ inputs.commit }}"\n'
        for consumer, env in (
            ('git checkout refs/heads/review^0', ''),
            ('prefix=rev\ngit checkout "${prefix}iew"', ''),
            ('name=reviewx\ngit checkout "${name%x}"', ''),
            ('git checkout "$PICK"', 'env:\n  PICK: review\n'),
            ('git checkout "${{ env.PICK }}"', 'env:\n  PICK: review\n'),
            ("git checkout \"${{ 'review' }}\"", ''),
            (r'git checkout r\eview', ''),
            ("git checkout $'review'", ''),
            ("eval 'git checkout review'", ''),
            ("bash -c 'git checkout review'", ''),
            ("sh -c 'git checkout review'", ''),
            ('git checkout "$GITHUB_REF_NAME"', ''),
        ):
            with self.subTest(consumer=consumer):
                result = self.run_step(consumer + '\n', env, before=before)
                self.assertTrue(result)

    def test_unmodeled_ref_mutations_and_partial_arguments_fail_closed(self):
        for script in ('git update-ref --stdin', 'git branch -f', 'git tag -m',
                       'git fetch --depth', 'git switch -c', 'git checkout -B',
                       'git remote rename origin review', 'git remote -v rename origin review',
                       'git notes add -m message',
                       'git reflog expire --updateref refs/heads/review',
                       'git fetch --tags origin main',
                       'git fetch --multiple origin other',
                       'git fetch --refmap=refs/heads/*:refs/heads/* origin',
                       'git fetch https://example.invalid/repo',
                       'git config remote.origin.fetch +refs/heads/*:refs/heads/*\ngit fetch origin',
                       'git -c remote.origin.fetch=+refs/heads/*:refs/heads/* fetch origin'):
            with self.subTest(script=script):
                result = self.run_step(script + '\ngit checkout review\n')
                self.assertTrue(result)

    def test_remote_patterns_renames_copies_and_default_head_sources(self):
        for script in (
            'git fetch origin +refs/heads/*:refs/heads/incoming/*\ngit checkout incoming/feature',
            'git fetch --depth 1 origin\ngit branch review refs/remotes/origin/feature\ngit switch review',
            'git branch original "${{ inputs.commit }}"\ngit branch -m original review\ngit checkout review',
            'git branch original "${{ inputs.commit }}"\ngit branch -c original review\ngit checkout review',
            'git checkout "${{ inputs.commit }}"\ngit branch review\ngit checkout review',
            'git checkout "${{ inputs.commit }}"\ngit worktree add ../review\ngit checkout review',
            'git fetch origin\ngit symbolic-ref refs/heads/review refs/remotes/origin/feature\ngit checkout review',
        ):
            with self.subTest(script=script):
                result = self.run_step(script + '\n')
                self.assertTrue(result)
                self.assertTrue(any('checkout review' in item.expression or 'switch review' in item.expression
                                    or 'checkout incoming/feature' in item.expression for item in result), result)

    def test_trusted_options_read_only_modes_and_shell_aliases(self):
        for script in ('git branch --list\ngit tag --list\ngit remote -v\ngit notes list\ngit checkout devel',
                       'git config user.name "$UNKNOWN"\ngit checkout main',
                       'git switch --create=review devel\ngit checkout review',
                       'git checkout -breview devel\ngit switch review',
                       'git tag -m message -a candidate main\ngit checkout candidate',
                       'prefix=rev\ngit branch review main\ngit checkout "${prefix}iew"',
                       'git branch review main\ngit checkout "${{ env.PICK }}"'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n', 'env:\n  PICK: review\n'), [])

    def test_substitution_memoization_keeps_shell_context_and_refusal(self):
        script = 'echo "`git checkout main`"\n'
        for shells in (('bash', 'pwsh', 'bash'), ('pwsh', 'bash', 'pwsh')):
            taint = checker._Taint({})
            for shell in shells:
                with self.subTest(shells=shells, shell=shell):
                    self.assertEqual(checker._moves_head(script, taint, shell=shell), shell == 'bash')
        for limit in (0, 1, 4, 10, 25):
            with self.subTest(limit=limit), mock.patch.object(checker, 'MAX_TAINT_VISITS', limit):
                result = self.run_step('git fetch origin\ngit branch review origin/feature\ngit checkout review\n')
                self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)

    def test_backticks_invalidate_head_identity_but_literals_preserve_it(self):
        for script, exact in (('ignored=`git checkout main`', False),
                              ("echo '`git checkout main`'", True),
                              (r'echo \`git checkout main\`', True)):
            with self.subTest(script=script):
                between = '    - shell: bash\n      run: |\n' + textwrap.indent(script + '\n', '        ')
                producer = prepare_job(condition=WINDOWS_PROOF_IF, between=between)
                document = checker.load_yaml(workflow(producer, on=PULL_REQUEST) + consumer_of_prepared())
                self.assertEqual(checker._Taint(document).exact_head_sha(
                    '${{ needs.prep.outputs.sha }}', 'build', None), exact)

    def test_ref_tracking_exhaustion_is_always_a_finding(self):
        script = ('git fetch origin +refs/heads/*:refs/heads/incoming/*\n'
                  'git symbolic-ref refs/heads/review refs/heads/incoming/feature\n'
                  'git checkout review\n')
        step = '- shell: bash\n  run: |\n' + textwrap.indent(script, '    ')
        document = checker.load_yaml(workflow(privileged_job('devel', extra_steps=step)))
        for budget in (*range(0, 250, 5), 2000):
            taint = checker._Taint(document, budget=budget)
            with self.subTest(budget=budget), mock.patch.object(checker, '_Taint', return_value=taint):
                result = checker.analyze('wf.yml', document).findings
            self.assertTrue(result)
            if taint.exceeded:
                self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)

    def test_ref_provenance_is_monotone_and_confined_to_one_job(self):
        before = ('- run: git branch review "${{ inputs.commit }}"\n'
                  '- if: inputs.replace\n  run: git branch -f review devel\n')
        self.assertTrue(self.run_step('git checkout review\n', before=before))
        text = workflow(privileged_job('devel', extra_steps='- run: git branch review "${{ inputs.commit }}"\n',
                                       name='first') + privileged_job('devel', extra_steps='- run: git checkout review\n'))
        self.assertEqual(findings(text), [])

    def test_ambiguous_aliases_and_unknown_metadata_fail_closed(self):
        for script, env in (
            ('target=other\ntarget=review\ngit branch "$target" "${{ inputs.commit }}"\ngit checkout review', ''),
            ('target="$target"\ngit branch "$target" main\ngit checkout review', ''),
            ('target="$missing"\ngit branch "$target" main\ngit checkout review', ''),
            ('git branch "$TARGET" main\ngit checkout review', 'env:\n  TARGET: null\n'),
            ('git branch review "unterminated\ngit checkout review', ''),
            ('git fetch origin\ngit symbolic-ref refs/heads/a refs/heads/b\n'
             'git symbolic-ref refs/heads/b refs/heads/a\ngit checkout origin/feature', ''),
        ):
            with self.subTest(script=script, env=env):
                self.assertTrue(self.run_step(script + '\n', env))

    def test_pull_and_clone_share_fetch_ref_provenance(self):
        for script in ('git pull origin', 'git pull origin feature',
                       'git clone https://example.invalid/repo target',
                       'git clone --branch feature https://example.invalid/repo target',
                       'git clone --branch main https://example.invalid/repo target\ngit checkout origin/feature',
                       'git clone --branch', 'git clone --branch main', 'git pull --depth',
                       'git clone --reference --branch main target',
                       'git clone --branch ' + 'a' * 40 + ' https://example.invalid/repo target',
                       'git clone --unknown --branch main https://example.invalid/repo target',
                       'git clone -- --branch main https://example.invalid/repo target'):
            with self.subTest(script=script):
                self.assertTrue(self.run_step(script + '\n'))
        for script in ('git pull origin main', 'git pull --no-tags origin devel',
                       'git clone --branch main https://example.invalid/repo target',
                       'git clone -bdevel https://example.invalid/repo target',
                       'git clone --branch=main https://example.invalid/repo target',
                       'git clone --revision=' + 'a' * 40 + ' https://example.invalid/repo target'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n'), [])


class GitCommandBoundaryTests(unittest.TestCase):
    """Issue #1856: bound parsing and reject hidden executables and subcommands."""

    ENV = GitRunStepCheckoutTests.ENV
    run_step = GitRunStepCheckoutTests.run_step

    def test_repeated_commands_have_bounded_arguments_and_still_report_checkout(self):
        # The small case fails before an old parser can allocate quadratic storage for the large one.
        for count in (100, 10_000):
            script = 'git checkout ${{ inputs.commit }}; ' + 'git checkout main; ' * count
            started = time.monotonic()
            commands = checker._git_commands(script)
            self.assertLessEqual(sum(len(command[3]) for command in commands), len(script))
            self.assertTrue(any(command[2] == "checkout" for command in commands))
            result = self.run_step(script, self.ENV)
            self.assertTrue(any("inputs.commit" in item.atoms for item in result), result)
            self.assertLess(time.monotonic() - started, 10)

    def test_only_the_simple_commands_arguments_reach_git_or_gh(self):
        for tool in ("git checkout", "gh pr checkout"):
            for separator in (";", "&&", "||", "|", "&", "\n"):
                with self.subTest(tool=tool, separator=separator):
                    self.assertEqual(self.run_step(f'{tool} main {separator} echo "$REQUESTED"\n', self.ENV), [])
                    result = self.run_step(f'{tool} "$REQUESTED" {separator} {tool} main\n', self.ENV)
                    self.assertEqual([item.atoms for item in result], [("inputs.commit",)])
                    self.assertNotIn(separator.strip() or "\n", result[0].expression)

    def test_parsing_spends_the_budget_before_normalizing_or_allocating_results(self):
        with mock.patch.object(checker, "MAX_TAINT_VISITS", 0):
            with mock.patch.object(checker, "_script_body", side_effect=AssertionError("parsed before charging")):
                commands = checker._git_commands('git checkout main\n')
            self.assertEqual(commands[0][2], checker.UNPARSED_GIT)
        with mock.patch.object(checker, "MAX_TAINT_VISITS", 2):
            result = self.run_step('git checkout main; ' * 20)
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)
        taint = checker._Taint({}, budget=10)
        commands = checker._git_commands('git status\n', taint)
        spent = taint.visits
        self.assertIs(checker._git_commands('git status\n', taint), commands)
        self.assertEqual(taint.visits, spent)
        taint.charge(10)
        self.assertEqual(checker._git_commands('git status\n', taint)[0][2], checker.UNPARSED_GIT)

    def test_executable_case_suffix_and_paths_are_recognized_in_every_shell(self):
        for shell in ("bash", "pwsh", "cmd"):
            for name in ("Git", "git.exe", "GIT.exe", "/usr/bin/git", "/usr/bin/Git", "./git.exe",
                         r'C:\Git\bin\GIT.exe', '& git', '& git.exe',
                         '& "C:\\Program Files\\Git\\bin\\Git.exe"', 'sudo -u builder GIT.exe',
                         'env FLAG=value GIT.exe'):
                with self.subTest(shell=shell, name=name):
                    result = self.run_step(f'{name} checkout "$REQUESTED"\n', self.ENV, shell=shell)
                    self.assertEqual([item.atoms for item in result], [("inputs.commit",)])
            for name in ("GH", "Gh.exe", "/usr/bin/GH.exe", r'C:\bin\GH.exe', '& gh.exe'):
                with self.subTest(shell=shell, name=name):
                    result = self.run_step(f'{name} pr checkout "$REQUESTED"\n', self.ENV, shell=shell)
                    self.assertEqual([item.atoms for item in result], [("inputs.commit",)])

    def test_dynamic_command_names_fail_closed(self):
        for shell in ("bash", "pwsh", "cmd"):
            for name in ('$GIT', '${GIT}', '$env:GIT', '& $tool', '& "$tool"',
                         '${{ inputs.tool }}', '%GIT%', '${env:GIT}', '$GIT.exe',
                         '& "${tool}suffix"', '& $tools[0]', '. $tool', 'call %GIT%',
                         'sudo -u builder $GIT', 'env -- $GIT', 'command -- $GIT', 'exec -- $GIT',
                         'sudo -u builder "$GIT"', 'env -- "$GIT"'):
                with self.subTest(shell=shell, name=name):
                    result = self.run_step(f'{name} checkout "$REQUESTED"\n', self.ENV, shell=shell)
                    self.assertTrue(any("unparsable git command" in item.atoms for item in result), result)
        for script in ('eval \'Git checkout "$REQUESTED"\'', 'bash -c \'Git checkout "$REQUESTED"\'',
                       'pwsh -Command \'GIT.exe checkout "$REQUESTED"\'', 'cmd.exe /c \'GIT.exe checkout %REQUESTED%\'',
                       'bash -c \'"/usr/bin/git" checkout "$REQUESTED"\'',
                       'bash -c \'$tool checkout "$REQUESTED"\'', 'eval \'$tool checkout "$REQUESTED"\''):
            with self.subTest(script=script):
                result = self.run_step(script + '\n', self.ENV)
                self.assertTrue(any("unparsable git command" in item.atoms for item in result), result)
        self.assertEqual(self.run_step('bash helper.sh "$REQUESTED"\n', self.ENV), [])
        self.assertTrue(self.run_step('case "$mode" in *) $GIT checkout "$REQUESTED";; esac\n', self.ENV))
        self.assertEqual(self.run_step('sudo -u builder printf hi; echo "$REQUESTED" --flag\n', self.ENV), [])

    def test_alias_definitions_and_unknown_subcommands_fail_closed(self):
        for prefix in ("", "--global ", "--add "):
            with self.subTest(prefix=prefix):
                result = self.run_step(f"git config {prefix}alias.go '!git checkout'\ngit go \"$REQUESTED\"\n", self.ENV)
                self.assertTrue(any("unparsable git command" in item.atoms and "inputs.commit" in item.atoms
                                    for item in result), result)
        for arguments in ('"$REQUESTED"', 'main', ''):
            with self.subTest(arguments=arguments):
                result = self.run_step(f'git unknown-command {arguments}\n', self.ENV)
                self.assertTrue(any("unparsable git command" in item.atoms for item in result), result)

    def test_all_hidden_command_forms_invalidate_workspace_proofs(self):
        for script in ('Git checkout main', 'GIT.exe reset --hard main', 'GH.exe pr checkout 1',
                       '$GIT checkout main', '& $tool main', '${{ inputs.tool }} checkout main',
                       'git go main', 'git unknown-command'):
            with self.subTest(script=script):
                self.assertTrue(checker._moves_head(script))

    def test_quoted_and_escaped_operators_are_preserved_without_copying_the_next_command(self):
        for value in ('"main;&&||&|"', "'main;&&||&|'", r'main\;tail', r'main`&tail',
                      '${{ inputs.commit || \'main\' }}'):
            with self.subTest(value=value):
                commands = checker._git_commands(f'git checkout {value}; GH.exe pr checkout main',
                                                 shell="pwsh" if value == r'main`&tail' else "bash")
                self.assertEqual([(tool, sub, args) for _, tool, sub, args in commands],
                                 [("git", "checkout", " " + value), ("gh", "pr checkout", " main")])

    def test_windows_environment_arguments_are_tainted_too(self):
        for shell in ("bash", "pwsh"):
            self.assertEqual(self.run_step('git checkout "literal%REF%"\n', self.ENV, shell=shell), [])
        for script in ('GIT.exe checkout %REQUESTED%', '& $tool checkout %REQUESTED%',
                       'GIT.exe checkout %UNBOUND%'):
            with self.subTest(script=script):
                result = self.run_step(script + '\r\n', self.ENV, shell="cmd")
                self.assertTrue(result)
                self.assertTrue(any("inputs.commit" in item.atoms or
                                    "unresolved environment variable UNBOUND" in item.atoms for item in result), result)

    def test_partial_and_oversized_inputs_are_refused_within_the_budget(self):
        with mock.patch.object(checker, "MAX_TAINT_VISITS", 2):
            result = self.run_step(' ' * 513 + 'Git checkout "$REQUESTED"', self.ENV)
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)
        for script in ('Git -C "unfinished', 'GIT.exe --git-dir', 'git unknown-command',
                       '& "$tool checkout main', 'bash -c "unfinished'):
            with self.subTest(script=script):
                self.assertTrue(self.run_step(script, self.ENV))
        self.assertEqual(checker._git_commands(''), ())
        self.assertEqual(checker._git_commands('# Git checkout "$REQUESTED"\n'), ())

    def test_overlapping_command_scans_spend_the_work_budget(self):
        taint = checker._Taint({}, budget=10)
        script = 'bash $(' * 100 + 'echo done' + ')' * 100
        with mock.patch.object(checker, "_Taint", return_value=taint):
            commands = checker._git_commands(script)
        self.assertTrue(any(command[2] == checker.UNPARSED_GIT for command in commands), commands)
        self.assertTrue(taint.exceeded)
        self.assertLessEqual(taint.visits, taint.budget + 1)

    def test_workspace_taint_and_identity_refuse_unknown_commands_and_spent_budgets(self):
        for script in ('GIT.exe checkout main', 'git go main', '& $tool main'):
            with self.subTest(script=script):
                document = checker.load_yaml(workflow(prepare_job(
                    condition=WINDOWS_PROOF_IF, between=f'    - run: |\n        {script}\n'), on=PULL_REQUEST))
                source = document["jobs"]["prep"]["steps"][-1]
                taint = checker._Taint(document)
                self.assertEqual(taint._workspace_atoms("steps.rev.outputs.sha", "prep", source),
                                 {"unresolved steps.rev.outputs.sha"})
                self.assertFalse(taint._workspace_is_head_sha("prep", source, frozenset()))
        taint = checker._Taint({}, budget=0)
        with mock.patch.object(checker, "_Taint", return_value=taint):
            self.assertTrue(checker._moves_head('git log main'))
        self.assertTrue(taint.exceeded)

    def test_only_a_proven_setup_python_executable_is_exempt_from_dynamic_refusal(self):
        for name in ('${{ steps.python.outputs.python-path }}', '$env:PYTHON'):
            with self.subTest(name=name):
                command = f'& "{name}" "$REQUESTED"\n'
                step = {"run": command, "shell": "pwsh", "env": {
                    "PYTHON": "${{ steps.python.outputs.python-path }}", "REQUESTED": "${{ inputs.commit }}"}}
                producer = {"id": "python", "uses": "actions/setup-python@v6"}
                document = {"on": "workflow_dispatch", "jobs": {"build": {
                    "runs-on": ["self-hosted"], "steps": [producer, step]}}}
                self.assertEqual(checker.analyze("wf.yml", document).findings, [])
                with mock.patch.object(checker, "MAX_TAINT_VISITS", 2):
                    limited = checker.analyze("wf.yml", document).findings
                self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in limited), limited)
                for producers, run, env in (
                    ([], command, step["env"]),
                    ([{"id": "python", "uses": "other/action@v1"}], command, step["env"]),
                    ([producer, producer], command, step["env"]),
                    ([producer], 'echo hello\n' + command, step["env"]),
                    ([producer], '$env:PYTHON = "git"\n' + command, step["env"]),
                    ([producer], command.replace("python-path", "unknown"), {"REQUESTED": "${{ inputs.commit }}"}),
                    ([producer], command.replace(name, "$env:PYTHON"), {
                        "PYTHON": "${{ steps.python.outputs.python-path }}",
                        "python": "git", "REQUESTED": "${{ inputs.commit }}"}),
                ):
                    document["jobs"]["build"]["steps"] = producers + [dict(step, run=run, env=env)]
                    result = checker.analyze("wf.yml", document).findings
                    self.assertTrue(any("unparsable git command" in item.atoms for item in result), result)


class ExecutableExpansionTests(unittest.TestCase):
    """Issue #1856: expansion output in command position is an opaque executable."""

    ENV = GitRunStepCheckoutTests.ENV
    run_step = GitRunStepCheckoutTests.run_step

    def test_command_position_substitution(self):
        script = '$(printf git) checkout "$REQUESTED"\n'
        self.assertTrue(self.run_step(script, self.ENV))
        self.assertTrue(checker._moves_head(script))

    def assert_opaque(self, script, *, shell="bash"):
        result = self.run_step(script + '\n', self.ENV, shell=shell)
        self.assertTrue(any("unparsable git command" in item.atoms for item in result), result)
        self.assertTrue(checker._moves_head(script, shell=shell))

    def assert_untainted_opaque(self, script, *, shell="bash", env=""):
        self.assertEqual(self.run_step(script + '\n', env, shell=shell), [])
        self.assertTrue(checker._moves_head(script, shell=shell))
        between = f'    - shell: {shell}\n      run: |\n' + textwrap.indent(script + '\n', '        ')
        for checkout, condition, on in ((HEAD_CHECKOUT, WINDOWS_PROOF_IF, PULL_REQUEST),
                                         (InterveningActionWorkspaceAtomsTests.DEVEL, "", DISPATCH)):
            with self.subTest(checkout=checkout):
                producer = prepare_job(checkout=checkout, condition=condition, between=between)
                document = checker.load_yaml(workflow(producer, on=on) + consumer_of_prepared(condition))
                taint = checker._Taint(document)
                source = document["jobs"]["prep"]["steps"][-1]
                self.assertFalse(taint.exact_head_sha('${{ needs.prep.outputs.sha }}', 'build', None))
                self.assertEqual(taint._workspace_atoms("steps.rev.outputs.sha", "prep", source),
                                 {"unresolved steps.rev.outputs.sha"})
                result = checker.analyze('wf.yml', document).findings
                self.assertEqual([item.expression for item in result], ['${{ needs.prep.outputs.sha }}'])

    def test_tainted_executable_words_are_findings_in_every_shell(self):
        for shell, name in (("bash", '"$TOOL"'), ("pwsh", '& "$env:TOOL"'),
                            ("cmd", '%TOOL%'), ("bash", '${{ inputs.tool }}'),
                            ("bash", '$(printf "$TOOL")')):
            for args in ('', ' checkout main'):
                with self.subTest(shell=shell, name=name, args=args):
                    result = self.run_step(name + args + '\n',
                                           'env:\n  TOOL: ${{ inputs.tool }}\n', shell=shell)
                    self.assertTrue(any("inputs.tool" in item.atoms for item in result), result)
        for script in ('TOOL="$REQUESTED"\n"$TOOL" checkout main',
                       '$(printf "${{ inputs.tool }}") checkout main',
                       '"${{ github.event.pull_request.head.ref }}" checkout main'):
            with self.subTest(script=script):
                self.assert_opaque(script)

    def test_dynamic_checkout_of_a_tainted_literal_local_ref(self):
        before = '- run: git branch review "${{ inputs.commit }}"\n'
        for script, env in (('$(printf git) checkout review', ''),
                            ('$(printf git) checkout refs/heads/review^0', ''),
                            ('$(printf git) checkout "$PICK"', 'env:\n  PICK: review\n'),
                            ('"$PICK" main', 'env:\n  PICK: review\n'),
                            ('$(printf git) checkout review > output', ''),
                            ('$(printf git) > output checkout review', ''),
                            ('$(printf git) checkout "$(printf review)"', ''),
                            ('`printf git` checkout review', ''),
                            ('g`git checkout review; printf it` checkout main', ''),
                            ("eval 'git checkout review'", '')):
            with self.subTest(script=script):
                result = self.run_step(script + '\n', env, before=before)
                self.assertTrue(any("inputs.commit" in item.atoms for item in result), result)
        self.assertTrue(self.run_step('git branch review "${{ inputs.commit }}"\n'
                                      '$(printf git) checkout review\n'))
        self.assertTrue(self.run_step('& "$env:TOOL`_suffix" checkout review\n',
                                      'env:\n  TOOL: /opt/tool\n', shell="pwsh", before=before))

    def test_runner_path_with_untainted_arguments_is_clean(self):
        self.assert_untainted_opaque('"${RUNNER_TEMP}/tool/bin/python" -m x')

    def test_untainted_substitution_invalidates_a_later_trusted_workspace_revision(self):
        self.assert_untainted_opaque('$(printf git) checkout main')

    def test_unrelated_tainted_refs_do_not_taint_dynamic_calls(self):
        before = '- run: git branch review "${{ inputs.commit }}"\n'
        self.assertEqual(self.run_step('$(printf git) checkout main\n', before=before), [])
        before = '- run: git fetch origin "${{ inputs.commit }}:refs/heads/review"\n'
        self.assertEqual(self.run_step('$(printf git) checkout main\n', before=before), [])
        result = self.run_step('$(printf git) checkout FETCH_HEAD\n', before=before)
        self.assertTrue(any("inputs.commit" in item.atoms for item in result), result)

    def test_literal_bindings_and_unknown_values_do_not_create_source_taint(self):
        for script, env in (('"${{ runner.temp }}/tool" -m x', ''),
                            ('"${{ env.TOOL }}" -m x', 'env:\n  TOOL: /opt/tool\n'),
                            ('"$TOOL" -m x', 'env:\n  TOOL: /opt/tool\n'),
                            ('TOOL=/opt/tool\n"$TOOL" -m x', ''),
                            ('"${{ steps.unknown.outputs.tool }}" -m x', ''),
                            ('$(printf git) checkout "$UNKNOWN"', '')):
            with self.subTest(script=script):
                self.assert_untainted_opaque(script, env=env)

    def test_dynamic_expansion_and_alias_scans_refuse_exhausted_bounds(self):
        script = 'A=$B\nB=$C\nC=$D\nD=$E\nE=$F\nF="$REQUESTED"\n"$A" checkout main\n'
        result = self.run_step(script, self.ENV)
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)

        for script in ('alias pick=git\n' * 10, '$(printf git) checkout review'):
            with self.subTest(script=script):
                with mock.patch.object(checker, "MAX_TAINT_VISITS", 2):
                    result = self.run_step(script)
                self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)
        nested = 'printf git'
        for _ in range(4):
            nested = 'printf $(' + nested + ')'
        result = self.run_step('$(' + nested + ') checkout main\n')
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)

    def test_unknown_executable_variable_scans_spend_the_shared_budget(self):
        script = ''.join(f'$missing{i}' for i in range(200))
        taint = checker._Taint({}, budget=10)
        with mock.patch.object(checker, "_shell_assignments", wraps=checker._shell_assignments) as assignments:
            _, hard = checker._argument_items(taint, script, script, "build", {})
        self.assertTrue(taint.exceeded)
        self.assertIn(checker.BUDGET_ATOM, hard)
        self.assertLessEqual(assignments.call_count, taint.budget)

    def test_substitution_variable_and_expansion_executables(self):
        for name in ('`printf git`', '$GIT', '"$GIT"', '${GIT:-git}', '"${GIT:-git}"',
                     '$(printf git)', '"$(printf git)"', 'g$(printf it)', '$(printf g)it',
                     '"$DIR/git"', '${DIR}/git', "$'git'", '$"git"', '$((1 + 2))',
                     'g{it,h}', '{git,gh}', 'g*', 'g?t', '[g]it', '~/bin/git', '@(git)', '+(git)', '!(gh)'):
            with self.subTest(name=name):
                self.assert_opaque(name + ' checkout "$REQUESTED"')

    def test_opaque_executables_refuse_literal_refs_and_no_arguments(self):
        for name in ('$(printf git)', '`printf git`', '"`printf git`"', 'g`printf it`', '$GIT', '"$GIT"', '${GIT:-git}',
                     'g{it,h}', 'g*', "$'git'", 'g$(printf i)`printf t`',
                     '"$(printf g)`printf it`"', '{gi,gh}`printf t`'):
            for args in (' checkout main', ''):
                with self.subTest(name=name, args=args):
                    self.assert_untainted_opaque(name + args)
        self.assertEqual(self.run_step('$(printf git) checkout "$REQUESTED"\n', self.ENV,
                                       header="ubuntu-24.04"), [])

    def test_literal_quoted_concatenated_and_escaped_executables(self):
        for name in ('"git"', "'git'", "'g'it", 'g"i"t', r'g\it', r'\git', r'g\i\t',
                     '"/usr/bin/"g"it"'):
            with self.subTest(name=name):
                result = self.run_step(name + ' checkout "$REQUESTED"\n', self.ENV)
                self.assertEqual([item.atoms for item in result], [("inputs.commit",)])
                self.assertEqual(self.run_step(name + ' checkout main\n'), [])
                self.assertTrue(checker._moves_head(name + ' checkout main'))
        self.assertEqual(self.run_step('g`it checkout "$REQUESTED"\n', self.ENV, shell="pwsh")[0].atoms,
                         ("inputs.commit",))
        self.assertEqual(self.run_step('git -C "C:/a`"b" checkout main\n', shell="pwsh"), [])

    def test_comments_and_continuations_cannot_hide_an_executable(self):
        for script in ('g\\\nit checkout "$REQUESTED"',
                       '# comment\\\n$GIT checkout "$REQUESTED"',
                       "echo '\n# '\n$GIT checkout \"$REQUESTED\"",
                       'echo $(printf hi)#$(git checkout "$REQUESTED")'):
            with self.subTest(script=script):
                self.assertTrue(self.run_step(script + '\n', self.ENV))
                self.assertTrue(checker._moves_head(script, shell="bash"))
        for script in ('# $GIT checkout "$REQUESTED"', 'printf done # $(git checkout "$REQUESTED")',
                       'git checkout main # $REQUESTED', '# `printf git` checkout main'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n', self.ENV), [])
        self.assertTrue(self.run_step('g`\nit checkout "$REQUESTED"\r\n', self.ENV, shell="pwsh"))
        for shell, escape in (("bash", "\\"), ("pwsh", "`")):
            for script in (f'git {escape}\n checkout main', f'git checkout {escape}\n main'):
                with self.subTest(shell=shell, script=script):
                    self.assertEqual(self.run_step(script + '\n', shell=shell), [])

    def test_expansion_executables_after_prefixes_wrappers_and_case_arms(self):
        for template in ('{}', 'sudo {}', 'sudo -u builder {}', 'env {}', 'env -i FLAG=value {}',
                         'env -u OMIT {}', 'command -p {}', 'command -- {}', 'exec {}', 'exec -a git {}',
                         'time -p {}', 'FLAG=value {}', 'A=one B=two {}', '! {}', '{{ {}; }}', '({})',
                         'if true; then {}; fi', 'while false; do {}; done',
                         'case "$mode" in *) {};; esac', 'case "$mode" in\n  a|b) {};;\nesac',
                         'A=$(value=x; printf value) {}', 's"ud"o {}', r'co\mmand -p {}',
                         "'exec' {}", 'builtin command {}', '< input {}', '2>/dev/null {}',
                         'A=value > output {}', 'command \\\n -p {}', 'command "-p" {}',
                         'sudo "-u" builder {}', 'env "FLAG=value" {}', '/usr/bin/env {}',
                         '/usr/bin/sudo -u builder {}'):
            for name in ('$(printf git)', '"$GIT"'):
                with self.subTest(template=template, name=name):
                    self.assert_opaque(template.format(name + ' checkout "$REQUESTED"'))

    def test_substitution_bodies_are_still_scanned(self):
        for script in ('$(git checkout "$REQUESTED"; printf git) checkout main',
                       'echo "$(git checkout "$REQUESTED")"',
                       'A=$(git checkout "$REQUESTED") printf done',
                       'sudo -u "$(git checkout "$REQUESTED")" printf done'):
            with self.subTest(script=script):
                commands = checker._git_commands(script, shell="bash")
                self.assertTrue(any(tool == "git" and sub == "checkout" and '$REQUESTED' in args
                                    for _, tool, sub, args in commands), commands)
                self.assertTrue(self.run_step(script + '\n', self.ENV))

    def test_opaque_calls_invalidate_workspace_taint_and_head_identity(self):
        for script in ('$(printf git) checkout main', '$GIT checkout main', 'eval "git checkout main"'):
            with self.subTest(script=script):
                self.assert_untainted_opaque(script)

    def test_powershell_values_and_invocation_operator_are_distinct(self):
        for script in ('$value -eq "main"', '$value', '"$value"',
                       '$files[$_.Name] = (Get-FileHash $_.FullName)',
                       '[System.IO.Path]::GetFileName($_.Path)', '$_.Hash.ToLower()'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n', shell="pwsh"), [])
        for script in ('& ($GIT) checkout main', '& "$GIT" -eq "$REQUESTED"'):
            with self.subTest(script=script):
                self.assert_opaque(script, shell="pwsh")
        for script in ('& "$GIT"', '& "$DIR/git" checkout main', '& "$GIT" > output'):
            with self.subTest(script=script):
                self.assert_untainted_opaque(script, shell="pwsh")

    def test_literal_non_git_arguments_and_shell_values_stay_clean(self):
        for script in ('echo "$(printf git) checkout $REQUESTED"', 'printf "%s" "$(printf git)"',
                       'value=$(printf git)\nprintf "%s" "$value"',
                       'sudo printf "%s" "$(printf git)" "$REQUESTED"',
                       "echo '$GIT checkout main'", "'g*' checkout main", r"'g\it' checkout main",
                       'command -v "$GIT"', 'env FLAG=value printf "%s" "$REQUESTED"',
                       'env FLAG="$(printf git)" printf done',
                       'bash /opt/helper.sh "$REQUESTED"',
                       'case "$mode" in\n  *) printf done;;\nesac'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n', self.ENV), [])
                self.assertFalse(checker._moves_head(script, shell="bash"))

    def test_inline_evaluation_aliases_and_function_bodies(self):
        for script in ('eval "git checkout $REQUESTED"',
                       r'e\val "git checkout $REQUESTED"', "'e'val \"git checkout $REQUESTED\"",
                       'alias pick=\'git checkout "$REQUESTED"\'\npick',
                       'alias pick=\'git checkout\'\npick "$REQUESTED"',
                       'pick() { "$GIT" "$@"; }; pick "$REQUESTED"'):
            with self.subTest(script=script):
                self.assert_opaque(script)
        for script in ('eval "$CODE"', 'eval "git checkout main"', 'sh -c "$CODE"',
                       'bash -c "$CODE"', 'bash -ec "$CODE"', 'bash --noprofile -c "$CODE"'):
            with self.subTest(script=script):
                self.assert_untainted_opaque(script)
                self.assert_opaque(script.replace('$CODE', '$REQUESTED').replace('checkout main', 'checkout $REQUESTED'))
        self.assertTrue(self.run_step('eval "git checkout $REQUESTED"\n', self.ENV, before=PROOF_STEP))
        self.assertEqual(self.run_step('pick() { printf done; }; pick\n'), [])
        for script in ('pick() { git checkout "$@"; }; pick "$REQUESTED"',
                       'function pick { git checkout "$@"; }; pick "$REQUESTED"'):
            with self.subTest(script=script):
                result = self.run_step(script + '\n', self.ENV)
                self.assertTrue(any("unresolved shell variable @" in item.atoms for item in result), result)
                self.assertTrue(checker._moves_head(script, shell="bash"))

    def test_xargs_command_operand_and_env_split_strings(self):
        for script in ('xargs -0 git checkout "$REQUESTED"', 'xargs "unfinished',
                       'env -S \'git checkout "$REQUESTED"\'', 'env --split-string="$CODE"', 'env -S'):
            with self.subTest(script=script):
                self.assert_opaque(script)
        for script in ('xargs git', 'xargs -n 1 git', r'xargs g\it', "xargs 'g'it", 'xargs "$GIT"',
                       'xargs bash -c "$CODE"', 'xargs -I {} {}', 'xargs --unknown git', 'xargs -n',
                       "env FLAG=$(printf 'value git checkout main') printf done", 'sudo FLAG=$FLAGS printf done'):
            with self.subTest(script=script):
                self.assert_untainted_opaque(script)
        for shell in ('bash', 'pwsh', 'cmd'):
            with self.subTest(shell=shell):
                self.assert_untainted_opaque(r'xargs C:\Git\bin\git.exe', shell=shell)
        for script in ('xargs', 'xargs -0 rm -f --', 'xargs -n 1 printf "%s"', 'xargs -- printf done'):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script + '\n'), [])

    def test_unknown_wrapper_options_and_partial_command_words(self):
        for script in ('sudo --unknown "$GIT"', 'env --unknown "$GIT"', 'command -z "$GIT"',
                       'exec -z "$GIT"', 'time -z "$GIT"', 'sudo -u', 'env -u', 'exec -a',
                       '$(printf git', '@(git', '+(git', '!(git', '"$GIT', '${{ inputs.tool', '`printf git',
                       '$GIT -eq "$REQUESTED"'):
            with self.subTest(script=script):
                self.assert_opaque(script)
        self.assert_untainted_opaque('$GIT > output')
        for script in ('<', '2>', '< "unfinished'):
            with self.subTest(script=script):
                self.assert_opaque(script)
        self.assertEqual(checker._git_commands(' \n', shell="bash"), ())

    def test_here_documents_are_data_and_resume_command_detection(self):
        for script in ("cat <<'EOF'\n$GIT checkout $REQUESTED\nEOF\n",
                       'cat <<EOF\nliteral data\nEOF\n',
                       "cat <<-'EOF'\n\t$GIT\n\tEOF\n", "cat <<'ONE' <<'TWO'\n$GIT\nONE\n$GIT\nTWO\n"):
            with self.subTest(script=script):
                self.assertEqual(self.run_step(script, self.ENV), [])
                self.assert_opaque(script + '$(printf git) checkout "$REQUESTED"')
        for script in ('cat <<EOF\n$(git checkout "$REQUESTED")\nEOF',
                       "cat <<'EOF'\nunclosed", 'cat <<', 'cat <<"bad delimiter"\n',
                       'cat <<EOF\n$REQUESTED\nEOF'):
            with self.subTest(script=script):
                self.assert_opaque(script)

    def test_substitution_depth_and_scan_work_share_the_existing_budget(self):
        for budget in (0, 1, 2, 5, 10, 25):
            taint = checker._Taint({}, budget=budget)
            script = '$(printf ' * 20 + 'git' + ')' * 20 + ' checkout main'
            with self.subTest(budget=budget):
                commands = checker._git_commands(script, taint, shell="bash")
                self.assertTrue(any(sub == checker.UNPARSED_GIT for _, _, sub, _ in commands))
                self.assertTrue(taint.exceeded)
                self.assertLessEqual(taint.visits, budget + 1)
        for script in ('$(printf git) checkout main', 'echo "$(printf git)"'):
            taint = checker._Taint({})
            commands = checker._git_commands(script, taint, shell="bash")
            visits = taint.visits
            self.assertIs(checker._git_commands(script, taint, shell="bash"), commands)
            self.assertEqual(taint.visits, visits)

    def test_unknown_shell_and_bash_do_not_share_expression_classification(self):
        script = '$result.status -eq main'
        for shells in ((None, 'bash', 'pwsh'), ('pwsh', 'bash', None), ('bash', None, 'bash')):
            taint = checker._Taint({})
            for shell in shells:
                with self.subTest(shells=shells, shell=shell):
                    self.assertEqual(checker._moves_head(script, taint, shell=shell), shell == 'bash')


class GitGlobalOptionTests(unittest.TestCase):
    """#1856: git global options that take a separate (possibly quoted) value must not hide a subcommand."""

    ENV = GitRunStepCheckoutTests.ENV
    run_step = GitRunStepCheckoutTests.run_step

    def flagged(self, script, env=None, **kwargs):
        return self.run_step(script, self.ENV if env is None else env, on="on:\n  pull_request:\n", **kwargs)

    def test_global_options_with_values_do_not_hide_an_untrusted_checkout(self):
        for script in (
            'git -c core.quotePath=false checkout "$REQUESTED"\n',
            'git -c core.quotePath=false -c advice.detachedHead=false switch --detach "$REQUESTED"\n',
            'git --work-tree "$GITHUB_WORKSPACE" checkout "$REQUESTED"\n',
            'git --work-tree="$GITHUB_WORKSPACE" checkout "$REQUESTED"\n',
            'git -C "/path with spaces" checkout "$REQUESTED"\n',
            "git -C '/path with spaces' reset --hard \"$REQUESTED\"\n",
            'git -C /path\\ with\\ spaces checkout "$REQUESTED"\n',
            'git --git-dir .git --namespace ns checkout "$REQUESTED"\n',
            'git --git-dir=/x/.git --super-prefix=sub/ checkout "$REQUESTED"\n',
            'git --config-env core.editor=EDITOR checkout "$REQUESTED"\n',
            'git --no-pager -C "a b" -c "user.name=A B" cherry-pick "$REQUESTED"\n',
            'git -c "core.sshCommand=ssh -i key" merge "$REQUESTED"\n',
            'git -C "a b" checkout ${{ inputs.commit }}\n',
            'git -c core.quotePath=false \\\n  checkout "$REQUESTED"\n',
        ):
            with self.subTest(script=script):
                result = self.flagged(script, env=self.ENV)
                self.assertGreaterEqual(len(result), 1)
                self.assertIn("inputs.commit", result[0].atoms)

    def test_global_options_with_values_in_powershell_are_parsed_too(self):
        result = self.flagged("git -C 'a b' -c core.quotePath=false checkout $env:REQUESTED\n", shell="pwsh")
        self.assertEqual([item.atoms for item in result], [("inputs.commit",)])

    def test_global_options_do_not_flag_trusted_or_read_only_commands(self):
        for script in (
            'git -C "/path with spaces" checkout main\n',
            'git -c core.quotePath=false status --short\n',
            'git --no-pager -C "a b" log --oneline -n 1 "$REQUESTED"\n',
            'git --version\n',
            'git --work-tree "$GITHUB_WORKSPACE" diff --stat\n',
            'echo "see git for details"\n',
        ):
            with self.subTest(script=script):
                self.assertEqual(self.flagged(script), [])

    def test_an_invocation_that_cannot_be_parsed_fails_closed(self):
        for script in (
            'git --not-a-real-option checkout main\n',
            'git -Cpath checkout main\n',
            'git -c alias.go=checkout go "$REQUESTED"\n',
            'git --config-env=alias.go=ALIAS go main\n',
            'git -C "unterminated checkout main\n',
            'git "$GIT_SUBCOMMAND" main\n',
            'git -C\n',
        ):
            with self.subTest(script=script):
                result = self.flagged(script, env="")
                self.assertEqual(len(result), 1)
                self.assertIn("unparsable git command", result[0].atoms)

    def test_a_fetched_untrusted_ref_still_reaches_a_checkout_behind_global_options(self):
        script = 'git -c protocol.version=2 fetch origin "$REQUESTED"\ngit -C "a b" checkout FETCH_HEAD\n'
        result = self.flagged(script)
        self.assertEqual([item.atoms for item in result], [("inputs.commit",)])


def alias_chain_script(repeats: int) -> str:
    """`a -> b -> c -> d` assignments repeated `repeats` times; `d` carries a dispatch input."""
    lines = []
    for target, source in (("a", "$b"), ("b", "$c"), ("c", "$d"), ("d", "${{ inputs.commit }}")):
        lines += [f"{target}={source}"] * repeats
    return "\n".join(lines) + '\ngit checkout "$a"\n'


class ShellAliasWorkBudgetTests(unittest.TestCase):
    """#1856: shell-alias expansion is memoized, deduplicated and charged to the shared work budget."""

    def document(self, repeats):
        step = "- name: Move\n  shell: bash\n  run: |\n" + textwrap.indent(alias_chain_script(repeats), "    ")
        return checker.load_yaml(workflow(privileged_job("devel", extra_steps=step)))

    def argument_items(self, document, taint):
        job = document["jobs"]["build"]
        step = job["steps"][-1]
        _, _, _, args = next(command for command in checker._git_commands(step["run"]) if command[2] == "checkout")
        return checker._argument_items(taint, args, step["run"], "build", step)

    def test_repeated_assignments_resolve_to_one_item_within_the_budget(self):
        document = self.document(20)
        taint = checker._Taint(document)
        items, hard = self.argument_items(document, taint)
        self.assertEqual(len(items), 1)
        self.assertEqual(hard, set())
        self.assertFalse(taint.exceeded)
        self.assertLessEqual(taint.visits, 6 * 20)
        result = checker.analyze("wf.yml", document).findings
        self.assertEqual([item.atoms for item in result], [("inputs.commit",)])

    def test_expansion_work_is_charged_to_the_shared_budget(self):
        document = self.document(20)
        with mock.patch.object(checker, "MAX_TAINT_VISITS", 50):
            result = checker.analyze("wf.yml", document).findings
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)
        taint = checker._Taint(document, budget=50)
        _, hard = self.argument_items(document, taint)
        self.assertTrue(taint.exceeded)
        self.assertIn(checker.BUDGET_ATOM, hard)

    def test_an_oversized_alias_chain_is_refused_quickly_and_without_a_result_blowup(self):
        # Every alias link costs at least one visit, so this chain always overruns the budget.
        document = self.document(checker.MAX_TAINT_VISITS)
        started = time.monotonic()
        taint = checker._Taint(document)
        items, hard = self.argument_items(document, taint)
        result = checker.analyze("wf.yml", document).findings
        self.assertLess(time.monotonic() - started, 10)
        self.assertLessEqual(len(items), 4)
        self.assertTrue(taint.exceeded)
        self.assertIn(checker.BUDGET_ATOM, hard)
        self.assertTrue(any(checker.BUDGET_ATOM in item.atoms for item in result), result)

    def test_a_trusted_alias_chain_is_quiet(self):
        text = alias_chain_script(10).replace("${{ inputs.commit }}", "devel")
        step = "- name: Move\n  shell: bash\n  run: |\n" + textwrap.indent(text, "    ")
        self.assertEqual(findings(workflow(privileged_job("devel", extra_steps=step))), [])


class CommandLineTests(unittest.TestCase):
    def test_malformed_flow_is_a_named_cli_parse_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "malformed.yml"
            for text in ("name: [}", "x: {a: 1]", "x: [1, 2", "x: {a", "x: [[}]"):
                with self.subTest(text=text):
                    path.write_text(text, encoding="utf-8")
                    result = subprocess.run(
                        [sys.executable, "-I", "-B", str(HERE / "check_workflow_trusted_checkout.py"), str(path)],
                        capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS,
                    )
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertIn(path.name, result.stderr)
                    self.assertNotIn("Traceback", result.stderr)

    def run_main(self, arguments: list[str]) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = checker.main(arguments)
        return code, out.getvalue(), err.getvalue()

    def test_exit_codes_and_messages(self):
        code, out, err = self.run_main([str(FIXTURES / "native_smoke_unguarded.yml")])
        self.assertEqual(code, 1)
        self.assertIn("job 'smoke'", out)
        self.assertIn("1 unguarded privileged checkout", err)
        code, out, _ = self.run_main([str(FIXTURES / "native_smoke_guarded.yml")])
        self.assertEqual(code, 0)
        self.assertIn("OK", out)
        code, out, _ = self.run_main(["--root", str(ROOT)])
        self.assertEqual(code, 0)

    def test_relocated_checker_uses_the_explicit_workspace_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            script = root / "checker.py"
            script.write_bytes((HERE / "check_workflow_trusted_checkout.py").read_bytes())
            workspace = root / "workspace"
            workflows = workspace / ".github" / "workflows"
            workflows.mkdir(parents=True)
            fixture = workflows / "fixture.yml"
            for source, expected in (("native_smoke_guarded.yml", 0), ("native_smoke_unguarded.yml", 1)):
                fixture.write_bytes((FIXTURES / source).read_bytes())
                with self.subTest(source=source):
                    result = subprocess.run(
                        [sys.executable, "-I", "-B", str(script), "--root", str(workspace)],
                        cwd=root, capture_output=True, text=True, encoding="utf-8", timeout=child_timeout(HANG_GUARD_SECONDS),
                    )
                    self.assertEqual(result.returncode, expected, result.stderr)
                    self.assertIn("1 privileged checkout" if expected == 0 else ".github/workflows/fixture.yml",
                                  result.stdout)

    def test_unreadable_yaml_fails_closed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / ".github" / "workflows").mkdir(parents=True)
            (root / ".github" / "workflows" / "a.yml").write_text("jobs:\n  a: &x\n    runs-on: y\n", encoding="utf-8")
            code, _, err = self.run_main(["--root", str(root)])
            self.assertEqual(code, 2)
            self.assertIn("a.yml", err)
            empty = Path(directory) / "empty"
            empty.mkdir()
            self.assertEqual(self.run_main(["--root", str(empty)])[0], 2)

    def test_checker_is_registered_in_the_python_lane_and_the_public_tree_job(self):
        sys.path.insert(0, str(HERE))
        import ci_paths

        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/ci/test_check_workflow_trusted_checkout.py"), 1)
        self.assertIn("tools/ci/check_workflow_trusted_checkout.py", ci_paths.PYTHON_MODULES)
        workflow_path = ROOT / ".github" / "workflows" / "ci.yml"
        document = checker.load_yaml(workflow_path.read_text(encoding="utf-8"))
        steps = {step["name"]: step for step in document["jobs"]["public-tree"]["steps"]}
        self.assertIn('python3 -I -B "$RUNNER_TEMP/check_workflow_trusted_checkout_base.py" --root "$GITHUB_WORKSPACE"',
                      steps["Check workflow trusted checkout"]["run"])
        self.assertNotIn("check_workflow_trusted_checkout.py", steps["Validate publishable tree"]["run"])


if __name__ == "__main__":
    unittest.main()
