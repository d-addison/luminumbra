`generate_sbom.py` produces an SPDX 2.3 inventory of package files. It does not
resolve dependencies, identify component versions, or audit file licenses.
The project's declared license is MIT; bundled third-party notices still apply.
Per-file licenses and copyrights remain `NOASSERTION`.

For a source release, inventory the exact archive that will be attested:

```sh
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
python3 tools/release/generate_sbom.py --archive dist/luminumbra-0.3.0-source.tar.gz \
  --name luminumbra-source --version 0.3.0 --output dist/luminumbra-0.3.0-source.spdx.json
python3 -m pip install -r tools/release/requirements-sbom.txt
python3 tools/release/validate_sbom.py dist/luminumbra-0.3.0-source.spdx.json \
  --archive dist/luminumbra-0.3.0-source.tar.gz \
  --source-date-epoch "$SOURCE_DATE_EPOCH" \
  --package-name luminumbra-source --package-version 0.3.0
```

The release workflow uses the exact signed tag's commit committer timestamp as
`SOURCE_DATE_EPOCH`. This is a reproducible timestamp convention, disclosed in
the document's creation comment, rather than a claim about the build wall clock.
For other uses, `--created YYYY-MM-DDThh:mm:ssZ` supplies an explicit UTC creation
time and overrides the environment; absent either input, the tool uses current
UTC. Invalid timestamps fail. Identical inputs and timestamps produce identical
JSON. The namespace includes the document name and SHA-256 of canonical JSON
(sorted keys, compact separators, ASCII escaping), excluding only the namespace
itself, so changes to file bytes, names, version, creation metadata, or profile
receive a new identity.

Each regular file has SHA-1 and SHA-256. The package verification code is SHA-1
of the concatenated, sorted lowercase file SHA-1 strings, without separators;
duplicate file contents contribute once per file. The sidecar is outside the
package, so no files are excluded. File paths retain the source archive prefix.
Directories contribute no file record. Links (including staged Windows junctions
and other reparse entries), special/sparse files, duplicate
archive names, traversal, backslashes, colons, and control characters fail rather
than being silently omitted or followed. Tar and compressed tar are supported; ZIP is not supported
by the source archive validator. Git submodule contents are not materialized by
`git archive` and are outside a source archive inventory.

`--root` inventories a staged directory and requires output outside that
directory. `--tracked --root` requires the repository's worktree root, inventories
tracked **checkout bytes**, rejects links/gitlinks and conflicts, and allows an
untracked sidecar. Subdirectories, Git metadata directories, and bare repositories
are refused. The root check uses Git's worktree status and relative prefix, so
MSYS Git and native Windows Python need not share an absolute path spelling.
This is not the source-release path: Git text normalization and export attributes
can make checkout files differ from the archive. The binary package jobs retain
their staged-directory inventory and pass `--package-file` with the released archive.
This adds the archive basename and SHA-256 to the SPDX package. Binary validation uses
`validate_sbom.py SBOM --package PACKAGE --package-name NAME --package-version VERSION`:
it checks canonical JSON, the pinned schema, inventory semantics, a non-empty inventory,
the caller's expected name and version, and exactly one package SHA-256 matching the
downloaded archive. Exact binary archive membership is outside this validation gate.

The validator combines the [pinned official schema](spdx/README.md) with checks
for this tool's single-package profile: timestamps, SHA-1/SHA-256, unique IDs and
paths, complete `DESCRIBES`/`CONTAINS` relationships, package verification code,
content-derived namespace, and exact archive members and checksums. The required
`--source-date-epoch` supplies the tagged commit's committer timestamp. The validator
rejects any inventory that differs from the byte-stable regeneration for that epoch
and the archive, including altered creation metadata or extra fields. The required
`--package-name` and `--package-version` are supplied independently of the inventory:
the release workflow and the release verifier derive them from the tag (`luminumbra-source`
and the tag without its leading `v`). The validator regenerates from those values, never from the
document, and fails with a message naming the field when the package name, package version or
document name differs, so a coordinated rewrite of name, version, document name and namespace
cannot pass. It also requires canonical JSON bytes, including key order,
whitespace and the final newline. It is not a
general-purpose validator for every SPDX document shape. Its pinned Python
dependencies are release tooling only. These test commands do not download anything:

```sh
python3 tools/release/test_sbom.py         # Python standard library and Git
python3 tools/release/test_sbom_schema.py  # requires requirements-sbom.txt
python3 tools/release/test_source_release_rehearsal.py  # requires requirements-sbom.txt
python3 tools/release/test_validate_package.py  # archive publication policy
```

The tooling requires Python 3.10 or newer. Git fixture tests create temporary
repositories and remove inherited Git location overrides before running them.
The source release rehearsal archives the real repository HEAD with the verifier's
pinned Git arguments, checks package policy, generates twice and compares bytes,
then checks rejection of corrupted inventories. It uses temporary files and no network.

The exact Python package pins are in `requirements-sbom.txt`. Their published
distribution metadata identifies these upstream projects and MIT licenses:

| Package | Version | Upstream |
| --- | --- | --- |
| jsonschema | 4.23.0 | [python-jsonschema/jsonschema](https://github.com/python-jsonschema/jsonschema) |
| attrs | 24.2.0 | [python-attrs/attrs](https://github.com/python-attrs/attrs) |
| jsonschema-specifications | 2023.12.1 | [python-jsonschema/jsonschema-specifications](https://github.com/python-jsonschema/jsonschema-specifications) |
| referencing | 0.35.1 | [python-jsonschema/referencing](https://github.com/python-jsonschema/referencing) |
| rpds-py | 0.20.0 | [crate-py/rpds](https://github.com/crate-py/rpds) |

These packages are installed in the release validator environment; they are not
vendored into the game or shipped as runtime requirements.

The requirements follow SPDX 2.3
[creation information](https://spdx.github.io/spdx-spec/v2.3/document-creation-information/),
[file information](https://spdx.github.io/spdx-spec/v2.3/file-information/), and
[package verification](https://spdx.github.io/spdx-spec/v2.3/package-information/#79-package-verification-code-field).

## Publication gate record

**Before 1.0.0 the full Windows release run is not required** (owner decision,
2026-12-23). A `0.x` candidate or final whose tagged tree has neither a gate record nor
native verdicts is cut on the other checks alone: the tag commit is on `main`, release
notes are committed, and every required CI check passed. The release workflow still
builds and packages Windows on a hosted runner. If a `0.x` tag has either file, both are
validated in full. From `1.0.0`, candidates included, everything below is mandatory.
A `0.x` promotion does not start `release-records.yml`; a manual dispatch still can.

The release sequence starts with six pre-publication gates plus the
[server determinism gate](../../docs/v1-release-candidate-process.md) for
`1.x` candidates and finals. The remaining steps are draft release
creation and any enabled uploads, publication, then independent download
verification after publication. Manual tag pushes require owner review of the
gate record's referenced evidence and manual publication. Automatic cuts use
the gate validation and publication path described below.

Before tagging `vX.Y.Z`, qualify the final source revision and record each of the
six pre-publication gates below in `docs/release-gates/vX.Y.Z.json`. Use schema
version 1, the unprefixed release version, the full 40-hex qualified source commit,
and the exact gate IDs in this order. For example, this **pending template refuses
publication**; replace each status and evidence only after that gate succeeds:

```json
{
  "schema_version": 1,
  "version": "X.Y.Z",
  "qualified_commit": "<full 40-hex qualified source commit>",
  "gates": [
    {"id": "required-ci-strict-promotion", "status": "pending", "evidence": ""},
    {"id": "final-revision-native-manual", "status": "pending", "evidence": ""},
    {"id": "ucrt64-120-second-guard", "status": "pending", "evidence": ""},
    {"id": "server-load-qualification", "status": "pending", "evidence": ""},
    {"id": "paired-performance-gates", "status": "pending", "evidence": ""},
    {"id": "owner-native-windows-smoke", "status": "pending", "evidence": ""}
  ]
}
```

For `1.x`, append `cross-platform-determinism` after the six entries above.
Use the same pending shape in templates. A completed entry carries the
four checked bundles in its `evidence` array. The records workflow captures
and compares them before assembly and attests them with the record.

The six common IDs follow the pre-publication requirements in the
[acceptance tag gate](../../docs/v0.3-acceptance.md#remaining-release-gates-and-limits).
Evidence must identify the results and coverage for the qualified revision, including
the applicable native/manual results, the unchanged 120-second UCRT64 guard,
server-load qualification, both performance gates,
and the automated native Windows client/save/reload smoke. Set each
status to exactly `passed`. Each of these six gates requires an
evidence string of exactly two whitespace-separated fields: the full
`qualified_commit` SHA and a concrete record URL. The SHA comparison ignores
hex case. Supported URLs are:

- `https://github.com/OWNER/REPO/actions/runs/RUN_ID`, optionally followed by
  `/artifacts/ARTIFACT_ID`;
- `https://github.com/OWNER/REPO/issues/ISSUE_NUMBER#issuecomment-COMMENT_ID`.

All numeric URL IDs must be positive decimal integers. For example, use
`<full-qualified-sha> https://github.com/OWNER/REPO/actions/runs/123456` after
replacing the SHA and location with the actual result. Bare issue references,
generic issue URLs, placeholder text, abbreviated or different SHAs, local paths
and extra fields refuse draft creation. These offline evidence-syntax checks are
a fail-closed precondition; they do not fetch URLs or inspect record contents.
Before CUT-RC or CUT-FINAL, the gate validator requires the exact regular file
`docs/release-notes-<tag>.md` (including the tag's `v` prefix) in the candidate
commit. Add it to the qualified source commit before producing release records:
the record-only commit cannot change qualified source content. An untracked file,
a symlink, empty notes, invalid UTF-8, or more than 125,000 Unicode characters
refuses qualification. Missing-file diagnostics name the exact path to add.

`release_notes.py` also checks the exact body immediately before release creation.
The fallback for generated notes captures the body through the generate-notes API,
validates it, then uses `--notes-file`; it never passes `--generate-notes` directly
to release creation. Oversized bodies fail with the actual count and the limit,
before a draft is created. Shorten curated notes before retrying; changing main
cannot repair the contents of an already-cut tag.

The workflow creates a **draft** GitHub release with `gh release create --draft`
on both the notes-file and generated-notes paths. For manual tag pushes, the repository
owner must review every gate record's referenced evidence, verify that it exists
and substantiates the qualification results and coverage on the qualified revision,
and manually publish the draft. That evidence review and manual publication are
the approval gate; passing syntax checks does not establish qualification or owner
approval. Keep evidence available for review, including archiving expiring CI
artifacts. Pending native coverage stays pending.

Gate 6 uses the [automated native Windows smoke](#automated-native-windows-smoke-gate-6)
record described below.

Commit the completed record after qualification. The qualified commit must be an
ancestor of (or equal to) the tagged commit, and both commits must lie on `main`'s
first-parent history; their tree difference may contain only
that version's record and direct JSON files in its native verdict directory.
Any other source, data, configuration or workflow change
requires qualification again. The validator reads the committed blob, ignoring local
record edits. It refuses absent records, links, records larger than 64 KiB, malformed
JSON, duplicate JSON keys, wrong types or versions, extra fields, and missing,
duplicate, unknown or reordered gates. No v0.3.0 record is supplied while its gates
remain pending.

The record reaches `main` through the normal promotion with strict required CI. Choose
a first-parent `main` commit whose difference from the qualified first-parent revision
contains only the record and that version's native verdict JSON files, wait for all
required checks on that exact commit, then
create its signed annotated `vX.Y.Z` tag. The release
workflow retains identity and public-tree checks, fetches `main` explicitly, and
requires both commits on `origin/main`'s first-parent history before creating any
archive. The history scan refuses more than 100,000 commits; a second-parent branch
commit cannot substitute for the promotion merge. It reads effective
`required_status_checks` rules for `main`, requires strict promotion and at least
one readable ruleset context, and also fetches `repos/OWNER/NAME/branches/main`
for classic branch protection. When `protected` is true, `protection.enabled` is
true and `protection.required_status_checks.enforcement_level` is not `off`,
classic `contexts` and `checks` are merged with the ruleset requirements.
Each rule's optional `integration_id` and each classic check's `app_id` pin the
context to a GitHub App when the ID is a positive integer. Null or absent IDs are
unpinned; classic `app_id: -1` also allows any app and is normalized to unpinned.
Booleans, non-integers, zero and other negative IDs are refused; ruleset
`integration_id: -1` is also refused.
Legacy classic contexts absent from `checks` are unpinned; a same-named legacy
context does not erase a check's app binding. Malformed bindings refuse draft
creation. Distinct bindings for the same context are all required. Disabled classic
protection or enforcement `off` adds no contexts, including when `protected` is
true because of rulesets alone. The branch response must have boolean `protected`;
while protected it must also have boolean `protection.enabled` and a
`required_status_checks` object with a valid `enforcement_level` (`off`, `non_admins`
or `everyone`), string `contexts` array and `checks` array containing contexts with
optional app IDs. Missing or malformed required fields fail closed even when
classic checks are disabled.
An unprotected branch adds no classic requirements; the strict ruleset requirement
still applies. Check-run and commit-status pages must both be complete. For each
required context, the highest check-run ID, considering only runs whose `app.id`
matches a pinned binding, must be `completed` with conclusion `success` if present.
The highest commit-status ID for the same context must have state `success` if
present, regardless of its creator. Selection is independent of response order;
older failures superseded by newer successes do not block publication. When both
APIs report the context, both latest results must succeed. An unpinned context
can pass with a successful status alone or a successful check run alone; neither
result being present refuses publication. Neutral, skipped, pending or failed
results refuse publication, including a failing rerun after an older success.
An unpinned context retains latest-by-name check-run selection across apps.
A successful run from another app cannot replace a failed or missing pinned run.
Commit-status creator IDs identify users rather than GitHub Apps, so statuses
cannot establish an app binding: pinned contexts require a matching successful
check run even when a successful status exists. A latest failing same-named
status from any creator still blocks a pinned context.
API failures also refuse publication. The source job grants `checks: read` for check
runs and `statuses: read` for commit statuses; the rules endpoint uses repository
metadata access. The branch endpoint needs only `contents: read`, already covered
by the source job's `contents: write`. Other permissions are unchanged.

To evaluate captured API responses offline (Python standard library and Git):

```sh
python3 -I -B tools/release/validate_release_gates.py \
  --repository OWNER/NAME --repository-id ID --version X.Y.Z \
  --tag-commit <40-hex tagged commit> --rules main-rules.json \
  --branch main-branch.json --checks check-pages.json --statuses status-pages.json \
  --verdicts docs/release-gates/verdicts/vX.Y.Z
python3 -I -B tools/release/test_validate_release_gates.py
```

`main-rules.json` is the concatenated HTTP headers and JSON arrays from
`gh api --include --paginate "repos/OWNER/NAME/rules/branches/main?per_page=100"`.
Headers are required because this endpoint's arrays have no total count. The
validator requires HTTP 200, a complete `Link` chain with consecutive page numbers
and a stable endpoint and final page count, at most 100 rules per page, full
nonfinal pages, and unique `(ruleset_id, type)` identities across pages. Missing,
extra, repeated or inconsistent pages refuse publication, including a missing
final page after exactly 100 rules. A full final page without a next link is valid.
Bare arrays cannot establish pagination completeness and are refused by the CLI.
The required `--repository OWNER/NAME` and `--repository-id ID` bind every rules,
status and check-run `Link` URL, including links on the first page, to
`https://api.github.com` and the expected repository and endpoint. Named
`/repos/OWNER/NAME/` URLs compare owner and repository names case-insensitively;
canonical `/repositories/ID/` URLs must match the trusted positive decimal ID.
Endpoint suffixes must match exactly. Mixed forms are allowed within or across
pages only when each link matches the expected repository and endpoint. The
workflow supplies `${GITHUB_REPOSITORY}` and `${{ github.repository_id }}`;
offline callers must obtain both identities from a trusted source, independently
of the captured links. A response without links has no request URL to inspect;
capture it from the documented endpoint in that repository. HTTP page parsing
scans whitespace and header separators by position in the original input,
without repeatedly copying the remaining response (issue #364). A regression
counts substring characters copied over a many-page capture and bounds that
volume to twice the input length, without timing assertions.
`main-branch.json` is the single JSON object from
`gh api "repos/OWNER/NAME/branches/main"`. The `--branch` file is required, even
when classic protection is disabled; an absent, unreadable or malformed response
cannot establish that no classic contexts are required. It must be a file because
stdin is reserved for check-run pages.
`status-pages.json` is the concatenated HTTP headers and JSON arrays from
`gh api --include --paginate "repos/OWNER/NAME/commits/COMMIT/statuses?per_page=100"`,
where `COMMIT` is the full tagged commit SHA. The same HTTP 200 and complete link
chain checks apply, with at most 100 statuses per page and unique positive status
IDs across all pages. Status links must stay on the tagged commit's statuses
endpoint. Bare arrays and incomplete pagination refuse publication. `--statuses`
is required, including a captured HTTP 200 empty array when there are no statuses;
omitting statuses cannot establish that no failing status exists. The workflow
refuses publication on any API command failure, including after partial output.
`check-pages.json` is the stream of concatenated HTTP headers and JSON page objects from `gh api --include --paginate
repos/OWNER/NAME/commits/COMMIT/check-runs?filter=all&per_page=100` (quote the endpoint
in a shell). HTTP 200 and the same complete, repository-bound link chain are
required; links must retain the tagged commit's check-runs endpoint and `filter=all`.
Bare JSON objects or arrays are refused by the CLI. The validator
accepts check pages on stdin by default and bounds input
before decoding JSON: 1 MiB each for rules and branch protection and 16 MiB each
for check and status pages, with at most 32 nested containers in any input.
An unreadable, malformed, oversized or incomplete
response fails closed. The checkout must match
the tagged commit and have an up-to-date `origin/main` reference.

After these prerequisites the workflow builds and attests the source artifacts and
attaches them to the draft. Attestations are created before release creation and
do not require a published release. If binary releases are separately enabled,
their attestations also precede upload, and the later `gh release upload TAG`
uses `GH_REPO` to select the repository and an authenticated token with
`contents: write` to address the draft by tag. Immediately before upload it runs
`gh release view "$GITHUB_REF_NAME" --json isDraft` with `GH_REPO` set and requires
`isDraft` to be true. A query failure or any other result blocks upload, including
asset replacement on a rerun after publication. All uploads must finish before
publication. On manual tag pushes the owner reviews the referenced evidence and
manually publishes the draft; `release.yml` itself never publishes. For automatic
cuts, the publication job of the release-cut workflow does (see below).
Independent release-download verification is a **post-publication** step using
the automatic `Verify published release` workflow described below, or by running
`verify_release.py` independently. Neither publication nor download verification
is a pre-publication record entry. Keep the download verification report as
evidence after publication; do not declare it passed in advance. The verifier
refuses drafts and requires the published prerelease flag to match the tag.

## Download signatures

`release_signing.py` signs one checksum manifest for all release files, and
`authenticode.py` signs the two Windows programs. `release.yml` runs both and verifies
the result before it uploads anything. Without a key, download signing does nothing
before 1.0.0 and fails from 1.0.0. Without a certificate or trusted publisher, the Windows
programs stay unsigned for every version and the release page says so. Setup, rotation and player instructions are in
[`docs/release-signing.md`](../../docs/release-signing.md).

## Independent verification

The `Verify published release` workflow (`verify-release.yml`) starts when
`Release cut` completes successfully. A read-only hosted resolve job first checks
that its `publish` job succeeded; scheduled NOOP cuts never occupy the Windows
runner. It selects the single non-draft release published at or after that cut's
start time, and resolves the expected commit from a successful `release.yml` run
for its tag (dispatch or tag push). No matching publication is a NOOP; ambiguous,
malformed or failed lookups fail the workflow. Release enumeration is bounded at
200 entries; a saturated lookup fails rather than assuming an incomplete match
is unique.

Manual `workflow_dispatch` accepts a required `tag` and optional `expected_commit`
(40 lowercase hex). When omitted, the commit comes from the successful release
run; if none exists, the operator must pass `expected_commit`. Verification runs
on the self-hosted Windows runner from trusted refs only: manual dispatches use
`main` or `devel`, and automatic runs require a successful same-repository cut on
the default branch. Trusted workflow code is checked out separately from the
committed verdicts extracted at the expected commit. The workflow installs the
pinned SBOM validator dependencies and always verifies in the strict default mode:
it never passes `--source-only`, so a release without both binary packages fails.

The workflow file must also exist on `main` before `workflow_run` and manual
dispatch can fire. Its `verify-release-<tag>` artifact retains `verify-report.json`
for 90 days, including failed checks; the run summary records the overall result.
A tag with no committed native verdicts (for example one cut before native records
existed) does not abort extraction: the verifier records a failed `native-verdicts`
check and still completes the remaining checks and the report.
Issue #119 remains open until the **v0.3.2 published download** passes verification;
merging the automation alone does not satisfy that acceptance requirement.

`verify_release.py` checks a published release in a fresh directory independently
of the release runner, automatically or on an operator machine. It requires the tag
to be annotated, to point at the expected commit, and to be GitHub-verified; the release must not be a
draft, must be a prerelease exactly when the tag is `vX.Y.Z-rc.N`, and must contain
exactly the source files and, by default, both binary packages described below.
It downloads those assets, checks `SHA256SUMS`, regenerates the archive
with `git archive` and deterministic gzip, runs the package and SBOM validators, and
verifies the provenance and SBOM attestations with `gh attestation verify --source-digest
<commit>`. The certificate's `buildSignerURI` must equal
`https://github.com/<repo>/.github/workflows/release.yml@refs/tags/<tag>` exactly, its
`sourceRepositoryDigest` must equal the expected commit, and `buildSignerDigest` must
equal it when present. Malformed responses are reported as FAIL checks.

The default mode requires binary packages and matches the release workflow, whose
binary jobs always run. Project policy requires Windows and Linux
binaries for every release, so use this strict default for every release. For each
of Linux and Windows the release must hold
the package named by CPack (`luminumbra-X.Y.Z-Linux-x86_64.tar.gz`,
`luminumbra-X.Y.Z-Windows-AMD64.zip`; the name uses the numeric `X.Y.Z` even for a
release candidate), `luminumbra-linux.spdx.json` or `luminumbra-windows.spdx.json`, and
`SHA256SUMS-linux` or `SHA256SUMS-windows`. A missing or misnamed package, a package
or SPDX sidecar that is not listed exactly once in its platform checksum file,
a checksum mismatch, an entry that is not a
release asset, a package that `validate_package.py` refuses, or a missing or foreign
provenance attestation is a FAIL, never a skip. Each package also needs a verified SPDX
SBOM attestation, and its attested predicate must equal the downloaded SPDX sidecar, so a
replaced sidecar with a rewritten checksum file fails. The per-platform
`binary-linux-sbom-validation` and `binary-windows-sbom-validation` checks validate
each sidecar's schema and semantics, require the corresponding `luminumbra-linux` or
`luminumbra-windows` package name and the tag version, and bind its package filename
and SHA-256 to the downloaded package. Missing package or SPDX assets fail these checks.
Pass `--verdicts DIR` with the native
`luminumbra.verdict.v1` files written by the engine's capture runs; see below.

Before a package is attested or uploaded, each binary job in `release.yml` runs
`check_binary_identity.py` against the staged install tree. It launches the installed
`luminumbra_client_app` and `luminumbra_server_app` with `--version-json` and `--version`
and fails unless both report the tag's version (exactly, or with `+<commit>` appended;
a `-dev` build never matches) and a `git_sha` that is a prefix of the tag's commit, and
agree with each other. Each invocation's output is read with a 64 KiB cap and the
timeout as a deadline; a binary that prints more, or hangs, is killed and reaped at once.
A missing binary, a failed launch or a mismatch stops that job,
so `publish-binaries` never runs.

Binary packages install `bin/`, `data/`, `res/` and `worlds/` beneath the same
package root. This lets both the client and headless server discover resources
from ancestors of their executable directories, including when launched from
another working directory. The committed `data/audio/*.bank.json` metadata is
included; `res/audio` and capture directories are excluded. For issue #1550,
`validate_package.py` checks both TGZ and ZIP archive metadata before publication:
every packaged client and server must have all runtime sentinels as regular files
under one ancestor inside the archive. The validator reads the sentinel paths
from `RuntimeRoot.cpp` and refuses disagreement between automatic and explicit
root discovery. Version identity checks alone do not resolve resources. No
existing cheap startup mode resolves resources and exits without a window or
simulation, so this gate uses archive inspection; extracted native startup
qualification remains pending.

With `--release` the validator also requires every file of each pack marked
`"release": true` in `config/game-asset-packs.json` (today the `sounds` pack), so a
release package without the recordings is refused. The release workflow passes it,
together with `acquire.py --release` and `-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON`; the
other pipelines do not. Audio files are accepted only inside `game-assets/sounds/`.

Use `--source-only` only to inspect a historical source-only release or a manual tag-push
draft that lacks binaries; no workflow passes it. This explicit mode requires exactly the
source archive, source SPDX file and `SHA256SUMS`, with the same source checksum,
package and attestation checks. Any binary package, platform SPDX file, platform
checksum file or other unexpected asset fails verification, including partial
binary uploads. Unknown assets fail in both modes.

```sh
python3 tools/release/verify_release.py --repo OWNER/NAME --tag vX.Y.Z \
  --expected-commit <40-hex commit> --out verify-out \
  --python /path/to/sbom-venv/bin/python --verdicts docs/release-gates/verdicts/vX.Y.Z
python3 tools/release/verify_release.py ... --dry-run-plan   # print commands only
python3 tools/release/verify_release.py ... --source-only    # historical source-only release
python3 tools/release/test_verify_release.py                 # offline, fake runner
```

The verifier reads `docs/release-gates/v<version>.json` from the expected tag commit
in `--source-root` (the checkout containing the script by default), validates the
record with `validate_release_gates.validate_record`, and automatically accepts native
verdicts from its `qualified_commit` as well as the tag commit. The checkout's current
files cannot override that committed record. No `--qualified-commit` option is needed;
if supplied, it must match the record. A missing, unreadable, pending-template or
invalid record fails `native-verdicts` even when the option is supplied or the verdict
matches the tag commit. The diagnostic names the record path.

The verifier reads the supplied and the tagged verdict files one at a time, so it never
holds every verdict payload at once. It compares each supplied file to its tagged blob,
then re-lists the supplied directory and refuses a changed set of `.json` names (a file
added, removed or renamed while it was being read).

The `--python` interpreter must have the pinned schema dependencies from
`requirements-sbom.txt` installed. Before validating the source inventory, the verifier
looks up the expected commit's committer epoch in `--source-root` with replacement
objects disabled and supplies it to the validator's reproduction check. A failed lookup
or invalid epoch fails `sbom-validation`. The script exits 0 only when every check passes and
writes `verify-report.json` with the SHA-256 of each asset. The script refuses, before any
network work, an `--out` directory where `verify-report.json` already exists, including as
a symlink; use a fresh or empty directory.

## Release versions, native verdicts and the v0.3.2 record

Both scripts accept exactly these version forms: `X.Y.Z` for a final release and
`X.Y.Z-rc.N` (positive `N`, no leading zeros) for a release candidate, each tagged
`v` plus the version. `X.Y.Z-dev` is the form of the root `VERSION` file between
releases; it is refused as a release version, as are build metadata and every other
pre-release label. A release candidate's gate record is
`docs/release-gates/vX.Y.Z-rc.N.json` and its version field is `X.Y.Z-rc.N`.

`validate_release_gates.py` and `verify_release.py` both require native verdict files
through `--verdicts DIR`. The directory must be a real directory, not a symlink.
Every `*.json` file in the directory must be a regular file with
schema `luminumbra.verdict.v1`, `"verdict": "pass"`, every check `pass`, at least one frame,
`engine_version` equal to the release version, and a `git_sha` that is a prefix of the tagged
commit or of the qualified commit. A missing option, an unreadable or empty directory, or one
file that fails, is `unmeasured`, or belongs to another build blocks the release. The
release workflow reads `docs/release-gates/verdicts/v<version>/` from the tagged tree,
including the full `-rc.N` suffix for release candidates. Commit the unmodified engine
reports through a reviewed PR alongside the gate record. A review is not provenance:
every record and verdict also needs a verified attestation (see "Native record
attestations"). Gate records remain at `docs/release-gates/v<version>.json`.
The external verifier reads the direct JSON children of that directory from
`--expected-commit` using Git with replacement objects disabled. It refuses unless
the supplied directory has exactly the same JSON names and byte-identical contents,
then validates the tagged bytes. Missing files, extra files, changed contents,
symlink blobs and unreadable tagged verdicts fail `native-verdicts`.

Reports must use mode `timelapse` or `survey`, a non-negative integer `rules_revision`,
an integer `frames` in [1, 10000], and a `frame_records` array with exactly `frames`
entries. Each record has exactly `simulation_tick` (uint64 integer),
`sun_elevation_degrees` ([-90, 90]), `moon_illumination`, `cloud_coverage`,
`storm_intensity`, `rain_intensity`, `wind_strength`, `weather_intensity` (all [0, 1]),
`wind_direction_degrees` ([-360, 360]), `mean_display_luma` ([0, 255]),
`ground_band_luma` and `sky_band_luma` (null or a finite number in [0, 255]),
`horizon_row_step_excess` and `horizon_bright_band_excess` (null or finite numbers),
`horizon_band_unsupported` (boolean; true when the capture dimensions are outside what the
horizon band audit can measure, in which case `horizon_glow`, `horizon_row_step_excess`
and `horizon_bright_band_excess` must be null), `horizon_band_unjudged` (boolean; true for
supported night captures where at least one horizon helper could not judge),
`horizon_glow`, `water_mesh_horizon`, `frame_health` (string of at most 512 characters),
`frame_health_flags`, `analysis_width`, `analysis_height`, `edge_black` and `bright_specks`.
The flags object has exactly the boolean fields `anomalous`, `likely_black_frame`,
`likely_unlit`, `likely_blown`, `likely_edge_black_wedge` and `likely_bright_specks`.
Numeric fields require finite JSON numbers; booleans are refused. Timelapse ticks
must strictly increase; survey ticks need not. Reports are bounded to 67 MiB,
matching the critique reader's counted native writer budget and serialization reserve.

`horizon_glow` is null or has exactly boolean `judged`, three finite `excess_rgb`
values, finite `excess_luma`, non-negative finite `chroma_ratio`, and finite
`peak_column_fraction` in [0, 1]. `water_mesh_horizon` is null or has exactly uint64
counts `above_horizon_triangles`, `tilted_above_horizon_triangles`,
`near_vertical_triangles`, `triangles` and `unaudited_chunks`. Tilted counts cannot
exceed above-horizon counts; above-horizon and near-vertical counts cannot exceed
triangles. Analysis dimensions are non-negative int32 values, both zero or both
positive. `edge_black` has exactly `pixels`, `fraction`, four-coordinate `bbox`,
`ring_luma`, and boolean `touches` (`left`, `right`, `top`, `bottom`). `bright_specks`
has exactly `count`, `per_megapixel`, `brightest_luma`, uint64 `precipitation_particles`,
and boolean `evaluated`. Counts, rates, bounds, touches, evaluation and derived
flags must agree with the dimensions, metrics, rendered weather and live particles.

Checks have exactly `id`, `measured`, `limit`, `status` and string `detail`, with
non-empty unique string IDs, plus these check-specific fields:

| Check | Additional fields |
| --- | --- |
| `twilight_cliff` | `weather_pin`, `weather_eligible`, `ground_band_ratio`, `ground_band_below_limit`, `sky_band_ratio`, `sky_band_below_limit`, `failed_layers`, `passages` |
| `clear_moon_night_underexposed` | `sky_band_min_luma`, `ground_band_min_luma` |
| `predawn_glow` | `achromatic_frames`, `max_chroma_ratio`, `first_flagged_frame` |
| `night_horizon_row_step` | `bright_band_max_excess` |
| `night_horizon_bright_band` | none |
| `water_above_horizon` | `max_above_horizon_triangles` |

Every report requires `weather_pin` equal to `clear` or `none`; in timelapse mode
it must match the twilight check's pin. Timelapse requires `twilight_cliff`,
`clear_moon_night_underexposed`, `weather_churn`, `frame_health`, `edge_black_wedge`
and `bright_specks`; survey requires the last three. The five band/water checks
are emitted only in timelapse mode when their inputs occur in a frame record:
a non-null `horizon_glow` requires `predawn_glow`; a non-null
`horizon_row_step_excess` OR `horizon_bright_band_excess` supplies the shared input
family and requires BOTH `night_horizon_row_step` and `night_horizon_bright_band`.
Either coverage flag (`horizon_band_unsupported` or `horizon_band_unjudged`) also
requires all three horizon checks. `water_mesh_horizon` requires both `water_above_horizon`
and `water_near_vertical`. Missing conditional checks and checks without inputs
are refused. Survey does not emit these five checks even when records carry inputs.
Each horizon measurement drives its own check independently, including the bright-band
maximum reported as the row-step check's `bright_band_max_excess` diagnostic.
A night frame without a sample counts as unsampled for that check (glow: no judged
glow; row step: no row-step excess; bright band: no bright-band excess). A check
with an unsampled night frame is `unmeasured` unless a measured excess already fails
it. A frame carrying just one of the row-step/bright-band pair therefore leaves the
other check unmeasured, unless that other check has a measured failure.

The two coverage flags are mutually exclusive. `horizon_band_unjudged` is set only
when dimensions are supported, sun elevation is below -18 degrees, and at least
one helper did not judge; any judged helper's measurements are retained. An
unjudged daylight capture is never flagged by the producer. An unsupported night
capture has no measurements and cannot pass any horizon check. Daylight frames
supply inputs without contributing night samples: an unsupported daylight frame
still owes the checks, and fully sampled clean night frames can pass them.

**Schema compatibility.** The schema remains `luminumbra.verdict.v1`.
`CaptureVerdict.cpp` first appeared after tag v0.3.0; no release tag contains this
schema, and v0.3.2 is its first intended release (in preparation). Its only readers
are the in-repository release validator and time-lapse critique tools, updated
together with the producer. Release qualification binds every verdict to the
release `engine_version` and `git_sha`, so another build's verdict cannot qualify.
Strict exact frame keys signal stale files: records missing either coverage flag
or both are refused with `predates` followed by the missing names in the order
`horizon_band_unsupported`, `horizon_band_unjudged`, and the instruction
“cannot qualify a release; recapture it with the release engine”. Other key
mismatches retain the exact-key-set refusal.

Each status must be `pass` and its measured values must pass the engine's fixed
limits: twilight ratio >= 0.40; moon luma in [0, 255] and >= 35.0; frame health
and defect checks count flagged eligible frames and require zero. Predawn glow
requires maximum judged night excess <= 2.0; night horizon row step requires
maximum night excess <= 0.75 (night means sun < -18). Both water checks require
zero defective triangles. Unaudited water chunks prevent a water pass; a measured
defect still fails. Sky/ground twilight ratios and moon minima are diagnostics;
layer failures alone do not change the whole-frame status. Twilight passages
include `sky_band_ratio` alongside `ground_band_ratio`; `failed_layers` is ordered
`whole_frame`, `ground_band`, `sky_band`, retaining only measured failing layers.
Churn measured and limit objects have exactly `wind_strength`,
`wind_direction_degrees`, `cloud_coverage`, `weather_intensity`, with limits
1.0, 90.0, 0.5, 1.0 respectively. Each measured quantity has exactly finite
non-negative `p90` and integer `exceedances` in [0, frames-1]. Churn fails if any
quantity has `p90` above its limit and at least three exceedances. Null measurements
cannot pass. Every reported limit must equal the corresponding engine constant.
The validator recomputes twilight, clear moon-night luma and weather churn from
`frame_records` with the engine's math, including twilight passage splitting,
crossing interpolation, weather eligibility, sky/ground diagnostics, moon band minima,
and all five conditional band/water checks. Reported
measurements and twilight passage fields must match those recomputed values.
Floating measurements use `math.isclose` with both relative and absolute tolerance
`1e-9`, solely to allow decimal rounding of the engine's round-trip doubles.
Integers, booleans, strings and nulls match exactly by type. Statuses are derived
from the exact recomputed values: every check must recompute to `pass`. A report
whose values differ beyond that tolerance or whose statuses differ is refused.

**Moonlit ground and sky.** Keep the 35-luma floor on the darkest eligible
whole frame. In the clear-moon capture with 1.5× uniform sky gain, the
minimum sky-band luma was 39.4, the minimum frame mean was 27.5 and the
ground band fell to 25.4. A sky-only floor of 35 would accept that exposure.
The original underexposed capture in
`test/rendering/fixtures/underexposed_moon.json` must still fail at 23.09.

The complementary check for overlighting is
`FarWorldFogGl.ProductionMoonlitGroundIsDimAndKeepsMaterialChroma`.
Under a full moon, lit soil, grass and the 12% and 30% diffuse cards must
stay at or below half their own daylight luma at +24° sun. The directional
key controls the brightest surfaces while ambient fill keeps shadows readable.
Diffuse sky light fades out at the horizon to preserve the seam. In the
97-frame clear `timelapse`, inspect frames 30–66 for this balance, including
the high moon at frame 48.

`docs/release-gates/v0.3.2.json` starts as a pending template, not a qualified record: every gate
is `pending`, evidence is empty and `qualified_commit` is `null`, so `validate_record` refuses it.
Release records replace it with the completed record described above. The tag may change nothing
outside the record, so repository tests must accept both the template and the qualified record.

## Automatic release cut

`Release cut` runs every six hours at minute 23 and supports `workflow_dispatch`.
Dispatch defaults to `dry_run: true`; set it to false to cut. Scheduled runs
always cut when eligible. GitHub runs the schedule and dispatch from the default
branch (`main`); the trusted decision scripts are checked out from `devel`.

### One-time rollout

Each decide branch prints its action and reason to the run log, along with the
last 30 lines of the main gate validator output; the full output remains in the
step summary. If all other prerequisites pass and required CI is queued,
in progress, pending, or absent on the candidate head, the decision is NOOP with
`waiting for CI on <sha>`. Completed failures, malformed API data and failed
non-CI gates remain failures, even alongside pending checks. The validator's
`--waiting-exit-code 3` distinguishes this state for the cut workflow; other
callers retain exit 1 for every refusal. There is no polling or timeout increase;
rerun the dispatch after CI finishes, or let the next scheduled cut retry.

After the release-cut change lands on `devel`, land a separate pull request against
`main` that adds a byte-identical copy of `.github/workflows/release-cut.yml` from
`devel`. Until that bootstrap copy lands on `main`, the scheduled run does not
exist. Every subsequent promotion pull request merges `devel` into `main`, carrying
the current workflow copy automatically.

After fetching, the decide job compares the workflow captured from `origin/main`
with the checked-out `devel` copy using `release_cut.py workflow-drift`. A missing
copy or byte difference emits a warning and a step-summary entry, without failing
the job: the promotion pull request it opens brings `main` up to date. Unreadable
inputs also warn; comparison reads at most 1 MiB plus one overflow byte per file.

### Release candidates live on main

`validate_release_gates.py` accepts a tag commit and a qualified commit only on
`origin/main`'s first-parent history and checks main's ruleset, so every tag is cut
on `main`; `devel` is never tagged. Root `VERSION` is `X.Y.Z-dev` on `devel`,
`X.Y.Z-rc.N` on `main` while a candidate is in progress, and `X.Y.Z` on `main` for the
final. The release goes through these steps, each decided from captured inputs and each
idempotent:

1. `PROMOTE` (decided on `devel`): `devel` is at `X.Y.Z-dev`, the milestone is empty
   (one open milestone, no open issues, at least one closed), every check the `devel`
   ruleset (or classic branch protection) requires succeeded on the `devel` head, no other
   latest check run failed or is unfinished, the `devel` head is not already part of
   `main`, and no release pull request for `X.Y.Z` is open. The `promote` job pushes
   `release/vX.Y.Z-rc.N` (the `devel` head, a merge of `main`, then one signed commit
   setting VERSION to `X.Y.Z-rc.N`) and opens a pull request to `main` with auto-merge.
   `N` is one more than the highest existing `vX.Y.Z-rc.*` tag, or than the RC already on
   `main` when that was never tagged, and is 1 for the first. The `devel` readiness check
   uses `release_cut.py devel-ready`: a required check that was skipped,
   neutral, missing or still running is not ready, while a skipped check the ruleset does
   not require does not block. Ruleset `integration_id` and classic `checks[].app_id`
   bindings require a successful check run from that exact App; commit statuses have no
   App identity and cannot satisfy a binding. Unbound contexts retain name matching and
   successful commit-status fallback. Workflows triggered only by pull requests or merge
   groups produce no check run on a push commit. The gate derives these contexts from the
   checked-out `.github/workflows/*.yml` and allows them to be absent even when bound to an
   App. Any present result still has to succeed. The gate record and the native verdicts name the
   RC version and are committed on `main` afterwards.
   Promotion also requires self-hosted MSVC and UCRT64 proof for the head or a devel
   ancestor within three days, plus hosted `windows-2025` MSVC compilation at the
   exact head. See [Daily Windows](../../docs/windows-daily-runner.md) for evidence
   binding and candidate selection. Missing or unreadable API evidence fails closed.
2. `CUT-RC` (decided on `main`): `main` is at `X.Y.Z-rc.N`, the tag `vX.Y.Z-rc.N` does not
   exist, the milestone is empty, `main`'s own checks are ready (see
   [Main checks](#main-checks)), and `release-gates`, `native-evidence` and
   `windows-hosted` pass for
   the `main` head. The validator runs for the candidate version in `main`'s `VERSION`
   (`X.Y.Z-rc.N`) in a checkout of exactly the `main` head: the committed record
   `docs/release-gates/vX.Y.Z-rc.N.json` and the verdicts in
   `docs/release-gates/verdicts/vX.Y.Z-rc.N/` are committed on `main` through a reviewed
   pull request after the promotion lands, because the record's qualified commit must be
   a `main` commit whose tree differs from the tagged commit only by the record and the
   verdicts. Missing evidence or an API failure prevents a cut. The signed annotated tag
   is created at the `main` head, `release.yml` builds a draft, and the `publish` job
   publishes it as a prerelease.
3. `FINALIZE` (decided on `main`): `main` is at `X.Y.Z-rc.N`, `vX.Y.Z-rc.N` points at
   exactly the `main` head, that release is published (not a draft), the milestone is still
   empty, `main`'s own checks are ready and all three gates still pass at the head. Devel's VERSION must be readable and
   valid, and whether its head is already in `main` must be known. If that head is
   absent from `main` and its VERSION core equals `X.Y.Z`, finalization returns NOOP
   and waits for re-promotion as `rc.N+1`. A later devel core does not block finalization.
   The job opens a pull request to `main`
   (`release/vX.Y.Z`) that changes only VERSION, to `X.Y.Z`. The final needs its own
   record `docs/release-gates/vX.Y.Z.json` and verdicts, committed on `main` after that
   pull request lands, as in step 2.
4. `CUT-FINAL` (decided on `main`): `main` is at `X.Y.Z`, `vX.Y.Z` does not exist, the
   milestone is empty, `main`'s own checks are ready and all three gates pass at the head. The tag is cut at the `main` head
   and published as the latest release.
5. `BUMP-DEVEL` (decided on `devel`): once `vX.Y.Z` exists, the job pushes
   `release/vN-dev` (a merge of `main`, then one signed commit setting VERSION to the next
   version) and opens a pull request to `devel`. The next version is the lowest open
   milestone version above the released one; with none, nothing happens. Merging `main`
   first keeps the next promotion free of VERSION conflicts.

#### Main checks

A new tag and `FINALIZE` need `release_cut.py main-ready` to pass at the `main` head, for
every version, before and after 1.0.0 and in addition to the gates above. It applies the
`devel` readiness rules: every check `main` requires succeeded, and no other latest check
run failed or is unfinished. No pull-request-only context is excused, and a workflow run
that is still going refuses even if its current jobs are done. Missing, partial or
unreadable API data refuses, as does a head with more than 1000 workflow runs. `PROMOTE`
and `BUMP-DEVEL` do not depend on it.

Runs are left out by workflow file, event and ref together, never by check name:

- `release-cut.yml` (scheduled or dispatched on `main`): the deciding run is always in
  progress, and an earlier failed cut must not lock the release.
- `release.yml` at a release tag: the published release that `FINALIZE` requires judges it.
- `cache-cleanup.yml` (`workflow_run`) and `devel-issue-sync.yml` (scheduled or dispatched)
  on `main`: housekeeping that says nothing about the commit.

`main`'s head can stay the same for days, so a failed check of a scheduled workflow is
superseded by a newer scheduled success of the same check in the same workflow. Any other
failure is cleared by re-running it, or by promoting a fix.

Two resumptions repair a run that failed after its first irreversible step, without
repeating that step:

- `RESUME-CUT` (decided on `main`): the tag `vX.Y.Z-rc.N` (or `vX.Y.Z`) already points at
  exactly the `main` head, the release gates pass at the head, and the release list shows no
  published release for the tag (the dispatch failed after the tag push, or publication
  never finished). The milestone no longer gates it, because it cannot undo the cut.
  Red or unfinished main checks do not gate it either: the tag is already public and
  never moves, so refusing would only leave a broken release that cannot be repaired. The
  decision still reports them in its reason.
  The `cut` job never creates or moves a tag in this case: it fetches the tag, refuses
  unless it points at the decided commit, and skips dispatch if the release is already
  published. Otherwise it reuses the newest queued or active `release.yml` dispatch
  for the tag. A completed successful run is reused only when its draft still exists;
  if the draft is absent, a fresh build is dispatched. A completed run with any other
  non-empty conclusion also triggers a new dispatch; unknown status or an empty
  completed conclusion fails closed.
  The dispatch API returns the new run ID, which the `cut` job passes to `publish`;
  publication watches that exact ID even if another run appears later. An unreadable
  release list fails closed before dispatch. The decision checks `devel` before selecting a deferred
  `RESUME-CUT`: a ready promotion proceeds even after repeated release build failures,
  while a `devel` NOOP falls back to resuming the cut.
- `RESUME-PR` (decided on `devel` or `main`): the exact release branch exists with no
  pull request in any state, its tip carries exactly its own version in `VERSION` and
  contains the head the decision was made for, and no release pull request for the same
  version is open. The `promote` job creates only the pull request and enables auto-merge;
  it re-verifies the same conditions first and fails closed if the branch has vanished,
  refusing to push or recreate it.

A fix after an RC lands on `devel` as usual; the next run promotes it as
`X.Y.Z-rc.N+1` through step 1, which merges `main` into the release branch first so the
pull request has no VERSION conflict. Beyond VERSION and the release records and verdicts,
`main` never carries anything that was not promoted from `devel`. `main` is decided
first; a published RC with unpromoted same-version changes returns NOOP so the loop
can reach `devel` and promote `rc.N+1` when its gates pass. An
existing final tag prevents any further cut for that version, an RC tag that points at
another commit is never moved or repeated, and each pull request step is skipped when
its branch exists and cannot be resumed (it has, or had, a pull request, or does not
match), or a release pull request for the same version is open.

The decision tool reads the `candidate` version only for `main` (its `VERSION`); `devel`
has no candidate. In the `decide` job the validator, the committed record and the
verdict directory are consulted only for `main`. Both branches report readiness from the
check-runs API and their own required status checks. The job takes no secrets. `release.yml` verifies that the tag equals
`v` plus `VERSION` through `release_cut.py check-tag`, which accepts `X.Y.Z-rc.N` and
`X.Y.Z` and refuses `X.Y.Z-dev`; the CMake version module and the validator already
accept `-rc.N` in VERSION.

### Version pull requests

Pushes and pull requests made with the default `GITHUB_TOKEN` never start other
workflows, so required checks would not run on them. The `promote` job therefore
pushes and opens pull requests with `RELEASE_PR_TOKEN`, and holds only `contents:
read` on the workflow token. Repository auto-merge must be enabled; if it cannot
be enabled for a pull request, a warning is logged and the pull request waits for
the normal merge path. A release branch left behind by a pull request that was closed
without merging must be deleted before the same step can run again.

Configure the `release-cut` environment without a human approval requirement,
the `RELEASE_PR_TOKEN` secret (a fine-grained personal access token for this
repository only, with Contents and Pull requests read and write permission),
the `RELEASE_SIGNING_KEY` secret (an SSH private signing key registered for
GitHub signature verification), and `RELEASE_SIGNER_NAME` / `RELEASE_SIGNER_EMAIL`
variables identifying that signer. Binary packages are not optional: no repository
variable switches them off. The cut dispatches `release.yml` at the signed
tag, so the run sees the tag as its ref exactly as for a tag push. A separate `publish`
job in the release-cut workflow waits for that run and publishes the draft only
after the source job, the Linux and Windows binary package jobs and the binary package
upload job all succeeded; a skipped, cancelled or missing job leaves the draft
unpublished. RCs are prereleases and finals are marked latest.
Manual tag pushes continue to create drafts for owner publication; `release.yml` never publishes.

## Automatic release records

`release-records.yml` starts when a promotion or finalization changes `VERSION`
on main. Manual dispatch defaults to `dry_run=true`; setting it to false also
allows a records pull request. Every job explicitly requires main. Planning
qualifies the triggering commit, accepts only final or RC versions, and stops
cleanly if main has moved or a complete record already exists.

The workflow calls `windows-build.yml` for MSVC and UCRT64 evidence on the
self-hosted Windows runner. A separate capture job builds only the client at the
exact qualified commit, using the real GPU driver. All capture commands include
`--hidden-window --no-audio` and write native verdicts through `--verdict-out`.
`CAPTURE_RECIPES` in `release_records.py` is the single capture data table: the
timelapse covers a full solar day with 97 frames, daystep 1/96, initial time 0,
60 ticks per frame, clear weather and full moon through `LUMIN_MOON=1`. Survey
measures frame health. Both create and enter a default world with isolated saves.
Each client starts with an empty per-user settings folder, so a saved field of
view or graphics choice on the capture account cannot change the judged frames.
The frame count, sampling, world choice, 120-second readiness timeout and
1800-second capture deadlines remain unverified until a native dry run.

| Gate | Automated evidence source |
| --- | --- |
| `required-ci-strict-promotion` | Successful `ci.yml` push run on main at the qualified commit. |
| `final-revision-native-manual` | This release-records run after native captures pass; raw verdicts are uploaded as its artifact. |
| `ucrt64-120-second-guard` | This run's successful called `windows-build.yml` UCRT64 result for the qualified commit. |
| `server-load-qualification` | Successful `performance.yml` dispatch with `qualification_capture=true`, matching `expected_sha`, and successful qualification-capture job. |
| `paired-performance-gates` | Successful `performance.yml` push run on main at the qualified commit. |
| `owner-native-windows-smoke` | This run's successful called `native-smoke.yml` job, with output `result=pass` and a validated `luminumbra.smoke.v2` record committed as `smoke.json`. |
| `cross-platform-determinism` | For `1.x`, matching records from the Windows MSVC and UCRT64 builds and Linux GCC and Clang builds at the qualified commit. |

Assembly reports the required gates in its summary. A missing or failing smoke
record, failed reusable job or output other than `pass` prevents gate 6 evidence
and record creation. Gate evidence names the qualified commit and this Actions
run, which contains the called native-smoke job. The 120-second UCRT64
guard is the runaway horizon-preparation bound in
`test/performance/initial_world_loading_perf_test.cpp` (`kRunawayPrepLimitMs`),
which the UCRT64 lane runs in its required, non-manual suite; a successful UCRT64
result therefore exercised it. It is separate from the lane's 360-second per-test
leash in `tools/ci/ctest_shards.py`. `WiringTests` pins the bound, its gate ID and
its required-suite registration.

Qualification dispatch is idempotent: its run title identifies both capture
inputs even while queued. Assembly checks for queued or running qualification
captures up to 90 times, waiting 60 seconds between checks. Missing or late
performance evidence after that bound fails assembly; re-run the failed job after
evidence succeeds, or dispatch again on the same main commit with `dry_run=false`. A failing,
unmeasured, incomplete, stale-version or wrong-commit verdict writes no record
and opens no pull request. Diagnostics name failing files and check ids.

Assembly copies raw verdict bytes unchanged into the flat
`docs/release-gates/verdicts/v<version>/` directory and validates the record and
every evidence URL with the existing release validator. Assembly and apply require
exactly one passing `smoke.json` bound to the qualified commit, as well as the
writer-complete timelapse and survey verdicts. The smoke record uses its larger
64 MiB limit; capture verdicts retain their 16 MiB limit. A records pull request
may change only `docs/release-gates/v<version>.json` and direct verdict `*.json`
children for that version. Apply and guard refuse other paths, links, renames
and deletions. The branch starts at the qualified main commit, and publication
rechecks that main still names that commit. Signed commits use the release-cut
environment's existing signing secrets and signer variables; only publication
receives the release pull request token. Normal main merge rules apply.

If an earlier attempt pushed `release-records/v<version>` but stopped before the
pull request existed, a retry fetches that branch and reuses it only when its head
differs from the qualified commit, contains the version's gate record, and passes
the same records-only guard against the qualified commit. It then opens the pull
request, or leaves an already open one alone. A branch that fails those checks
fails the job without a pull request.

After the records pull request merges, the existing six-hourly `release-cut.yml`
schedule sees the record and verdicts at the main head and performs the release
hand-off. A records merge does not change `VERSION`, so it does not start another
records run. No release-cut trigger, required check or ruleset changes are needed.

### Native record attestations

Release gates 1 to 6 accept committed JSON whose platform and run evidence are claims
inside the same unsigned file, so a fabricated record could pass every content check.
Content validation therefore no longer decides alone: the gate record and every native
verdict file (including `smoke.json`) must also carry a verified GitHub artifact
attestation.

Producers attest what they write, with `actions/attest-build-provenance` pinned by full
SHA. The `capture` job attests the raw verdict files; the `assemble` job attests the
assembled gate record and the validated, byte-for-byte copy of `smoke.json` after
assembly succeeds. The reusable smoke job also attests its original record after
validation. The records workflow attestation on main at the qualified commit is
the provenance accepted for the committed smoke file. Git attributes preserve
record and verdict bytes on add and checkout, including Windows CRLF newlines.
All three producing jobs hold exactly `contents: read`, `id-token: write` and
`attestations: write` (assemble also keeps `actions: read`). The attestations are stored
by GitHub and fetched through `gh attestation verify`, not committed next to the records:
a committed bundle would add files the records-only guard must otherwise refuse, would
have to be created after the bytes it covers, and could be swapped with a record in the
same pull request. `tools/ci/test_workflow_policy.py` discovers every workflow job that
runs a record-producing command and refuses one that lacks the attest step, its pin, its
subject path or its permissions.

`validate_release_gates.py` refuses a record, or any verdict file, unless
`gh attestation verify <the exact bytes> --repo <repository> --signer-workflow
<repository>/.github/workflows/release-records.yml --source-ref refs/heads/main
--cert-oidc-issuer https://token.actions.githubusercontent.com --predicate-type
https://slsa.dev/provenance/v1` succeeds and the returned certificate names that workflow
on `refs/heads/main`, this repository, a source digest equal to the qualified commit, and a
statement subject whose SHA-256 is the file's digest. A native capture verdict made after
the record-only tag change may instead name the tag commit. `smoke.json` carries its
`commit` and client SHA-256 inside the attested bytes, and `validate_smoke_record` already
ties both to the qualified commit, so the attestation binds them too. A missing or
unrunnable `gh`, a timeout, a network failure, an absent attestation or an unverifiable
bundle is a named refusal, never a pass. The `release-cut.yml` decision, the release
workflow's gate step and `verify_release.py` (`native-verdicts`) all run this same check;
the verifying jobs need the built-in token and `attestations: read` or `write`. Plan also
verifies an existing record, so a record without a verified attestation is regenerated.

Records produced before this change cannot verify and must be regenerated by the
producing workflows; they are never edited or attested by hand. The records workflow
calls the smoke producer and attests the assembled smoke bytes without rewriting
them. A different accepted producing workflow must update `RECORD_PRODUCERS` in
`validate_release_gates.py` and the policy inventory with it.

## Automated native Windows smoke (gate 6)

`native_smoke.py` runs the build-tree client from the repository checkout. Use
`luminumbra_client_qa_app` for its persistence scenarios: the shipping
`luminumbra_client_app` rejects `--scenario` with exit code 6, while the existing
QA target links the persistence harness. The workflow builds that QA target and
the record names and hashes it. The QA target is available with
`BUILD_TESTING=OFF`, so this build does not configure the test suite. For example:

```powershell
python -I -B tools/release/native_smoke.py run --client build/release/bin/luminumbra_client_qa_app.exe --version 0.3.2 --commit <qualified_commit> --out smoke-out
python -I -B tools/release/native_smoke.py validate smoke-out/smoke.json --version 0.3.2 --commit <qualified_commit>
```

Native Windows smoke reports use `luminumbra.smoke.v2`. The runner and validator
require a `platform` object with `system` equal to `Windows` and nonempty `release`
and `machine` strings, each at most 256 characters. A host that cannot supply this
qualification produces a failing diagnostic report before launching the client;
the validator refuses reports with missing or invalid platform metadata, including
older smoke schemas. Offline fixtures inject Windows metadata to test the report
contract; native qualification remains pending until a Windows run succeeds.

Before launching, the runner copies the client into a private output directory,
hashing the bytes written to that copy, and stages its app-local DLL dependencies.
Every launch uses the copied client; the report records its SHA-256 and size.
Resources still come from the checkout through `--runtime-root`.

The four separate processes boot the menu, create and enter a default world and
sweep time of day, save an edited persistence scenario, and reload the same
session. Every process uses a hidden window, disabled audio, its own artifact,
crash and save directories, a hang watchdog and a timeout. Menu screenshot mode
requires UI enabled; only that process omits `--no-ui`. The remaining processes
disable UI. Reload receives a copy of the successful save-phase artifact because
the client reads edited chunk IDs from its own artifact directory. The sweep uses 97 frames, daystep 1/96, TOD 0, 60 ticks, clear weather
and `LUMIN_MOON=1`, with diagnostic capture and visual sweep environment overrides
removed. Save/load reuse the persistence session directory and must report equal
world hashes with at least one saved edited chunk ID. Clean quit requires exit
code zero and both `complete` and `jobs_drained` true in `shutdown.json`.

The default total budget is 1500 seconds and the default step timeout is 360
seconds; both are configurable. Use a fresh output directory. `--dry-print`
prints argument arrays without launching the client. Production uses direct
process arguments, without a shell. The runner writes `smoke.json` after success
or failure, retains per-step stdout/stderr logs, stops on the first failure and
marks later steps skipped. Exit status is zero only for pass. Results are `pass`,
`crash`, `hang`, `nonzero-exit`, `unhealthy-frames`, `unclean-shutdown`,
`world-mismatch`, `missing-artifact` and `internal-error`.

The smoke v2 record identifies gate, version, full qualified commit, Windows platform,
client SHA-256 and size, client-reported version identity, total duration and
budget, and ordered step observations with durations, timeouts, exit codes and
shutdown evidence. An initialization failure or deadline before hashing may
have empty client hash and identity fields; it cannot qualify a pass. The record
retains the original sweep verdict text, its SHA-256 and
copied frame observations. The validator recomputes summaries and the verdict
digest, checks frame observations against that verdict, checks strictly increasing
simulation ticks, requires exactly 97 healthy sweep frames spanning at least 90
degrees of sun elevation, and derives each step and overall result from evidence.
It checks the client's version response, accounting for the display suffix on
untagged builds, and requires its git prefix to match the qualified commit.
It rejects unknown keys and contradictory claims. As with other native records,
authenticity depends on the reviewed commit and Actions run; self-consistency
alone is not an attestation.

Commit the passing record as
`docs/release-gates/verdicts/v<version>/smoke.json` alongside at least one native
capture verdict. Release qualification uses the shared verdict validator with
`require_smoke=True`. Package verification validates smoke when present but does
not require it. Smoke does not count toward the capture-verdict minimum and the
64-file directory cap includes it. Gate 6 evidence remains the usual
`<qualified_commit> <actions run URL>` string; the URL identifies the release-records
run containing the called native smoke job. Existing pending gate records remain
pending until native qualification.

`.github/workflows/native-smoke.yml` exposes `workflow_call` inputs `commit` and
optional `version`, and output `result`. It builds on `lum-windows`, validates
the record and always attempts to upload `windows-smoke-record` containing the
record and step logs. The release-records workflow calls it with the qualified
`commit` and `version`, downloads `windows-smoke-record`, copies its unmodified record beside the capture
verdicts, and commits it as `docs/release-gates/verdicts/v<version>/smoke.json`.
It accepts gate 6 evidence only after job success, output `result=pass` and local
record validation against that version and commit. No secrets are required.
Manual dispatch accepts `commit` and requires the workflow ref to be `main`.

### Promotion ratchet preflight

Release-cut's decision job passes `--promotion-repo-root` to `decide`. Before
emitting `PROMOTE` (or resuming a devel-to-main promotion), it runs the same
content proof as the strict ratchet: the candidate must match a reachable devel
commit, except VERSION and release-gate metadata. Changes on previous main since
its common ancestor with the candidate must also be limited to that metadata,
so merging main cannot introduce unratcheted code. This proves a zero-pair
selection without configuring or compiling the release.

The preflight refuses missing history or any unproven selection conservatively:
without compile databases, header fanout cannot be bounded. Fetch complete main
and devel history, move code/conflict fixes through devel, and rebuild the release
candidate. Do not increase the 40-pair limit or add a release-specific deferral.
For a standalone check, run `python3 -B tools/release/release_cut.py
promotion-preflight --branch release/vX.Y.Z-rc.N --base main --candidate HEAD`.
The decision/preflight only reads git state and runs before the signing job.
