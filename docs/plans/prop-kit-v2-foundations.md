# Prop kit v2 foundations {#prop-foundations}

M1, D1 and X1 run in an isolated, inactive profile. The fixtures use synthetic
primitives, a flat support surface and in-memory package receipts. They need
no game repository. See the [implementation plan](prop-kit-v2-tasks.md)
and [revision boundaries](@ref prop-state).

## Compatibility

| Owner | Boundary in this slice |
| --- | --- |
| `PropIsland::kCodecVersion` | New v1 island continuation, magic `LPI1`. The profile includes Jolt build and precision, fixed step, solver settings, contact ordering and terrain column dimensions. |
| `Props::kStateVersion` | New v1 index and region pages. The index starts with `luminumbra.prop_state.v1`. Page magic is `LPP1`. Each live component has a separate v1 section. |
| `Props::kDeltaVersion` | New v1 transition stream, magic `LPD1`. |
| `Props::kProjectionVersion` | New v1 resolved projection for the whole state or one signed region. |
| Existing readers and rules | `PhysicsSystem.cpp` retains `kOwnerVersion` 2 or 0x00010002 for double precision, and the legacy restore cap stays at 128. `SimulationIdentityValues` retains regional revision 18 and non-regional revision 17. |

Only two absent identities negotiate the legacy profile. Enabled peers must
agree on the four digests (authority, placement baseline, simulation and
scripts), versions, capabilities, policy and page limits. A future version
or changed gameplay digest requires a separately reviewed migration.
A registered but unstaged contributor contributes no bytes. An enabled
empty state still has an index.

D2 owns publication through the snapshot, journal and region ledger. D4
owns host activation and the corresponding rules, replay and wire changes.
This slice registers no live host participant and reserves no shipping
revision. The [provisional settings](@ref prop-open) live in `Props::Policy`
and participate in identity. Shared cuts need a separate build-group grant,
loose salvage stays until collected and adoption defaults to new worlds.

## Fixed step and continuation

Supply a frozen `PropScene` in local metres and a `ResolvePropMaterial`
callback keyed by `material_id`. The callback returns density in kg/m³
and friction and restitution in thousandths. The recipe binds all resolved
coefficients, compound geometry, initial conditions, point links and mass
shares. Restoring requires the same recipe. Body creation follows stable
ID order and links follow child ID order.

`Step` accepts only the next 30 Hz tick. The host supplies its existing
reservations and a frozen column availability query. Preparation checks
the swept extent of the whole group and every possible contact wake-up.
An uncovered group remains a solid blocker. Suspension retains velocities
and the pending wake cause. An impulse that cannot be applied refuses the
tick for retry. The solver uses linear casts and bounds angular travel at
the outermost point to half the inner radius per step. Contact feedback
includes the two solid indices, contact point, vertical normal and onset
flag. Wake, pause, resume and settle are separate ordered transitions.

The continuation stores solver scalars in explicit little-endian fields,
including active order, sleep tests, contact witnesses, warm-start impulses
and constraint accumulators. Runtime handles resolve through the stable
creation table. The native Jolt recorder is temporary. Restore builds
a candidate island and compares its re-encoded bytes before publishing.
The [physical budgets](@ref prop-budgets) apply independently of the old
owner codec.

## State and deltas

`src/luminumbra_common/persistence/PropState.h` defines the ordered component
tags and field order. Counts and masks are u32, section tags and versions
are u16, IDs and revisions are u64, and signed coordinates use two's
complement. Motion stores i64 millimetres and finite f32 residuals, rotation
and velocities. Body rows follow ascending body ID within each part.
A solver attachment belongs to one group. Its parts, mass shares, tick
and profile must agree with the enclosing records.

Each delta carries the negotiated header digest, base and target sequence,
tick, allocator, sorted changes, optional command receipt and updated
islands. A set replaces a whole section. A disjoint reset bit selects its
immutable default or absence. Each root change increments its revision
once and requires a feedback ID. Terminal records retain the original site
and reason. Receipt eviction preserves the actor's request high-water mark.

`Compact` emits `chunks/region/props.index` and pages named
`chunks/region/props/<x>_<z>_<page>.bin`. The coordinates are signed
decimal region indices. Root pages use 128-ID ranges with bounded spill
within each range. Solver pages use the high bit of the page number.
The index pins the defaults, ordered keys, lengths and SHA-256 digests.
`Resolve` validates the complete set in scratch and checks a second
compaction. Authority hashes the resolved region, group and ID order
independently of page boundaries. Pending feedback and retained receipts
survive compaction without firing callbacks.

## Package and script boundary

`PropMods` accepts verified compiler receipts for GLB, JSON and texture
payloads. The trusted compiler supplies the normalized gameplay digest.
The server supplies independent delivery pins and per-binding grants.
Never derive those approvals from an arriving package. The existing
dependency solver checks SemVer closure. Cosmetic packages cannot impose
ordering on simulation packages. Only a separate script package can bind
source to a declared data slot.

The initial [script subset](@ref prop-mods) accepts straight-line calls on
closed local IDs. Values are signed 32-bit integers or a single
`state.get` or `rng.next` read from the host's frozen view. There are no
imports, general evaluator, filesystem, network or clock operations.
A call can propose `state.set`, `drive.request`, `verb.request`,
`port.emit`, `timer.schedule` or `feedback.request` for its own instance.
The host must revalidate the resulting typed events at the next tick.

One shared meter and journal cover the tick. Each call reserves capacity
for 4,096 instructions, 16 queries and eight commands, with at most eight
RNG draws. The tick caps are 32 calls, 131,072 instructions, 512 queries
and 256 commands. Refusal publishes no proposals or RNG advances. X2 owns
the scheduler, additional queries and persistent disable/reset handling.

## Reproduction

With a configured Clang build and `BUILD_SLOT` pointing to the host slot
gate, run the three detectors together.

```sh
bash "$BUILD_SLOT" cmake --build build/clang --target prop_foundations_test --parallel 2
bash "$BUILD_SLOT" ctest --test-dir build/clang -R '^(PropIslandContinuation|PropProjection|PropModClosure)\.' --output-on-failure
```

`PropIslandContinuation` restores tick 4 and compares every byte and
ordered contact through tick 65 with reversed inputs and different worker
counts. The [feel checks](@ref prop-feel) include first-tick response,
a 4:1 equal-impulse speed ratio, 30 supported quiet ticks and 60 further
ticks without drift or repeated settle. Separate cases restore 129 and
1,024 registered bodies. `PropProjection` compares resolved state, signed
region projections and authority bytes across compaction. `PropModClosure`
checks independent package pins, denied capabilities and all-or-nothing
command staging.
