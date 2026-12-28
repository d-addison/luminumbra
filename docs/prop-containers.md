# Placeable prop containers {#prop-containers}

Containers give placeable props (chests, jars, baskets, racks, crates) an item
store. The engine knows item ids, integer counts, condition, batch dates,
per-item mass in grams, volume in millilitres and tags. The game builds the
engine's `ItemTraitsTable` when it loads the item catalogue.

The runtime is opt-in. A world with zero container components does no work,
writes no save member, adds no authority hash bytes and sends no replication
bytes. Hashes without containers stay byte-identical to the legacy goldens.

## What already existed {#prop-containers-prior-art}

| Concept | Where | Use here |
| --- | --- | --- |
| Item catalogue | `src/luminumbra_common/game/ItemCatalogue.h` and `data/common/items/items.json` | Defines the stored items and their physical traits. |
| Ground objects | `src/luminumbra_common/world/GroundObjectStore.h` | Persistent loose objects. Orthogonal to stored stacks. |
| Seed inventory | `FarmingSystem.h` | Planting seeds have their own count. |
| Carry mass | the [body controller design](plans/body-controller.md) | The carried `ItemStore` sums into the same mass total. |
| Authority contributors | `src/luminumbra_common/persistence/AuthorityContributor.h` | The hash and canonical-state hook. |

No generic container or inventory model existed, so this slice adds a small one
under `src/luminumbra_common/containers/`.

## Catalogue items {#prop-containers-items}

Each catalogue entry requires `mass_g` and `volume_ml` as unsigned 32-bit
integers per unit. A `farming-seed` weighs 1 g and occupies 1 mL. Each item
can set its own `stack` ceiling up to `kMaxStackCount`. The container's mass
and volume limits apply to the whole store.

The optional `kind` defaults to `plain`. Tools and food require zero payload.

- A `tool` takes one slot and starts at condition 100. Its `tool_action` names
  the work it serves and `wear_per_use` is an integer from 1 to 100.
  Optional `repair_material` names another catalogue item. A successful use
  subtracts wear down to zero. Work speed ranges from half to full speed
  in equal increments. A worn-out tool stays in the world.
- A `food` item records the world tick when its batch was made, including
  tick zero. Raw, cooked and dried `food_state` values require a positive
  `keep_ticks` duration at 30 ticks per second. When the elapsed ticks reach
  that duration, the food is spoiled and cannot be eaten. `spoils_into`
  can name a spoiled catalogue item. Otherwise the same id represents the
  spoiled batch. Burnt and spoiled states have no further transition.

Freshness is computed on demand. A split copies the date. When two batches
merge, the receiving stack keeps the older date so adding fresh food can
never extend the life of an older batch. Any units left in the source keep
their original date. Picking up or putting down a batch also keeps its date.

Use `ItemDefinition::container_id` for stacks. For names starting with a
letter, the game replaces each hyphen with an underscore, so `farming-seed`
becomes `farming_seed`. Names starting with a digit use `item__` followed by
the decimal item type. This fits even for 64-byte names. Catalogue names
forbid underscores and adjacent hyphens, so replacing hyphens can never
produce the reserved double underscore. The catalogue already requires
unique item types. The engine checks every derived id for syntax and
uniqueness before the new catalogue replaces the old one.

The original name still determines the saved item type. For example,
`farming-seed` retains type `516719959`. To use the same traits for operations
and save loading, populate `ContainerTables::items` from
`ItemCatalogue::ContainerTraits()` before installing the tables on the session.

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
with format version 2 (little-endian, ascending identity id, trailing FNV-1a
checksum). Each slot stores an unsigned byte of condition and an unsigned
64-bit batch tick after the count. When any container holds a serialized item
(a power cell, or a tool with a cell socket) or counts charge from an anchor
tick, the whole file is written as version 3 instead: each record gains the
64-bit charge anchor tick after the lock code, and each slot gains the tool
serial, the cell serial, charge, progress, the damaged flag and the last turn
stamp after the batch tick. Every other world keeps the version 2 bytes and
hash. Version 2 reads back with no cells and a zero anchor; an unknown version
is refused, and a build from before cells refuses version 3 whole. Zero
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

### World saves {#prop-containers-save-wiring}

`GameSession` owns the `ContainerTables` (definitions, item traits and the lock
rules) through `SetContainerTables`. With tables installed, a world save writes
the member beside the creature and ground-object members: prepare, protect and
publish run inside the same save transaction, and an empty registry removes a
stale member. The save transaction allow-lists the path, the world inventory
scan and snapshot index know the member, and the per-member size cap is 16 MiB.

Load is strict. A member that fails its framing, checksum, ordering or kit
checks refuses the open and leaves the live world unchanged. A member present
without installed tables is refused too, rather than dropped. A successful load
replaces the live identity-bearing containers, so containers absent from the
save are destroyed.

In an active-region world, container ids share the ledger's persistent id space
with ground objects, persistent plants and creatures, and are admitted the same
way: an id at or beyond the ledger's `next_persistent_id`, or one already held
by another shared identity, refuses the open with `Corrupt container
authority: duplicate or unallocated container ID.` and leaves the live world
unchanged. The save service runs the check for any save that carries a regional
ledger, and a regional session also runs it against its own ledger. A regional
save refuses to publish such ids in the first place. Worlds without active
regions have no allocator, so their container ids are only required to be
unique, nonzero and ascending.

A world with no containers writes no member, so existing saves and the
zero-container world hash goldens are unchanged.

The composite world hash binds the canonical container state through
`ContainerAuthorityContributor`. An empty registry contributes nothing, so the
legacy bytes are preserved. Peers must agree on the authority rules and
the content digest, which includes the catalogue and its container definitions.

## Replication {#prop-containers-replication}

`ContainerReplication.h` is a standalone delta codec (`CNR3`). Each container
carries a `u32` revision that bumps on every authoritative change.
`BuildContainerDelta` sends records whose revision differs from the client's
acknowledged revision, sorted by id, under a record budget (default 64) and a
byte budget (default 16384, always admitting at least one record). Containers
that leave the interest filter or the world are reported as removed. The lock
code is never sent; clients see only `locked`. Every slot carries its whole
item state, and every record its charge anchor tick; a message that names one
serial twice, or a tick later than its own, is refused, and so is the earlier
`CNR2` layout. A dropped message strands
nothing, because unacknowledged revisions are re-sent. Budgets are counts and
bytes, never milliseconds.

### Wire path {#prop-containers-wire}

Two frame kinds wrap the codec payloads in the usual envelope (type byte, `u32`
length, payload), each bounded by `kMaxContainerFramePayloadBytes`:

- `ContainerDelta` (server to client) holds the encoded `CNR3` delta, which
  carries the server tick.
- `ContainerAck` (client to server) holds `CNA1`, the revisions the client has
  applied.

The ack is its own frame kind and not a field in `AckMsg`, so existing wire
bytes and the replication protocol version are unchanged.

`ReplicationServer::BroadcastContainerDeltas` builds one delta per client from
that client's `AckedRevisions` map and its interest filter. A refused send is
retried next time, because the acked map only advances on a received ack.
`DrainClientInbound` folds acks into the per-client map with a count cap and
refuses malformed frames. `ReplicationClient` applies a delta into
`container_mirror()`, drops stale or reordered ticks, and sends an ack on the
next pump. The lock code never reaches the wire. The fixed `ReplEntityState` is
left unchanged.

## The pack and the chest page {#prop-containers-pack}

In solo play, press **B** or hold the right bumper and press **Y** to drop one
planting seed a metre ahead. Guard defaults to **0**. Both actions can be rebound
in Controls. Planting, harvesting and dropping share a seed count saved with the
world. Seeds in pack slots are separate. Older worlds start with five planting seeds.

Each player has a pack of twelve places besides the hand (`world/BodyPacks.h`). It
is part of the authoritative session state: saved with the world, sent to joining
players and changed only by the host. An item's `stack` in `items.json` limits
how many share a place.

The pack stays with its body for as long as the session keeps the player's place:
five minutes after a lost connection, and thirty after the host restarted. Whoever
returns with their credential in that time has it back. When the place expires, or
the player gives it up by leaving the session, the whole pack stands where the body
was, as one `dropped_pack` container. Anybody can open it. It is not solid, does
not decay, and goes once it is empty and closed. When the world cannot hold another
container, the record of the pack stays in the save and an error names the body.
What was in the hand joins the pack when the place expires. Without room, or when the
player left by choice, it lies on the ground and decays like anything else there.

The page shows a chest on the left and the pack and hand on the right. A click
brings a place to the other side, and a drag names the place it goes to. Every
button is a session action, so a host checks a visitor's request again and
refuses what no longer fits. The pack key opens the pack without a chest, with
an Eat button on food. H, or the left bumper, takes the selected item into the hand.

`tools/assets/render_item_pictures.py` draws a picture of each item that names a
model (`render`). Items without a model show a drawn placeholder shape.

## Next wave needs {#prop-containers-next}

- Placement writes `access_x_mm`, `access_y_mm` and `access_z_mm` from the
  `access.frame` socket when it places the prop.
- Articulation drives the `articulation` node from `LidState` and the settle
  ticks.
- Audio and effects bind the cue event names and fallbacks.

## Open decisions {#prop-containers-open}

- Lock codes are a plain `u64` compared by equality. Keys, picks and lock
  strength are game rules layered on top.
