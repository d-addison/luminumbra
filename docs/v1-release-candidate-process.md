# 1.0 release-candidate process and milestone gate

`tools/release/v1_milestone_gate.py` enforces the 1.0 milestone gate,
release-candidate cadence, deterministic release-notes generation, and
non-mutating patch-release dry-run planning. It uses only the Python standard
library and runs under `python3 -I -B`.

Before publishing binaries, check the archive formats and verification steps
in the [1.0 compatibility charter](v1-compatibility-charter.md). The release
contract in `tools/release/test_packaging_policy.py` compares those promises
with the packaging jobs, verifier and runtime paths.

## Prerequisite milestone gate

Before cutting `1.0.0-rc.1` or `1.0.0`, every required prerequisite milestone
through `v0.9.0` must be closed with zero open issues, or explicitly covered by
a dated owner-exception waiver:

| Required milestone | Scope |
| --- | --- |
| `v0.3.3` | Distant creatures and far-world binding |
| `v0.3.4` | Distant-world verification and hardening |
| `v0.3.5` | Engine/SDK foundations and separation |
| `v0.4.0` | Continuing-world multiplayer |
| `v0.4.5` | Multiplayer stabilization and continuation follow-up |
| `v0.5.0` | Environmental audio |
| `v0.6.0` | Dynamic motion history |
| `v0.7.0` | Rendering foundation |
| `v0.8.0` | Reconstruction and latency |
| `v0.9.0` | Lighting and effects |
| `Body controller A` | Shared intent core, biped movement, handling, and prediction |
| `Body controller B` | Creature bodies, possession, mounts, and active ragdoll |

Run the milestone gate against a captured milestone snapshot JSON:

```sh
python3 -I -B tools/release/v1_milestone_gate.py --check-milestones milestones.json
```

A milestone snapshot is either a JSON array of milestone objects or an object
with `milestones` and optional `exceptions` (mapping milestone names to waiver
objects, or a list of waiver objects containing `milestone`). Each milestone
entry carries `title`, `state` (`"open"` or `"closed"`), and non-negative
integer `open_issues`. Any missing, open, or non-zero `open_issues` required
milestone fails closed unless a complete owner-exception waiver is recorded.

### Owner-exception waiver schema

An owner exception may be attached inline as `exception` on a milestone entry or
listed under top-level `exceptions`:

```json
{
  "owner_approval": "@owner-handle",
  "rationale": "Scope consolidated into v0.5.0 after architecture review.",
  "approved_at": "2026-12-21T16:00:00Z",
  "evidence": "https://github.com/OWNER/REPO/issues/1#issuecomment-100"
}
```

- `owner_approval` (required): non-empty string identifying the approving owner;
  placeholder values (`pending`, `none`, `n/a`, or unfinished markers) are refused.
- `rationale` (required): non-empty string explaining why the milestone is
  waived; placeholders are refused.
- `approved_at` (required): valid ISO-8601 calendar date (`YYYY-MM-DD`) or
  UTC/offset timestamp (`YYYY-MM-DDTHH:MM:SSZ`).
- `evidence` (optional): non-empty reference URL or record identifier.

Duplicate waivers for the same milestone or unknown fields fail closed.

## Release-candidate cadence and blocker rules

Validate each release-candidate cut and the final `1.0.0` cut with:

```sh
python3 -I -B tools/release/v1_milestone_gate.py --check-rc rc-cut.json
```

The RC validator enforces three invariants:

1. **Monotonic RC numbering:** Candidates on a release line must progress
   strictly as `1.0.0-rc.1`, `1.0.0-rc.2`, ..., before cutting `1.0.0`. Skipped
   numbers, regressions, duplicates, out-of-order history, cutting `1.0.0`
   without a prior RC, or cutting another RC after a final tag are refused.
2. **Zero open P0/P1 blockers:** Every `blockers` entry declares `id`,
   `severity` (`P0`, `P1`, `P2`, or `P3`), and `state` (`open` or `closed`).
   Any open `P0` or `P1` blocker refuses the cut. Open `P2` and `P3` items do
   not block.
3. **Required green gate receipts:** Supply the full candidate `commit` and all
   seven receipts with status `"passed"` (or `"pass"`). The first six carry
   non-empty evidence references. The last carries the actual comparison inputs.
   - `required-ci-strict-promotion`
   - `final-revision-native-manual`
   - `ucrt64-120-second-guard`
   - `server-load-qualification`
   - `paired-performance-gates`
   - `owner-native-windows-smoke`
   - `cross-platform-determinism`

### Server determinism evidence

The [compatibility charter](v1-compatibility-charter.md) defines the numeric
rules. For each `1.x` candidate or final release, the Release records workflow
captures the qualified main commit on Windows MSVC, Windows MSYS2 UCRT64, Linux GCC
and Linux Clang. The server's compiled Git prefix and regional revision must
match. Each capture runs one worker with throttling disabled, using the
default preset and two 90-tick scenarios from `tools/release/v1_determinism.json`.

- The historical all-off configuration uses the revision-6 preset, seed
  `424242` and surface/collision radii 4/2. Both static smoke and replay must
  reach the existing Release golden `045f7c2f0645bcce`.
- Shipping settings use seed `1337` and radii 1/1. Compare moving smoke with
  its own repeat and with moving smoke on every other toolchain. The recorded
  workload uses a different anchor, so compare its replay separately.

Playback must verify the boot state and all three checkpoints at ticks 30,
60 and 90. The bundle includes the effective rules revision from the boot
descriptor, start and end hashes, SHA-256 of the complete recording including
checkpoint sub-hashes, and both smoke hashes. Shipping captures also verify
the regional schedule checksum and compare all 90 tick digests across builds.
The two smoke runs must agree on all simulation sub-hashes.
The gate compares their canonical JSON digest
across builds, excluding the render mesh. The executable SHA-256 identifies
each build separately. A duplicate binary cannot fill two toolchain slots.

For an offline check, run the capture command once in each qualified checkout
using its Release server and the corresponding toolchain name. Then collect
the four JSON files and compare them against the same full lowercase Git SHA.

```sh
python3 -I -B tools/release/cross_platform_determinism.py capture \
  --server "$SERVER" --commit "$CANDIDATE" --toolchain "$LANE" --output "$LANE.json"
python3 -I -B tools/release/cross_platform_determinism.py compare --commit "$CANDIDATE" \
  linux-gcc.json linux-clang.json windows-msvc.json windows-ucrt64.json > equality.json
```

Append the resulting receipt object to `gate_receipts` in the RC input.
The workflow passes it to `release_records.py assemble --determinism`
and attests the complete record. Both the milestone check and the publication
validator recompute equality from the embedded bundles. A success string,
URL, missing toolchain, stale commit or changed revision fails the check.

## Deterministic release-notes generation

Generate byte-identical Markdown release notes from a verified changes ledger:

```sh
python3 -I -B tools/release/v1_milestone_gate.py --generate-notes changes.json --output docs/release-notes-v1.0.0.md
```

The input JSON specifies:

- `version`: valid release version (`1.0.0-rc.N` or `1.0.0`).
- `release_date` (optional): explicit `YYYY-MM-DD` date; the generator never
  reads the wall clock.
- `compatibility`: non-empty string, list of strings, or key-value mapping
  summarizing world, save, network, and SDK compatibility (keys are sorted
  deterministically).
- `changes`: list of objects containing unique `id`, `milestone`, `category`,
  `summary`, and boolean `verified`.

Only entries with `"verified": true` are emitted. Output is grouped by canonical
category (`Breaking`, `Features`, `Fixes`, `Performance`, `Tooling`,
`Documentation`, then alphabetical) and canonical milestone order, with LF line
endings and a 125,000-character body ceiling matching `tools/release/release_notes.py`.

## Patch-release dry-run procedure

Plan a post-1.0 patch release (`v1.0.0` to `1.0.1`) without mutating Git state
or contacting remotes:

```sh
python3 -I -B tools/release/v1_milestone_gate.py --dry-run-patch --base-tag v1.0.0 --next-version 1.0.1
```

The planner validates that `--base-tag` is a clean final tag (`vX.Y.Z`), that
`--next-version` is a clean final semver (`X.Y.Z`), and that the transition is
an exact `+1` patch increment (`1.0.0 -> 1.0.1`). Minor jumps (`1.0.0 -> 1.1.0`),
major jumps, zero increments (`1.0.0 -> 1.0.0`), decrements, skipped patch
numbers, and prerelease suffixes are refused. On success, it emits a canonical
JSON plan naming the maintenance branch (`release/v1.0.1`), gate record
(`docs/release-gates/v1.0.1.json`), release notes
(`docs/release-notes-v1.0.1.md`), verdicts directory
(`docs/release-gates/verdicts/v1.0.1`), and ordered non-mutating steps.

## Related references

- [Engine/framework guide](engine-guide.md)
- [Coordinated delivery roadmap](roadmap.md)
- [Development and testing](development.md)
