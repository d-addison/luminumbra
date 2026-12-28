# Held item contract v1

A delivery connects the approved design to real model surfaces, the assembled actor,
published clips, effect resources and the game registry. The schema lives in
`tools/assets/item_contract.schema.json`. Use Linux with Python 3.10 or later and NumPy.
The tools and synthetic examples use the repository's MIT licence.

## Try a complete delivery

From the repository root, inspect the rule list and admit the checked-in bench case.
The approval in this example belongs only to these exact fixture bytes.

```sh
python3 -I -B tools/assets/check_item.py describe --json
python3 -I -B tools/assets/check_item.py check case.json \
    --root test/fixtures/item_contracts/case --json \
    --expected-contract-sha256 0eccbe33a9409ceba639dfa0861f9e9767d1a373930f8547625b013f81f8ed1b
```

For a held example, generate a new folder with two bell contracts, a rigid hand,
packed clips, bindings and synthesized audio. The second contract deliberately
disagrees with the registry. The last command requests early authoring feedback.

```sh
python3 -I -B tools/assets/item_fixtures.py build/item-demo
python3 -I -B tools/assets/check_item.py check bell.json --root build/item-demo --json \
    --expected-contract-sha256 e05b8b045c76b05cd64c102ec195ed1e9dccadb52880c76380b75e4c434457ee
python3 -I -B tools/assets/check_item.py check broken.json --root build/item-demo --json
python3 -I -B tools/assets/check_item.py check bell.json --root build/item-demo --json \
    --rule design.features
```

Compare the last three results with `pass.json`, `fail.json` and `partial.json` in
`test/fixtures/item_contracts/`. Each command emits one JSON object on standard output.
Only exit 0 with a complete `item_check` receipt admits an item.

| Exit | Status | Reading the result |
| --- | --- | --- |
| 0 | `pass` | All rules passed against the independent approval. |
| 1 | `fail` | Inspect the finding's rule, file, field, part, action, step and observations. |
| 2 | `not_checked` | Approval or coverage is missing. See `omitted`. |
| 3 | `error` | Read the diagnostic on standard error. Help also uses this exit. |

## Publish a catalogue item

1. Start with a design review. Record the accepted features, actions, failure cases,
   force estimates, terms and source hashes. During authoring, repeat `--rule` for
   each check in a stage. Recheck the complete generation after any change.
2. Export the item and actor together with the actual publisher and registry outputs.
   Generate the registry and cues from the systems that consume the assets. Copying
   contract declarations into those files would conceal missing runtime wiring.
   Review the motions in first-person and external views, including interrupted actions.
3. Put the immutable snapshot under `data/models/items/<catalogue-id>/`. Use the
   catalogue ID with each hyphen replaced by an underscore as the contract ID and
   filename stem. V1 accepts up to 32 characters for an ID. For example,
   `desk-bell` uses `desk_bell.json`. Include every
   referenced file and keep reports and unrelated files outside the directory.
4. Have a reviewer approve the exact contract bytes. Record the independent digest
   under the original catalogue ID in the `items` map of `config/item-contracts.json`.
   For multiple assemblies, use a map from character role to fit name to digest.
   For example, `items["desk-bell"]["player"]["tall"]` approves the complete
   snapshot under `data/models/items/desk-bell/player/tall/`. Every role and fit
   must have its own directory and approval. The gate rejects missing and extra
   directories and runs all rules on each assembly.
   Never derive the approval from the incoming directory during admission.
   Keep the reviewed digest, tool revision, snapshot and resulting receipt together.
5. Run `python3 -I -B tools/assets/check_item_index.py --repository .` from the root.
   CI and the Linux CTest target `ItemContractAdmission` run the same gate. It
   launches a fresh checker, compares the ID, versions, schema and approval digests,
   requires all rules to pass, then re-reads and compares the transitive input inventory.
   Missing results, timeouts, stale pins, extra files and partial reports block delivery.

Discovery starts at `data/common/items/items.json`. Every new or changed row, rendered
part, approval or delivery directory needs a complete matching delivery. For a
`render.model_id`, the model must match the nearest GLB in the pinned kit manifest.
A pinned kit part marked `detail_role` equal to `held` must appear in the catalogue
and supply hand custody. A mounted contract cannot qualify it.
Eight unchanged fallback rows have no models. The gate recognizes only their original
content hashes and separately admits both the bench case and the generated bell.
A new fallback row cannot use this exception. The gate checks exported data.
Human review still covers rights, visual readability, feel, which fits are
required and the accuracy of the registry export.

| Stage | Rules |
| --- | --- |
| Design | `contract.schema`, `design.sources`, `design.features`, `design.sequence` |
| Model and assembly | `model.parts`, `rig.bindings` |
| Motion | `animation.clips`, `animation.motion`, `animation.contacts`, `animation.holds`, `animation.props` |
| Publication | `action.set`, `effect.cues`, `game.binding` |
| Final review | All of the above and `contract.approval` |

## Regression coverage

On Linux, the CTest expression
`^ItemContract(Admission|Index|Rules|Evidence|Publication|Publisher)$`
selects the catalogue gate and all five suites. `ItemContractIndex` exercises discovery,
approval, kit pins, missing fits, incomplete receipts and changed input bytes.
`ItemContractRules` checks CLI output and isolates each rule with a working example
and a mutation. `ItemContractEvidence` covers additional geometry, file and approval
cases. `ItemContractPublication` covers the adapters, decoded clips and resources.
`ItemContractPublisher` runs the built `asset_processor` on a skinned GLB with
morphs and root motion, then submits the generated files for admission.

| Rule | Example that must fail |
| --- | --- |
| `contract.approval` | Change the design and refresh the registry while retaining the earlier approval. |
| `contract.schema` | Omit a control's force. |
| `design.sources` | Replace the pinned drawing. |
| `design.features` | Remove the only explanation for an unused decorative feature. |
| `design.sequence` | Begin a step before the preceding step ends. |
| `model.parts` | Move the exported pivot off its specified point. |
| `rig.bindings` | Shift a part only in the assembled actor. |
| `animation.clips` | Remove a required variant. |
| `animation.motion` | Freeze a button or overshoot between keys. |
| `animation.contacts` | Leave the thumb clear of the driven pad. |
| `animation.holds` | Place the socket 90 mm away from the hand. |
| `animation.props` | Show an undeclared tool. |
| `action.set` | Shift an action marker to a different frame. |
| `effect.cues` | Drop an effect edge from the exported sequence. |
| `game.binding` | Omit the release step from the registry. |

## Identity and custody

Use `schema` equal to `item_contract.v1`, integer `version` equal to 1 and a stable
lower-case `id`. Supply nonblank `source` and `licence` strings even on a draft.
Identify the source work and the terms for this generation. Use `NOASSERTION` for
unresolved rights during authoring. Approval requires reviewed terms. The checker
can compare a declaration with an approved document. It cannot establish ownership.

Pin one or more nonempty original files in `design` as `{file, sha256}`. Pins throughout
are lower-case SHA-256 over exact bytes. Use `inputs` for the model GLB, assembled actor
GLB, published actions, manifest, wiring and optional legacy action log. Key names are
`model`, `actor`, `actions`, `manifest`, `wiring` and `legacy`. LANM also requires
`inputs.actions_source` and a publication pin `actions_source_sha256`. Its document
must match the published actions after removing only the publisher's `manifest_sha256`.
Pin any supplied legacy log with `legacy_sha256`. Include every action clip exactly
once, or specify the reviewed nonempty subset `legacy_clips` for an older generation.
Full admission needs
`model_sha256`, `actor_sha256`, `manifest_sha256`, `actions_sha256` and a hash on every effect.
Include `actions_sha256` whenever you pin the manifest. It covers the complete published
actions file, including masks, camera curves, response values and other items' entries.
The independent approval digest covers the whole contract. Wiring points back to this
digest, so there is no circular contract pin. The result hashes the wiring separately.

* A feature has a description and exactly one of `part`, `control`, `effect`, `marker`
  or a nonblank `decorative` explanation. Each functional feature must occur in
  `uses`. Each such step must actually operate that control, dispatch that effect or
  marker, or move, touch, hold or ignite that part. Circuit members also count at
  ignition. Use `references` for contextual notes. They earn no coverage.
* Give each action an initial and final state. State values list persistent effects.
  A step entering a state must have its effects active. Finish with the exact final
  set. The interrupt commit names an actual step. Before and after name the initial
  and final states. Record recoveries in `failures`.
* `carry` gives allowed places, orientation, mount socket and optional `mode`.
  The `lanm` profile permits only `transfer`. The `glb` profile also permits
  `permanent` and `mounted`. Omitting `mode` selects `transfer` in both profiles. Transfer
  mode requires an effect-free `stored` state, `tick_rate`, and `draw`/`stow`
  transfers (`contact`, `clear`, `ready` ticks and optional `action`, `contact_step`,
  `clear_step`). Start transfers at frame zero and commit ownership once at the
  contact step's sole `link` marker. A hand must hold the mount at that frame.
  Keep the item fixed in `carry.storage_frame` (a named actor node, default world space)
  before draw contact and after stow contact. Both fits include the contact sample.
  Ticks must increase and match step boundaries within
  half a frame. `mounted` items allow empty `holds` and `required_hands`.
* `profile` selects the publication adapter. Choose `"lanm"` (default, with `power`,
  `cell: "powered"|"empty"|"either"`, `realistic`/`animated` × `upper`/`full` clips,
  LANM `.lanim` + `body_rig.manifest.v2` + `actions.v1`) or `"glb"` (direct GLB
  playback with custom `families`, `conditions`, `item_manifest.v1` and
  `item_actions.v1`, no `power`/`cell`/`legacy`).
* A rigid unpowered item can use fixed parts, `controls: {}`, `effects: {}`,
  `failures: {}` and `power: {"powered":[],"empty":[]}` (or `conditions: {}`). Use
  `cell: "either"` for actions independent of power. Hands are arbitrary probe-group
  IDs. Free hands can be left off both lists.

## Model and actor

Supply embedded GLB 2 with one binary buffer and unique named nodes per scene.
List the default scene in `model_nodes` and every other scene in `lod_nodes` in file
order. Include empties. For a single scene with optional `MSFT_lod` node groups,
list each fully substituted level in `lod_nodes` in the order of the groups' `ids`.
Declare the extension in `extensionsUsed`. Each group must have the same number of
distinct replacement roots. Nested groups, shared roots and orphan nodes fail.
Each alternate level gets its own node inventory and geometry decoding.
Use triangles, dense accessors, TRS or affine orthogonal bind matrices. External
images or buffers, required extensions and instancing are outside this profile. A channel
without a target node has no effect. Optional metadata can accompany the scene.

A part names its transform, a mesh `surface` below or on it, its parent part or null,
a unit `axis`, `pivot_m` in local parent metres, `range` and `rest`. A null parent
uses the optional `model_frame`. Static grouping empties may intervene. Fixed parts
use zero travel. Slides use millimetres and turns use signed degrees. A bow uses peak
millimetres along the local axis of one morph target, with zero displacement on
untargeted primitives. Transverse shortening may reach 10% of deflection plus
0.05 mm. Keep surfaces unscaled with at least 4 mm² of area and a transverse width
of at least 1 mm after applying rest morph weights. Control surfaces must
fit their pivot envelope. The default radius is 150 mm for a control and 300 mm for
other moving parts. Document a reviewed exception with `surface_radius_mm`.
A control gives its part, probe, travel in part units, force in newtons, spring flag
and `max_mm`. Declare every service clip and set `service_rate` when present.

Map effect IDs to the responsible controls in each action's `effect_controls`.
This covers cues on later steps even when the hand has left the control. Starts on
a control step and ignition heat also require their respective controls. First reach
the pad in a `contact` step, then complete the driven `travel` step. Start the effect
at the stop or later. Measure signed probe motion in the control parent frame,
including angular travel around a pivot. The probe must follow within 10% of the
stroke and finish within 5%. Contact is capped at 0.5 mm and, for slides, 10% of
travel. The declared `max_mm` remains the clearance to exceed on release.

Use a single complete actor scene. Attach a meshless root named for the item to a
declared grip. Copy the model under it with names prefixed by the item ID and a dot.
Matching includes hierarchy, local transforms, triangles, weights and all morph deltas. Quaternion
sign and triangle indexing can differ. List approved `body_meshes` and `body_clips`.
The actor pin covers geometry, helpers, skin and animation together. A probe uses a
joint with positive retained influence on a body vertex or a rigid body mesh,
a hand ID and an offset of at most 0.15 m. Probe and attachment world
transforms must preserve length and handedness at every sample. Mark distal probes
with `tip: true`. The reviewer chooses the landmarks appropriate for the rig.

## Action evidence

Each action has a unique `game_action`, plus `grip`, `contact`, interrupt, rate, clips,
holds, hand and prop sets and ordered steps. In `lanm`, every family supplies
`realistic` and `animated` styles with `upper` and `full` variants. The publication
adapter reads `actions.v1` bound by `manifest_sha256` to `luminumbra.body_rig.manifest.v2`
(`version: 2`, with `source_sha256`, `rig_source_sha256`, LMS2 `.lmesh` mesh, canonical
`luminumbra.body_rig.v1` companion with `authority_sha256`/`visual_sha256`/`pins`,
adjacent `.lanim` clips, and baked `root_paths`). For every published level, supply
corresponding actor geometry in `body_meshes`. Mesh `extras.body_lod` defaults to zero.
Oriented corners must agree on base position, joint identities, quantized weights
and ordered position and normal deltas. Supply matching inverse binds, target
names and defaults. A rigid body piece follows its own joint at full weight.

The checker derives reach, protected roles and view origin from rest frames and
checks the rig plan and capability dependencies. A baked path must encode the
steps derived from its integer knots. A named clip must appear in the manifest
and match the path duration at 30 Hz within 0.001 tick. A stripped clip contains
no record of its original travel. Confirm that travel at publication time with
the source GLB and the native publisher.

Upper masks use bound semantic role IDs. Exclude root, support chains,
their ancestors and support descendants. Use weight one for the grip role and
each required hold, touch and control probe after inheritance. Bind their nodes
or ancestors explicitly in the companion.
Full masks use `"full"`. Each action may choose its own grip. Action grips and contacts
need named actor nodes matching the companion socket's quantized `local` frame on its
bound role. Unused sockets can be virtual offsets without a corresponding actor node.

Use absolute inclusive frame windows at the declared 1–480 Hz. Adjacent windows
share the boundary. Step events occur at the first frame. Clips cover at most
60 seconds per action. Sample keys, integer frames, a 240 Hz grid and interval
midpoints. Every LANM transform track must target an LMS2 joint. Actor sockets
alone cannot supply that binding. LANM v3 weights must match the published
morph signature and width. The checker applies morphs before skinning and
compares posed corners across both clips, including idle and foreign actions.
All declared clips and alternate scenes must respect local and composed
transform limits. Source item, helper and prop tracks remain in the action
measurements. Component tolerance is 0.0002. The same physical limits apply to
both poses. Mechanisms below the attachment use the part and pivot curves.
Child turning pivots are authored in their parent pivot's local frame. Root
pivots lift through intermediate nodes to item space at stroke start, listing parent
pivots first.

| Evidence | Required observation |
| --- | --- |
| Motion | Entry `pose` overrides rest. `moves` gives start and end. Other parts stay put. Every moving part needs an action stroke or service travel of at least 5% of range and at least 0.05 in part units. Require an intermediate integer-frame pose and continuous interpolation. Travel tolerance is 0.05 mm or degrees, capped at 5% on short strokes. Springs can return before lift-off. |
| Grip | Bound slide with `grip_slide_mm` and rotation with `grip_roll_deg` (0–180°). Both default to zero with tolerances of 0.001 mm and 0.05°. Socket alignment permits 0.05 mm plus slide. Measure from bind or each alternate acquisition. Declare the unit item-local `roll_axis` for a roll and its signed `hit_roll_deg` at impact. Swing and impact tolerance are 0.05°. |
| Body | Multi-step rigid actions and hits need observable grip displacement or rotation. Set `min_motion_mm` for a specific minimum excursion. Reject mirrored or detached assemblies. |
| Contact | A `contact` step reaches its limit at arrival. Maintain contact through travel and hold. A `release` starts in contact and ends clear. A `touch` can also specify a minimum distance. Step `kind` values are `contact`, `hold`, `travel`, `state`, `release` and `reach`. |
| Holds | The probe must stay within `max_mm` of both the item socket and the actual surface. Touch, control and hold pads must be rigid. The active `grip` tracks its matching held socket even when both hands hold the item. Otherwise it tracks `carry.mount`. Required hands cover participating probes. Every forbidden hand needs a tip probe and must clear every attached mesh by more than 3 mm. |
| Props | Only required meshes may be visible outside the approved body and assembly. The incoming step owns the shared visibility frame. Include the final endpoint. For required props and `near` targets, pose skin and morph data first. Count coincident faces once. Require at least 4 mm² in world space and 1 mm across the second principal axis. Measure proximity on surviving faces, including planar props. Optional forbidden substrings are case-insensitive. |

## Ignition and cues

Each effect has a `kind` (`particle`, `light`, `sound`), `socket`, resource `sha256`
and optional `profile`, `part`, `oneshot`, `flame` or `attached_to`. Use `oneshot`
for a transient event. Sound effects owned by a `particle_system.v1` attachment set
`attached_to` to their owner particle effect ID (matching socket) and must NOT be
started or stopped separately in `actions` or `states`. Stop before start at a shared
edge, allowing a restart. Every direct persistent effect needs a start and a stop
somewhere in the contract. `exclusive` pairs may never overlap, including attached
audio and simultaneous one-shots. A sound start needs a
sound marker. Every flame start or stop needs a flame marker. The reverse conditions
apply as well.

Declare every flame-bearing light or particle with `flame: true` and its burning
`part`. The socket must belong to that part. A flame renderer in a profile also
requires this declaration. Each start names one `ignite` entry from `ignition`.
The entry targets the burning part and supplies exactly one cause.

| Cause fields in addition to `part` | Evidence |
| --- | --- |
| `control`, `circuit`, `heat` | Electrical ignition with no source prop. In `lanm`, requires `cell: "powered"` and a non-flame `light` heat source on a circuit part. The control travels full stroke, stays held and starts heat after the stroke. |
| `control`, `mechanism`, `heat` | Mechanical ignition with no source prop. Start `particle` or `light` heat on a mechanism part after the driven stroke. A `oneshot` spark may precede catch directly or across one release step. For a separate flight or spring return step, keep heat active until catch. |
| `prop` | Separate external action with the sole declared source visible and a `near` measurement from a socket on the burning part to that prop. |
| `transfer` | Consume an active predecessor flame in the same step. Every chain must originate at an internal or external source. |

The wiring must reproduce both the cause map and each flame start's cause ID. An
unrelated visual, a renamed mesh or a flame marker by itself supplies no cause.

## Registration and resources

Export `item_bindings.v1` independently from the runtime registry and effect tools.
It contains `schema`, `item`, `contract_sha256`, `assets` (all input digests except
wiring), exact `states`, `carry`, `controls`, `failures`, `ignition` (default empty) and
three closed maps. Copy `power` for `lanm`, or `conditions` and `families` for `glb`.

* `bindings[game_action]` stores the complete action including the ordered steps,
  replacing `game_action` with the local ID in `action`. Default `pose` to an empty map.
* `effects[id]` copies the effect and adds `file`. For `lanm` sound use non-silent PCM
  WAV. A JSON `audio_bank.v1` maps `events` to file and digest records. The selected
  event is the profile ID or effect ID. All events are read and pinned.
* `cues[action]` is the ordered array of `step`, `frame`, `op`, `effect`, `socket` and,
  for flame starts, `ignite`. Include empty arrays.

Simple `lanm` profiles have matching `id`, `kind`, and `parameters` with positive `lumens`
or an integer particle `count`. For particle flames, including short bursts, supply
a `particle_system.v1` profile with a reachable flame sheet.
Optional textures use `path` and `sha256`. The
`particle_system.v1` adapter understands parameter defaults, textures, flipbooks,
emitter budgets, spawn and render modules, events and attachments. Omit `enabled_phases`
for unrestricted operation or give a nonempty list of distinct phase names on an
emitter or sound attachment from the `phase` enum. Sound gain must be able to go
above zero. Every emitter needs a direct or reachable event spawn. A death event
needs a reachable finite-lived spawn or a collision that kills the particle in
the relevant phase. Event cycles are invalid. A full flame system needs a reachable
`flame_sheet` renderer with an emission flipbook. Use uncompressed linear RGBA8 KTX2
textures, enough layers for the flipbook and matching flow dimensions and layers. See
`tools/assets/item_resources.py` for accepted fields. Pin all texture bytes.

## Direct GLB publication

For `profile: "glb"`, list the variants under each style in `families`. Every action
supplies exactly those clips. Map each condition to the actions that name it in
`condition`. An empty `conditions` map works for unconditional actions.

The manifest contains exactly the schema ID, actor path, actor digest and sorted
list of all actor animation names. The actions document pins the manifest and has
one entry per local action, style and variant. Copy the clip, rate, first and last
frames, grip and contact from the action. Flatten step markers in order with each
step's first frame. The following files go with the lidded container below.

```json
{
  "schema": "item_manifest.v1",
  "actor": "bench.glb",
  "actor_sha256": "0243e3bec192b613cc561b886435d6a772e976a35024d1db2038fc484995f80f",
  "clips": [
    "open_case"
  ]
}
```

```json
{
  "schema": "item_actions.v1",
  "manifest_sha256": "917d4bdcf1755fd9cf208cb5506c4ec351e970fd020649fa057186b7b31ea861",
  "entries": [
    {
      "item": "case",
      "action": "open",
      "style": "standard",
      "variant": "whole",
      "clip": "open_case",
      "rate": 60,
      "first": 0,
      "last": 54,
      "grip": "bench",
      "contact": "Finger",
      "markers": []
    }
  ]
}
```

Each effect uses a JSON resource of at most 1 MiB with exactly `id`, `kind` and
`parameters`. Use the profile ID or, if absent, the effect ID. Lights take only
positive `lumens`. Particles take integer `count` from 1 through 65,536 and a boolean
`flame` matching the effect (default false). Sound takes three numbers, inclusive
of the limits, with `hz` from 20 to 20,000, `duration_ms` from 10 to 60,000 and
`gain` from 0.001 to 1. A tone resource can look like this.

```json
{"id": "chime", "kind": "sound", "parameters": {"hz": 880, "duration_ms": 250, "gain": 0.5}}
```

## Input budget

All paths use canonical root-relative components and forward slashes. Reject links,
aliases, empty components, traversal, controls and non-regular files. The reader
opens each component without following symlinks, reads a path once and hashes those
bytes. Stage an immutable root. JSON must be UTF-8 with unique members, finite
numbers and exactly representable integers up to 2⁵³−1 in magnitude.

| Scope | Maximum |
| --- | --- |
| One snapshot | 1,024 files, 384 MiB read, 90 seconds, 2 GiB process address space |
| One file | 5 seconds to read and hash, 128 MiB binary, 4 MiB JSON or GLB metadata, 1 MiB visual profile |
| JSON | Depth 64, 8,192 characters per string, 500,000 commas and opening array or object delimiters |
| Scene | 8 scenes per model, 4,096 nodes per file, 96 hierarchy levels, 800,000 expanded triangles and 384 MiB estimated expansion including copies per scene. Local and composed transform entries are limited to 1,000,000 in magnitude. |
| Animation | 512 clips, 2,048 channels per clip, 65,536 keys per track, 500,000 keys per clip, 100,000 sample times and 256 MiB cached transforms per pose |
| Findings | 16,384 distinct findings or 16 MiB of observations. Exhaustion marks `incomplete` and blocks admission. Individual values are never silently truncated. |

## Lidded container

`test/fixtures/item_contracts/case/case.json` is a complete
contract using the game-neutral `"glb"` profile and `carry.mode: "mounted"` (a bench
case with a sliding latch and hinged lid, no power cells and no hand holds).

```json
{
  "schema": "item_contract.v1",
  "version": 1,
  "id": "case",
  "profile": "glb",
  "source": "Original bench case",
  "licence": "MIT",
  "design": [
    {
      "file": "design.txt",
      "sha256": "b251a685aa2f95de8f4b220981fc5cd141ba8e5aa788c2654fd8c52aa5791f9a"
    }
  ],
  "inputs": {
    "model": "case.glb",
    "actor": "bench.glb",
    "manifest": "case.manifest.json",
    "actions": "case.actions.json",
    "wiring": "case.bindings.json"
  },
  "model_sha256": "95495d50179abd0b71ac822a9ad4594025695c87eaf8a622afd653da69f5116a",
  "actor_sha256": "0243e3bec192b613cc561b886435d6a772e976a35024d1db2038fc484995f80f",
  "manifest_sha256": "917d4bdcf1755fd9cf208cb5506c4ec351e970fd020649fa057186b7b31ea861",
  "actions_sha256": "10cbfa0afeeb4e540e0e2b6e4447983c93bf123ee1c7bbc9a54dd3c25f5d8727",
  "features": {
    "latch": {
      "description": "Slide to unlock.",
      "control": "slide"
    },
    "lid": {
      "description": "Lift by the rim.",
      "part": "lid"
    }
  },
  "model_nodes": [
    "Tray",
    "Seat",
    "Latch",
    "Lid"
  ],
  "parts": {
    "tray": {
      "node": "Tray",
      "surface": "Tray",
      "parent": null,
      "pivot_m": [
        0,
        0,
        0
      ],
      "axis": [
        1,
        0,
        0
      ],
      "motion": "fixed",
      "range": [
        0,
        0
      ],
      "rest": 0
    },
    "latch": {
      "node": "Latch",
      "surface": "Latch",
      "parent": "tray",
      "pivot_m": [
        0,
        0.077,
        0.055
      ],
      "axis": [
        1,
        0,
        0
      ],
      "motion": "slide",
      "range": [
        0,
        12
      ],
      "rest": 0
    },
    "lid": {
      "node": "Lid",
      "surface": "Lid",
      "parent": "tray",
      "pivot_m": [
        0,
        0.08,
        -0.05
      ],
      "axis": [
        -1,
        0,
        0
      ],
      "motion": "turn",
      "range": [
        0,
        90
      ],
      "rest": 0
    }
  },
  "controls": {
    "slide": {
      "part": "latch",
      "probe": "finger",
      "travel": 12,
      "force_n": 3,
      "spring": false,
      "max_mm": 4
    }
  },
  "probes": {
    "finger": {
      "node": "Finger",
      "hand": "right",
      "offset_m": [
        0,
        0,
        0
      ],
      "tip": true
    }
  },
  "body_meshes": [
    "Finger"
  ],
  "body_clips": [],
  "service_clips": [],
  "states": {
    "closed": [],
    "open": []
  },
  "effects": {},
  "failures": {},
  "carry": {
    "mode": "mounted",
    "places": [
      "bench"
    ],
    "mount": "Seat",
    "orientation": "Base down, hinge at back."
  },
  "families": {
    "standard": [
      "whole"
    ]
  },
  "conditions": {},
  "actions": {
    "open": {
      "game_action": "unseal",
      "initial": "closed",
      "final": "open",
      "interrupt": {
        "before": "closed",
        "after": "open",
        "commit": "let_go"
      },
      "clips": {
        "standard": {
          "whole": "open_case"
        }
      },
      "rate": 60,
      "grip": "bench",
      "contact": "Finger",
      "required_hands": [
        "right"
      ],
      "forbidden_hands": [],
      "required_props": [],
      "forbidden_props": [],
      "holds": [],
      "steps": [
        {
          "id": "find",
          "kind": "contact",
          "window": [
            0,
            6
          ],
          "uses": [
            "latch"
          ],
          "control": "slide"
        },
        {
          "id": "undo",
          "kind": "travel",
          "window": [
            6,
            12
          ],
          "uses": [
            "latch"
          ],
          "control": "slide",
          "moves": {
            "latch": [
              0,
              12
            ]
          }
        },
        {
          "id": "leave",
          "kind": "release",
          "window": [
            12,
            18
          ],
          "uses": [
            "latch"
          ],
          "control": "slide"
        },
        {
          "id": "edge",
          "kind": "contact",
          "window": [
            18,
            24
          ],
          "uses": [
            "lid"
          ],
          "touch": {
            "probe": "finger",
            "part": "lid",
            "max_mm": 4
          }
        },
        {
          "id": "lift",
          "kind": "travel",
          "window": [
            24,
            48
          ],
          "uses": [
            "lid"
          ],
          "touch": {
            "probe": "finger",
            "part": "lid",
            "max_mm": 4
          },
          "moves": {
            "lid": [
              0,
              90
            ]
          }
        },
        {
          "id": "let_go",
          "kind": "release",
          "window": [
            48,
            54
          ],
          "uses": [
            "lid"
          ],
          "touch": {
            "probe": "finger",
            "part": "lid",
            "max_mm": 4
          },
          "state": "open"
        }
      ]
    }
  }
}
```
