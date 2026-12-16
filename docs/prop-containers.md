# Placeable prop containers {#prop-containers}

Containers give placeable props (chests, jars, baskets, racks, crates) an item
store. The engine stays generic: it knows item ids, integer counts, per-item mass
in grams and volume in millilitres, and tags. Game items arrive through an
`ItemTraitsTable` the game fills. Tests use synthetic items only.

The runtime is opt-in. A world with zero container components does no work,
writes no save member, adds no authority hash bytes and sends no replication
bytes. Hashes without containers stay byte-identical to the legacy goldens.

## What already existed {#prop-containers-prior-art}

| Concept | Where | Use here |
| --- | --- | --- |
| Item catalogue | `src/luminumbra_common/game/ItemCatalogue.h` and `data/common/items/items.json` | One item (`farming-seed`), hyphenated ids, no mass or volume. Not reused; see the open question below. |
| Ground objects | `src/luminumbra_common/world/GroundObjectStore.h` | Persistent loose objects. Orthogonal to stored stacks. |
| Seed inventory | `FarmingSystem.h`, dormant | Not a general inventory. |
| Carry mass | the [body controller design](plans/body-controller.md) | The carried `ItemStore` sums into the same mass total. |
| Authority contributors | `src/luminumbra_common/persistence/AuthorityContributor.h` | The hash and canonical-state hook. |

No generic container or inventory model existed, so this slice adds a small one
under `src/luminumbra_common/containers/`.

## Kit data {#prop-containers-kit}

A prop part may carry an optional `container` object. The schema fragment is
`docs/schemas/prop-container.v1.schema.json`. The strict C++ parser
(`ParseContainerDefinition`) and the offline validator
`tools/assets/validate_prop_container.py` enforce the same rules, and a Python
test pins the validator constants to the schema.

| Field | Meaning |
| --- | --- |
| `slots` | 1 to 64 stack slots. |
| `max_mass_g`, `max_volume_ml` | Capacity limits, 1 to 2^40. |
| `allowed_tags`, `denied_tags` | Item tag filters, at most 16 each. An empty allow list admits every item not denied. A tag may not be in both. |
| `access.frame`, `access.radius_mm` | Name of the access socket or frame on the prop and the reach radius in millimetres (default 1500). |
| `articulation` | Plain node name of the lid or door. The articulation system, not this slice, moves the node. |
| `settle_ticks.open`, `.close` | Fixed ticks the lid spends moving. Non-zero values need an `articulation`. |
| `cues.open`, `.close`, `.refuse`, `.lock` | `{event, fallback}` cue names. Fallbacks default to `container_open`, `container_close`, `container_refuse` and `container_lock`. |
| `lockable` | Whether the container accepts a lock code. |

Ids match `^[a-z][a-z0-9_]{0,63}$`. The fixture
`test/fixtures/prop_containers/container_kit.json` holds two container props and
one plain prop.

## Runtime {#prop-containers-runtime}

State lives in `ContainerComponent`, keyed by the entity's
`SimulationIdentityComponent` id. The carried inventory of a player or AI actor
is an `ItemStore` passed in the `Actor`. Players and AI use the same verbs.

Verbs are `Open`, `Close`, `Lock`, `Unlock`, `Take`, `Put` and `Transfer`. Every
verb has a pure `Check*` function and a mutating form. The mutating form
validates first, then commits atomically. A refusal changes no state, does not
bump the revision, and emits exactly one `Refused` event carrying the reason.

Refusal order: unknown definition, reach, lock and lid state, slot and count
validity, tag filter, free slot, mass limit, volume limit. Items merge into
same-id stacks first (lowest slot first), then fill empty slots, and a put
either moves all requested units or none.

The lid is a state machine: Closed, Opening, Open, Closing. Items move only while
fully Open. `TickContainers` settles movers on the landing tick in ascending
identity order and does no allocation when nothing is settling.

`ListContextActions` returns the DayZ-style row list (open or close, lock or
unlock, one take row per filled slot, one put row per carried stack). Disabled
rows keep their `why_not` reason so a UI can show why an action is unavailable.

### Feedback stream {#prop-containers-feedback}

Every state change emits an event with the tick, a per-tick ordinal, the cue
event name and its fallback: `OpenStarted`, `OpenSettled`, `CloseStarted`,
`CloseSettled`, `Locked`, `Unlocked`, `ItemTaken`, `ItemPut`, `Refused`. A
change without feedback is a bug and a test pins it. The stream holds at most
1024 events and counts what it drops. Audio and visual systems bind the cue
names; this slice plays nothing.

## Persistence {#prop-containers-persistence}

`SerializeContainerSnapshot` writes the canonical binary form `CTN1`
(little-endian, ascending identity id, trailing FNV-1a checksum). Zero
containers serialize to zero bytes. The same bytes are the canonical state of
`ContainerAuthorityContributor`, so registering the contributor changes no hash
until a container exists.

Limits and filters come from the kit definition at load, not from the save, so a
kit rebalance applies to existing worlds. The loader is strict and
transactional: bad magic, checksum, ordering, unknown definition or item, a
stack over its item limit, a filter or capacity violation, and inconsistent lid
or lock state all refuse and leave the output untouched.

`WriteContainerStateMember` and `ReadContainerStateMember` implement the member
file `chunks/region/container-state.ctn` (temp file plus rename, stale file
removed when empty, absent file reads as empty).

No scoped authority-rules revision bump was made in this slice. Nothing writes
the member into world saves yet.

### Integration still required {#prop-containers-save-wiring}

Writing the member into world saves touches the regional save pipeline and is a
separate slice, because the load-time inventory scan refuses unknown region
files. The edits are:

1. `SaveTransaction`: allow-list `container-state.ctn` in `member_path_allowed`.
2. `WorldSaveService`: add it to the region inventory scan, the snapshot-index
   singleton list and the per-member size cap.
3. `GameSession`: prepare, protect and publish the member beside the creature
   and ground-object members, and apply it on load.
4. Bind a refreshed `ContainerAuthorityContributor` into `ComposeWorldHash`.
5. Bump `kAuthorityRulesRevision` once, scoped, at that slice. The bump is
   pre-approved for that work.

## Replication {#prop-containers-replication}

`ContainerReplication.h` is a standalone delta codec (`CNR1`). Each container
carries a `u32` revision that bumps on every authoritative change.
`BuildContainerDelta` sends records whose revision differs from the client's
acknowledged revision, sorted by id, under a record budget (default 64) and a
byte budget (default 16384, always admitting at least one record). Containers
that leave the interest filter or the world are reported as removed. The lock
code is never sent; clients see only `locked`. A dropped message strands
nothing, because unacknowledged revisions are re-sent. Budgets are counts and
bytes, never milliseconds.

Not yet wired into `ReplicationEndpoint` and `Replicate.cpp`. The wire path
needs a new frame kind carrying the encoded delta, a per-client
`AckedRevisions` map, and an acknowledgement field in the existing ack message.
The fixed `ReplEntityState` is left unchanged.

## Next wave needs {#prop-containers-next}

- Placement writes `access_x_mm`, `access_y_mm` and `access_z_mm` from the
  `access.frame` socket when it places the prop.
- Articulation drives the `articulation` node from `LidState` and the settle
  ticks.
- Audio and effects bind the cue event names and fallbacks.
- The game feeds the `ItemTraitsTable`.

## Open decisions {#prop-containers-open}

- `ItemCatalogue` uses hyphenated ids and has no mass or volume. Merge it with
  the traits table, or keep the table as a separate engine-side view of game
  items.
- Lock codes are a plain `u64` compared by equality. Keys, picks and lock
  strength are game rules layered on top.
