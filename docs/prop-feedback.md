# Prop fire and feedback adapters {#prop-feedback}

These opt-in APIs exercise the [prop kit contracts](@ref prop-materials)
with synthetic, in-memory rows. A host supplies immutable projections of
one pinned registry through `Props::MaterialResolver`. Missing material IDs
fail admission. The engine needs no production assets or recordings.

## Combustion and continuation

Attach `PropCombustionComponent` beside the existing combustible, transform
and simulation identity. Initialize the available fuel from the material
capacity or a smaller remaining amount. Call `RunFireSpreadOnTick<true>`
with the material resolver and actions ordered by target. Pass at most one
permission-checked action per target. The row controls burn behaviour,
while the site and the action carry independent permissions. Use the
elapsed template parameter for regional catch-up. Actions and strikes
affect only the due step.

The isolated adapter rejects an over-budget group before mutating it.
A single tick charges actual source and unburnt receiver pairs against
512 tests. An elapsed window reserves the worst case per substep because
the source set can change. Scheduling deferred groups belongs to the host.

The existing ordered snapshot supplies distance and wind attenuation.
The material scales source heat. The receiver retains half its previous
heat, caps total heat at 1,000 and attenuates it by the dry fraction.
Ignition requires permission, positive fuel and the material threshold.
The strongest contributor supplies the ignition identity, with ties going
to the lower ID. Zero identifies an environmental strike. Burning consumes
the row's rate per tick. Saturation or a permitted extinguish stops heat
and preserves remaining fuel and char. Burnout starts the ember countdown.
Use the returned transitions for presentation and for support invalidation
on burnout. The fixed seed offset remains +17.

`src/luminumbra_common/persistence/PropCombustion.h` introduces the
little-endian component payload at `kPropCombustionVersion = 1`. It includes
the material ID, permission, fuel, moisture, state, remaining burn ticks,
exact radius bits, heat, char, remaining ember ticks, ignition source and
transition ordinal. Decode into scratch and resolve against the owning
record's pinned registry before publication. The enclosing prop page owns
the instance ID, generation and transform. A cold restore emits no events.

This component has no shipping session registration. The [activation
boundary](@ref prop-state) owns the prop pages, save transaction, authority
digest, replay and both rules revisions. Existing rules stay at 18 for
regional sessions and 17 for nonregional sessions. Plant and creature
payloads retain their existing formats.

## Tended fuel beds {#fuel-bed}

A hearth uses `FuelBedComponent` and `FuelBedRules` instead of the spread
rules above. Props burn once and heat their neighbours; a bed holds up to
four logs that come and go, and its embers light new wood. An entity with a
fuel bed must not also carry `CombustibleComponent`. Without it the spread
pass never sees the bed, so the bed cannot light plants or be lit by them.

`FuelBedRules` offers `AddLog`, `TakeLog`, `Light` and `Extinguish`. A
refused action returns a `FuelBedRefusal` and changes nothing. `Read` gives
the state, heat, ember level and number of burning logs. All numbers are
integers and every tuning value is in `FuelBedTuning`.

| State | Meaning | Leaves it through |
| --- | --- | --- |
| Cold | No wood, never lit | Adding wood |
| Laid | At least one log is dry enough to light | Lighting, rain, taking the wood |
| Burning | At least one log is alight | Burning down, heavy rain, being put out |
| Embers | No flame, still warm | New dry wood, lighting, cooling |
| Wet | All wood is too wet to light | Drying, swapping the wood |
| Burnt out | No wood, old ash | Adding wood |

The bed burns one log at a time, the one with least fuel first, so four
logs last four times as long as one and the fire shrinks towards the end.
A log lasts six minutes in calm weather and four in strong wind. Embers last
five minutes, or one minute after the fire is put out by hand. Those
short-lived embers do not relight the wood that was just put out.

Rain counts in proportion to the open sky above the bed. Below
`heavy_rain_milli` it lowers the flame, and at or above it a fire goes out in
60 to 90 seconds, leaving soaked wood and no embers. `AdvanceMoisture`
applies the same wetting and drying to wood outside a bed.

`Advance` takes any number of ticks under one weather sample and gives the
same result as single ticks. It jumps between events, so its cost does not
depend on the elapsed time. Split a catch-up window where the weather changes.
Each reported change has the tick within the call and a running ordinal.

`Valid` accepts every state the rules can produce, for use after decoding.
Run the `FuelBed` tests in `common_tests`.

### Hearths

`world/Hearths.h` places fuel beds in a session. It is a session module, and
the client, the server and the networked host all register it. Each hearth is
one record of the required component `engine.hearth`: its position, the open
sky above it, its bed and a covered pile of up to eight logs. The record is
saved, hashed, checkpointed and replicated. A world without a hearth keeps the
bytes and hash it had before.

The component version is the revision of the whole feature. Raise it when the
record, a rule or a `FuelBedTuning` value changes. Another version then refuses
a world that holds a hearth instead of continuing it differently.

Hearths burn once per tick under the rain and the ground wind above them.
Whether the rain is heavy depends on sustained rain alone: the regional front
or a weather schedule. Storm cells last seconds, so they add to the rain but
cannot make light rain heavy. Snow does not count. Ticks that were skipped pass
under the weather each hearth last had, and only the newest tick uses the new
sample. A hearth laid from `hearth_sites.json` gets its openness from the terrain alone
(`HearthSkyOpenMilli`: the horizon in eight directions out to 32 m), so it is the same on
every run and machine and does not depend on what has loaded. For `hearth.place` the host
says how open the sky is, or lets `PlaceMeasured` find out once from the collision above.
Nothing measures again if a roof is built later.

| Command | Effect |
| --- | --- |
| `hearth.place x y z [sky_open] [logs]` | Adds a hearth. Without `sky_open` the collision above decides; six logs unless given |
| `hearth.add id`, `hearth.take id` | Moves a log between the pile and the bed |
| `hearth.light id`, `hearth.put_out id` | Lights the fire or puts it out |
| `hearth.remove id` | Removes the hearth and its wood; refused while food is on a place (take it off first) |

Commands run at the next tick in order, so the second player to reach for the
last log is refused. Session commands do not name the player, so the simulation
does not check who stands beside the hearth. Run `hearths_test`.

Food on a hearth is the same module: each hearth holds three cooking places (version 3 of
the component), and `hearth.give id place x y z mm body`, `hearth.collect id x y z mm body` (`body` is the avatar that acts, so they work with any number of avatars) and the
`Give` and `Collect` hearth actions move food between the hand and the fire. What can be
cooked is data (`CookingTable`, see @ref hearth-cooking). Run `cooking_test`.

### Fire and sickness among plants

`world/LivingDanger.h` runs the fire and disease systems on the live plants. It
registers between the hearths and the body needs in `RegisterPlayModules`.
`danger.wildfire 1` lets lightning light plants and lets fire spread, and `0`
stops both and puts every fire out. The rule belongs to the world, is saved with
it and is off in a new one unless the player turns Wildfire on when creating it.

Plants carry fuel only while a strike or a burning neighbour can reach them. Wet
ground and lasting rain keep them from catching and put them out. At most 128
plants carry fuel, and a fire stops spreading once 256 are burning or burnt. A
burnt plant stands for 20 minutes of play and then resprouts. Sickness starts by
itself in crowded or wet patches; plants always recover from it while the rule is
off.

Only simulated plants take part, not decorative ground cover. Run
`living_danger_test`.

### Warmth, wetness and food

`world/BodyNeeds.h` keeps three values for each avatar body. It is a session
module like the hearths and registers after them in `RegisterPlayModules`. The
required component `game.body_needs` holds them, so a world in which a body has
moved cannot continue in a build without this module or with another version.

- **Wetness** rises in rain, scaled by the open sky, and in water, up to the
  depth of the water. It falls slowly in dry air and quickly beside a fire.
- **Warmth** settles at a level that wetness lowers. A fire lifts that level and
  speeds up the recovery.
- **Food** falls from full to empty in about three hours. `Eat` puts it back.

A fire works within three metres, fully up to one, and in proportion to its heat.
Only the strongest fire counts, and the static world between it and the body
blocks it. `PhysicsSystem::sky_open_milli` measures the open sky with five upward
rays twice a second for each body. Rays ignore creatures and other people.

The lowest of warmth, dryness and food decides the effect. Below a half, stamina
returns more slowly. Below a quarter, the body also walks more slowly. Both have a
floor, and nothing here ever hurts. All numbers are in `BodyNeedsTuning`.
`GameSession::SetBodyCondition` applies the effect to bodies with the composed
modules. A host that predicts its own body must set the same condition.

| Command | Effect |
| --- | --- |
| `needs.eat body amount` | Feeds a body; `1` is a full meal |
| `needs.eat_held body` | Eats the item in the hand: `food_milli` in the item catalogue |
| `needs.set body warmth wetness food` | Sets the three values, each 0 to 1 |
| `needs.survival 0` or `1` | Uses `SurvivalNeedsTuning`: sooner and stronger, still harmless |

The player eats with the use key, and visitors send `SessionActionKind::Eat`. The
survival rule is chosen on the new-world page, saved with the world and sent to
guests. `needs_panel` in `data/ui/hud.rml` holds the limits and cues of the display.

The local player is body 1. Run `body_needs_test` and
`needs_use_test`.

`world/BodyPacks.h` keeps the pack of each body: twelve places beside the hand, in
the required component `game.body_pack`. An item that carries a payload stays out of
it. A pack stays with a player whose link is lost. When the player leaves for good,
everything in it lies where the player stood. The player alone in a world uses
`pack.use act slot to item`, where `act` is `stow`, `hold`, `arrange` or `eat`.

## Presentation

`PartSound` is the typed projection of a `luminumbra.part_sound.v2` binding. Check
`Covers` against the part's required layers and physical revision, then
`ValidMarkers` per clip. The geometry producer supplies signed distances
for each crossed landmark including wraps. Send the results of
`ResolveMarkers`, `ContactMixer::Advance`, `Drive`, `Bed`, `FireChange` and
`Destruction` to `FrameAudioState::props.Submit` in committed order. The
contact mixer consumes a complete manifold set once per tick, with a unit
normal, world inverse inertia and measured closing, slip and rim speeds.
Keep one mixer per world. Forget removed sites. Pass no previous machine
mode on restore and emit only current intervals.

The dry reference uses 48,000 samples per second. Continuous cues cover
one tick apiece. Frame audio drains the queue even during mute. The
backend may substitute a recording for a transient and otherwise plays
the prepared mono approximation. Null playback skips device work.
`PresentFire` emits flame and smoke strengths, a light request, char
fraction and the crackle interval independently of simulation. The
`PropSurface` CPU reference samples linear response data and composes
ordered marks and weather at a supplied UV and exposure zone. GPU draw
integration, physical contact and fracture producers, shared voice
selection and native listening review are separate integration work.

Run the `prop_feedback_test` and `frame_audio_state_test` targets.
`ContactSync`, `FeedbackCoverage`, `MaterialContactMix`, `BurnFieldTrace`,
`SurfaceChannels` and `WearReadback` exercise the adapters without opening
a window or an audio device.

## Fixture inputs and checks

The fire fixture uses no randomness. In `BurnFieldTrace.FeedbackCoverage`,
site 7 starts with 600 units of dry fuel. Actor 42 applies 900 heat on
ticks 101 and 104 and extinguishes on 103. At 100 fuel per burning tick,
burnout occurs on 109. All four changes require a visible response and
an audible transient. Ongoing crackle has its own interval identity.
The separate budget fixture admits 512 pairs and refuses 513 with
unchanged fuel. Thirty-two idle props spend zero tests on a single tick.

Two instrumented Clang 18.1.3 Release runs gave identical SHA-256 values.
For ticks 101 through 112 concatenate the post-step `EncodePropCombustion`
bytes. Separately concatenate 1,600 little-endian float32 samples per
tick from `MixDry` over the pending queue before flushing. These are
fixture observations for this build. The audio bytes have no authority
or cross-platform compatibility role.

| Stream | Bytes | SHA-256 |
| --- | ---: | --- |
| Combustion | 516 | `93f864bf5963cd92c27e781ca853ebc47368b689b47554746cdf458dc6dc01e1` |
| Mono mix | 76,800 | `c97dad8c2b85ef01f0a9006c1ce9478c60f035d64f233ba62ef46265e43ecc4a` |

The 60 Hz pawl reaches its seat on frame 8 at sample 6,400. Blocking it
for one tick moves onset to 8,000. The reference also checks reversal at
6,800 and two wrap crossings at 400 and 1,200. Each expected onset has
a one-sample tolerance within the contact frame. The retained negative
controls shift a transient by two samples, remove it, duplicate a marker
and remove an authored approximation.

The [provisional policies](@ref prop-open) are fixture data for the host.
This lane has no terrain, salvage or migration authority.

| Fixture setting | Provisional value |
| --- | --- |
| Shared terrain cut | Build-group permission and a separate cut grant |
| Loose salvage | Keep until collected |
| World adoption | New worlds only |
