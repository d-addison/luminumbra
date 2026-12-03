#!/usr/bin/env python3
"""Contract tests for check_workflow_trusted_checkout.py. Run as: python3 tools/ci/test_check_workflow_trusted_checkout.py"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = HERE / "workflow_trusted_checkout_fixtures"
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
    $uri = "https://api.github.com/repos/$env:GH_REPO/compare/$($env:REQUESTED)...main?per_page=1"
    $result = Invoke-RestMethod -Uri $uri
    if ($result.status -notin @('ahead', 'identical')) { throw 'untrusted commit' }
"""


class ReaderTests(unittest.TestCase):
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
        self.assertEqual([item.atoms for item in findings(text)], [("github.event.workflow_run.head_branch",)])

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
        self.assertEqual(findings(cycle), [])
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
          env:
            COMMIT: ${{ inputs.commit }}
          run: |
            git fetch --no-tags origin main
            git merge-base --is-ancestor "$COMMIT" origin/main
        """
        self.assertEqual(findings(workflow(privileged_job("${{ inputs.commit }}", before=guard))), [])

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
        self.assertEqual(self.run_if(WINDOWS_PROOF_IF, "${{ github.head_ref }}"), [])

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
            "contains(github.event.pull_request.labels.*.name, 'ok')"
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
        self.assertEqual(taint.reference_atoms("needs.changes.outputs.head_sha", "windows-msvc", None), set())
        self.assertTrue(checker.label_guard_holds(document["jobs"]["windows-msvc"]["if"]))


class CommandLineTests(unittest.TestCase):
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
        if workflow_path.is_file():
            self.assertIn(
                "python3 -I -B tools/ci/check_workflow_trusted_checkout.py",
                workflow_path.read_text(encoding="utf-8"),
            )


if __name__ == "__main__":
    unittest.main()
