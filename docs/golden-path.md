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
entries. Use a null path for missing material. Later assignments search again.

1. **Look.** The owner agrees on a reference PNG, dimensions and limits. Copy
   `build/golden_path/reed/draft.json` to `docs/evidence/golden-path/reed/look.json`.
   Retain the supplied task fields. Fill in the actor ID, ISO time with zone, tool,
   version, settings and observation notes. Set `outputs.look.path` to the public
   repository-relative PNG name and `outputs.look.sha256` to its SHA-256 hex digest.
   Set `passed` to true once reviewed. Keep the evidence and each receipt available to CI.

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
   the original crop. Deliver the component and a matching preview. Name the method.
   A separate reviewer scores outline, form, material, wear, light and contact from
   0 to 10. A completed review sets `passed` true even if a score is low. A 7 for
   contact sends the part back to build. Every score must reach 8. After three
   rounds without a higher total, compare three new methods. In `trials`, map each
   method ID to its own sample file and put the winner in `method`.
4. **Assemble.** Combine the three passing components. Submit the assembly and
   matched view for another independent loop. Keep old rounds in separate files.
5. **Exercise the reed.** Measure detail budgets, flex, rustle, seasonal wear,
   world response and recognition on approach. Each requested report is JSON
   containing the draft's `item`, `step` and `input_hash`, plus `observations` and
   `passed`. The plant variation records why controller and hand checks are skipped.
6. **Integrate and compare.** Supply the actual game file
   `data/common/foliage/scatter_set.json` as `binding` and a game PNG as `capture`.
   An independent reviewer supplies a matched side-by-side PNG. The owner reviews
   that comparison and records acceptance with the final draft and empty `outputs`.
   Mark the finished reed in `tools/golden_path/final.json` by mapping `reed` to its
   game file. Record acceptance and check the final evidence.

   ```sh
   python3 -m tools.golden_path record reed docs/evidence/golden-path/reed/accept.json
   python3 -m tools.golden_path status
   python3 -m tools.golden_path check
   ```

CI checks this mapping, inline `final: true`, a final status, stage or
quality, and rendered catalogue rows. A record must cover the marked game file.
The [legacy list](../tools/golden_path/legacy.json) names existing fallback items.
CI prints each one and runs `check --parent` to prevent new exceptions and edits
to earlier journal entries. Remove a row when it is migrated or retired.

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
reopens its design step. Changing a target reopens it and downstream work.
The journal preserves earlier attempts. Current state comes from replay and file hashes.

For automation, `run reed --command 'worker {role} {brief} {receipt}'` takes a
local command template. Substitute your own executable. It must write a complete
JSON receipt to the supplied output. Arguments also support `{item}`, `{step}` and
`{part}`. Run again after interruption. The adapter reuses saved results and stops
at findings and owner decisions. Route independent reviews to a different actor.
The tool verifies evidence and distinct actor IDs. The project must authenticate
the people or services behind those IDs.

Sound uses PCM WAV takes and listening criteria with a spectrogram comparison.
For hand items, integration pins `tools/assets/item_contract.schema.json` and
requires the matching contract and a passing validator report with
`contract_sha256` and `schema_sha256`. Missing schema or evidence blocks admission.
