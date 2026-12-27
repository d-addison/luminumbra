# Golden path

Run `python3 -m tools.golden_path` from the repository root with Python 3.10 or newer.
The [steps](../tools/golden_path/paths/base.json) apply to every project. Choose
`hand-item`, `clothing`, `character`, `plant`, `animal`, `landscape`, `model`, `texture`,
`animation` or `sound`. A variation overrides steps by ID and gives reasons for omissions.
The [path schema](../tools/golden_path/path.schema.json) describes the source files.
The [record schema](../tools/golden_path/record.schema.json) describes the journal.

## Example from reference to acceptance

For a new reed, begin with the existing game data. For an item already in
[records](../tools/golden_path/records), go directly to `next`.

```sh
python3 -m tools.golden_path start reed plant
python3 -m tools.golden_path next reed
```

Open `build/golden_path/reed/brief.md`. Before each assignment, the tool gathers
existing work and records what to keep, reuse, change and find. Read those sources.
For an ambiguous name, start with `--context survey.json` containing an array of
`{"path":"data/common/foliage/scatter_set.json","decision":"keep","reason":"Preserve height."}`
entries. Use a null path only for missing material. The files the search finds in the
base are added to reviewed surveys, and curated survey decisions persist across restarts and downstream
briefs alongside approved notes and explicit finding dispositions.

Each survey records the commit it was made against (`base`, a full commit id of this
history; such a gather is a version 2 event). The base is the merge base of the branch
with `origin/devel`, `origin/main`, `devel` or `main`, or a commit given by `--base` which
one of those branches holds (a commit only the work branch holds is lost when the work
lands, so it is refused); without either, `next` stops with an error and never falls back
to `HEAD`. The survey must name every file the search finds in that commit's tree, best
four per source folder. `next` writes exactly that list and `check` demands exactly that
list, from the recorded commit and from nothing else once that commit is in this history.
If landing leaves the history without the recorded commit, `check` does not fail to load:
that item reports `gather missed a survey base which this history has; run: ...` with the
exact command (`python3 -m tools.golden_path next ITEM --base $(git merge-base HEAD
origin/devel)`), which records a restart and surveys again. A survey that was complete when
it was written stays valid whatever lands later: the record landing, a newer `devel`, another
base for `check --base`. Skipping the search, or leaving out a file the recorded base holds,
is refused (`gather missed existing keep work`). A gather without a base (version 1) is
refused as `gather missed a survey base which was never recorded`, with the same command;
the older events stay in the journal but no longer count. Naming an older ancestor
as `--base` makes a weaker survey; review reads the recorded base.

1. **Look.** The owner agrees on a reference PNG (at least 16 pixels on each side),
   dimensions, limits and a positive assembly byte budget (`max_bytes`). Copy
   `build/golden_path/reed/draft.json` to `docs/evidence/golden-path/reed/look.json`.
   Retain the supplied task fields. Fill in the actor ID, ISO time with zone, tool,
   version, settings, `max_bytes` and observation notes. Set `outputs.look.path` to
   the public repository-relative PNG name and `outputs.look.sha256` to its SHA-256
   hex digest. Set `passed` to true once reviewed. Keep the evidence and each receipt
   available to CI.

   ```sh
   python3 -m tools.golden_path record reed docs/evidence/golden-path/reed/look.json
   python3 -m tools.golden_path next reed
   ```

2. **Split.** Supply a parts file like the one below. Use a separate receipt for each
   assignment, repeating `record` and `next`. The brief names the required roles and files.

   ```json
   {"parts":[
     {"id":"stem","what":"tube","joins":"root","budget":"120 triangles","shared":true},
     {"id":"blade","what":"leaf","joins":"node","budget":"80 triangles","depends":["stem"]},
     {"id":"head","what":"seeds","joins":"tip","budget":"60 triangles","depends":["stem"]}
   ]}
   ```

3. **Target, build and judge each part.** Approve a photographic close-up beside
   the original crop. Deliver a validated GLB component (or PNG for `texture`, PCM WAV
   at least 10 ms for `sound`) and a matching preview. Name the method.
   A separate reviewer scores outline, form, material, wear, light and contact from
   0 to 10. A completed review sets `passed` true even if a score is low. A 7 for
   contact sends the part back to build. Every score must reach 8. After three
   rounds without a higher total, compare three new methods. In `trials`, map each
   method ID to its own sample file and put the winner in `method`. Failed judgments
   stay in effect for unchanged builds and flat-round counts even across restarts.
4. **Assemble.** Combine the three passing components. Submit the validated assembly and
   matched view for another independent loop. Keep old rounds in separate files.
5. **Exercise the reed.** Measure detail budgets, flex, rustle, seasonal wear,
   world response and recognition on approach. Each requested report is JSON
   containing the draft's `item`, `step` and `input_hash`, `assembly_sha256`,
   `observations`, `passed`, and a verified `measurement` (`path`, `sha256`,
   `checker` of `bytes`, `pixels` or `frames`, and the exact integer `value`).
   An image is the same evidence as another when its decoded pixels (with size, palette
   and transparency) are the same, whatever the file bytes, so re-encoding or adding
   text chunks does not make it new evidence.
   The `budgets` check verifies the assembly size against the owner-approved `max_bytes`.
   The plant variation records why controller and hand checks are skipped.
6. **Integrate and compare.** Supply the actual game file
   `data/common/foliage/scatter_set.json` as `binding` and a game PNG as `capture`,
   along with `capture_of` pinning `assembly`, `binding`, `capture` and every resolved
   asset dependency (including `.ltex` textures, compiled meshes/clips and pinned kit
   manifests). When delivery uses compiled or procedural game data rather than the exact
   reviewed bytes or a pinned kit, supply `conversion` mapping `source` to the delivered
   output digests. An independent reviewer supplies a matched side-by-side PNG. The
   owner reviews that comparison and records acceptance with the final draft and empty
   `outputs`. Mark the finished reed in `tools/golden_path/final.json` by mapping `reed`
   to its game file. Record acceptance and check the final evidence.

   ```sh
   python3 -m tools.golden_path record reed docs/evidence/golden-path/reed/accept.json
   python3 -m tools.golden_path status
   python3 -m tools.golden_path check
   ```

CI derives required items directly from `data/common/items/items.json` (every item
outside the frozen [legacy list](../tools/golden_path/legacy.json) needs a complete
`hand-item` record bound to the catalogue), checks inline `final` markers,
`tools/golden_path/final.json` mappings, and new entries added to game catalogues
since the comparison base. Removing a marker is an error unless the asset is also
removed from game data. CI requires full git history, resolves the merge base or
push `before` commit, verifies append-only records and frozen legacy ceilings, and
runs trusted base enforcement against the candidate tree.

## Nodes, tracks and sizes of job (version 2 paths)

Every size of job is a graph of nodes. The [base](../tools/golden_path/paths/base.json) now
also has `size`, `profile`, `contracts`, `sketches`, `blockout`, `surfaces`, `bake`, `rig`,
`simulate`, `light`, `lod`, `export`, `standin`, `wire`, `playtest` and `save`. An optional node carries a
condition; a path which leaves one out stores the reason. `python3 -m tools.golden_path status` and `next ITEM` name the nodes which are
ready (nothing they depend on is waiting) and those waiting for the owner. The journal
itself is written one node at a time; "parallel" means only that the graph does not order them.

Parts a path can include are in `paths/tracks/`: `engine`, `game`, `feel` (sound and feel) and
`code`. They start after the contract check and meet at joining nodes. The engine and game
tracks include the `code` track, which is also the path of its own (`code`, with the variants
`bug-fix`, `refactor`, `speed`, `shader`, `save-network`). New paths: `engine-system`,
`game-rule`, `effect`, `building`, `voice`, and `small` for small jobs. A code-only path
has no creative node and a picture-only path has no engine node.

There are four owner stops: direction, target/contract, first playable, finished result.
A node which does not depend on a waiting owner node stays runnable. When a node fails twice
without getting better, the method moves one rung up the ladder (program, small model, large
model) and the goal is never lowered. The ladder is enforced when a receipt is recorded: the one
who does the node (the maker, or the judge on independent work) must be of the kind of the
current rung, a rung is never skipped or repeated, and when the ladder is used up only a
`limit_reached` record is accepted.

`python3 -m tools.golden_path profile [--out FILE]` writes the project profile as JSON; every
entry names its source file and what cannot be read is listed as unknown. `brief.md` gives each
node only the profile and contract parts it needs. The contract cross-check refuses a name, unit,
event or socket that two sections state differently and any event without a sender and a receiver.

## Attempt record (record version 2)

Every node attempt stores the node and attempt number with its parent, the result (`passed`,
`failed`, `not_run`, `refused`, `limit_reached`) with a reason, the checksums of its inputs, the exact
commit, maker and judge (never the same), start, end, waiting time, tokens, cost and peak memory
(unknown is `null`, never 0), proof files with the number of items really checked (0 is never a pass)
and findings. The receipt supplies it as a `record` block.

A program of a node (for example the profile check or a test run) runs once, when the work is
recorded. The event stores its result and the files it read with their digests (`program.reads`;
a folder has the digest of everything in it). Reading the journal again does not run the program;
it compares those digests, so a later change to such a file makes that node *outdated* with the
reason "files it checked changed" and the node is redone, instead of the record becoming
unreadable. Paths a program receives (changed files, slices, locked tests) are normalised first;
absolute paths, drives, backslashes and `..` are refused, and two spellings of a file (`./a`,
other capitals) count as the same file.

Fields a newer writer adds survive at every level (event, `node_attempt`, `maker`, `judge`,
`proofs`, `inputs`, `findings`): a reader compares only the fields it knows and rewrites the rest
unchanged, and the schema does not close these objects. A version 1 record is read as it is and
its attempts are derived in memory (`python3 -m tools.golden_path migrate ITEM` moves an item to
version 2).

What the self-judging check cannot see: maker, judge and the receipt's `actor` are names which
the writer declares; nothing authenticates them. The tool refuses a judge equal to the maker,
requires independent work to name a judge who is the one who signed the receipt, and refuses a
reviewer who produced an earlier node. It cannot know that two names are one person or one model,
and it does not read the changed-file lists of a code node from git: they are the maker's claim,
checked only against the slice and the locked tests.

## Tests worth having

The code track's first test node names the requirement it proves, the realistic mistake, the
public place it checks and why the existing tests miss it. A check refuses a run of zero tests, a
change without a recorded failing run, a changed hash of a locked test, and a new test which catches
no break the older tests miss.

## Core and add-ons

The files of `tools/golden_path` name no project, engine or language. Everything specific lives
in `tools/golden_path/addons/` (survey base and launcher, profile readers, game data, delivery
and the gate).

## Trust model and path upgrades

This tool runs locally on the owner's machine and in CI to prevent honest mistakes,
missing evidence and forgotten steps. Owner approval and actor IDs are declared
statements in receipts; the tool does not implement cryptographic signatures or user
accounts.

Before editing a path definition or inherited check in `tools/golden_path/paths/`,
run `python3 -m tools.golden_path freeze KIND` to archive the immutable version under
`tools/golden_path/paths/versions/`. Existing records continue to replay against their
original version, and `python3 -m tools.golden_path migrate ITEM` appends a migration
event to move an item onto the current path version without rewriting its header.

## Feedback and resuming

A receipt can include a finding like

```json
{"id":"flex","what":"Blade intersects the stem","proof":"evidence/contact.png",
 "proposed_change":"Raise the join by two millimetres","affects":"target"}
```

Put it in `findings`. A failed attempt can report a finding with `passed` false
and empty `outputs`. The next brief requests a separate decision with a reason.
Reject to retain the design, accept to revisit it, or record an owner revision.
A change to an approved look or target needs the owner. Editing an implementation
reopens its design step (even if the receipt changed at the same time). Changing a
target reopens it and downstream work. Changing a finding's proof file invalidates
its prior decision and reopens the finding on `next`.
A restart which names the files it saw (`observed`) is checked for its shape and for the
files it can explain the cut with. It cannot be checked against the disk later: a file put
back, or rebuilt but not yet recorded, looks the same as one that never changed. Do not
read it as proof that the change happened.
The journal preserves earlier attempts. Current state comes from replay and file hashes.

For automation, `run reed --command 'worker {role} {brief} {receipt}'` takes a
local command template. Substitute your own executable. It must write a complete
JSON receipt to the supplied output. Arguments also support `{item}`, `{step}` and
`{part}`. Run again after interruption. The adapter reserves the assignment before
launching, revalidates cached receipts before reuse, and stops at findings and owner
decisions. Route independent reviews to a different actor.

Sound uses PCM WAV takes (at least 10 ms) and listening criteria with a spectrogram
comparison. For hand items, integration pins `tools/assets/item_contract.schema.json`,
validates the contract against that schema, and requires a passing validator report
with `contract_sha256` and `schema_sha256`. Missing schema or invalid contracts block
admission.
