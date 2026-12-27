# Sound engine

The sound engine plays named events described in `data/audio/sound_events.json`.
It reads the world and never changes it: the simulation gives the same result with
sound on, off or missing.

| Part | File | Job |
|---|---|---|
| Events | `audio/SoundEvents.h` | Reads and checks the data file |
| Mixer | `audio/SoundMixer.h` | Chooses, places, mixes and limits sounds |
| Placement | `audio/Spatializer.h` | Turns one sound at a position into left and right |
| Terrain | `audio/AcousticSpatializer.h` | Walls, reverb and head filters |
| World | `audio/WorldSounds.h` | Turns the state of the world into requests for events |
| Synthesis | `audio/SoundSynth.h` | Generated wind, impacts and drops |
| Loudness | `audio/LoudnessMeter.h` | Measures loudness (BS.1770) and true peak |
| Output | `audio/AudioOutput.h` | Opens the sound device and reopens it after a loss |

`IAudioManager::Sounds()` returns the mixer, or null when sound is off. Game code must
accept null. The older file-based calls on `IAudioManager` still work and pass through
the same limiter.

## Playing a sound

- `Play` starts one sound. Give a contact its own `event_id`: a second request with the
  same id is ignored, so a replayed or predicted contact sounds once. `Reject` fades it out.
- `Sustain` keeps a lasting sound alive under a key. Call it with the current intensity:
  the event's `start_above` and `stop_below` decide when it starts and fades.
- `Set` moves a sound or changes its intensity, wetness or wear. `Stop` fades it.
- `ResetWorld` ends every world sound after a teleport or a world change.

A sound with a position is announced to the spatializer one game update before it is
heard, so walls already muffle its first sample. It therefore starts one update late and
loses nothing from its beginning. Interface and music sounds skip the spatializer and
start at once.

## What the world asks for

`UpdateFrameAudio` reads the state each frame and asks for these events.
`sound_events.json` names every one of them. An event with `no_recording` plays nothing,
not even the older recording or a generated sound, and the log says so once. Nothing in the
library fits these yet: `creature_colony`, `creature_drink`, `creature_unknown_call`,
footsteps on glass, crystal and ceramic, and scrapes of glass and ceramic.

| Source | Events | Follows |
|---|---|---|
| Player step, landing, jump | The surface's `footstep` or `impact` event, plus `step_walk`, `land_hard` and similar | Contact tick, speed, gait, wetness |
| Player slide | The surface's `scrape` event | Speed, while on the ground |
| Climbing, ladder | `climb_move`, `ladder_move` | Speed |
| Breath | `body_breath` | Stamina below half |
| Animal step | The surface's `footstep` event, or `step_wade` | Each drawn foot that lands. Without feet in the model: speed and hip height |
| Flying animal | `creature_wingbeat` | Distance flown, for a species whose gait profile is `flight` |
| Animal voice | `creature_<species>_call`, `creature_feed`, `creature_drink`, `creature_sleep` | The moment it starts to flee or hunt, eat, drink or sleep |
| Ant nest | `creature_colony` | Food that reaches the nest |
| Wind, rain | `wind_open`, `rain_open`, from five places around the listener | Weather; `cover` says how much roof there is |
| Leaves, shore | `leaves_wind`, `shore_water` | Nearest tree and bank |
| Wildlife | `birds_dawn`, `insects_night`, `frogs_night` | Sun height, rain, wind; a tree or a bank nearby |
| Cave | `cave_drip` | More than 2 m of ground overhead; each drop has its own place and rhythm |
| Place | `air_enclosed`, `air_underwater` | Openness, water above the ear |
| Cave mouth, doorway | The same loops: `cover` lowers their highs and draws them towards the opening | Direction in which the surroundings are most open. `ShelterGlide` lets cover change by the metre walked, never at once |
| Falling fast | `body_air_rush` | Air speed |
| Thunder | `thunder_near`, `thunder_far` | Each strike, also when lightning is not drawn, as `ThunderPropagation` plans it for the listener: the clap after its travel time at the level and muffling of what stands between, then up to three reflections, each its own request (`delay_s`, `echo`) so the event's instance limit and minimum interval do not drop them. The generated-thunder backend walks the same plan |
| Digging | The ground's `impact` event | Each cut the player makes |
| Farming, raising ground | `farm_plant`, `farm_water`, `farm_fertilize`, `farm_harvest`, `terraform_place`, `water_rush` | Each action |
| Placed kit prop | The `impact` event of the kit's `material_id` | The moment it comes to rest on the ground |
| Fire | `fire_burn`, `fire_embers`, `fire_catch`, `fire_collapse`, `fire_douse`, `fire_smoulder`, `fire_crackle`, `fire_pop` | Heat, fuel, embers, moisture, rain |
| Hearth | The fire events | `HearthFires` reads every hearth of the world each frame |
| Other players | The player's own events | `HearOtherPlayers` collects their body states after each tick of a visited world |
| Pick up, throw, equip, strike with other players | `item_pick_up`, `item_throw`, `item_equip`, `melee_swing_light`, `melee_hit` | The host's answer to the player's own request. Other players' actions are not heard |

The names of player cues come from `BodySoundEvents.h`, with `_` in place of `.`. Surface
events come from `data/common/physical_materials.json`. A surface without a material there
makes no engine sound and is logged once as `Sound left out`. Every
terrain surface has one; the values for grass, deepslate and lumin crystal are estimates.

Nothing asks for these yet, because the running game does not produce the event:

| Sound | Waits for |
|---|---|
| Props that hit, scrape, roll or break | `PropIsland` contacts from live props (#2550). `PropAudio::Queue` is ready for them |
| Pick up, put down, throw, land from body custody | `CustodySounds`, given `CustodyReport`; the game does not run `StepCustody` |
| Weapon swing, hit, block, parry | `SwingSounds` and `ImpactSounds`; `StepMelee` is a test fixture |
| Equip, unequip on the body | `EquipSound`, given an equip event. None is defined |
| Steps on a kit floor | The material under the foot. Today the terrain below is used |
| Wingbeats of a flying species | A flight state. No shipped species has the `flight` profile |

## Event file

```json
{
  "schema": "luminumbra.sound_events.v1",
  "events": {
    "step_wet_gravel": {
      "role": "footstep",
      "min_interval_s": 0.12,
      "layers": [
        {
          "clips": ["audio/steps/gravel_01.ogg", "audio/steps/gravel_02.ogg"],
          "gain_jitter_db": 1.5,
          "pitch_jitter": 0.7
        },
        {
          "synth": {"kind": "drops", "rate_hz": 40, "low_hz": 1500, "high_hz": 6000},
          "wetness": {"gain_db": [[0, -90], [0.3, -18], [1, -6]]}
        }
      ]
    }
  }
}
```

An unknown field, a repeated name or a value out of range refuses the file. The log names
the event and the field, and the rest of the game's sound keeps working.

| Field | Meaning |
|---|---|
| `role` | Required. Sets the bus, priority and level from the table below |
| `bus`, `priority`, `level_lufs`, `spatial` | Replace one value from the role |
| `min_distance_m`, `max_distance_m`, `radius_m` | Full level up to the first, silent from the second; size of the source |
| `reverb_send` | Share sent to the reverb |
| `fade_in_s`, `fade_out_s` | Fades at the start and the end |
| `start_above`, `stop_below` | Intensity limits for `Sustain` |
| `max_instances`, `min_interval_s` | How many at once, and how soon again |
| `surrounds` | `true` for a bed that stands around the listener: placed in space, but no terrain path is traced for it. Its layers say with `cover` what a roof does |
| `duck_beds_db` | How far this event lowers the ambient beds and music |
| `layers` | 1 to 4 layers that play together |
| `no_recording` | `true` instead of `layers`: silent and reported until a fitting recording exists |

A layer has either `clips` (up to 64 recordings) or `synth` (`noise`, `impact` or `drops`).
It can also set `gain_db`, `gain_jitter_db`, `pitch_jitter` (semitones),
`delay_s` (`[shortest, longest]`), `loop` and `loop_crossfade_s`. `intensity`, `wetness`,
`wear` and `cover` each hold optional curves for `gain_db`, `pitch` and `lowpass_hz`.
Recordings are picked at random without playing the same one twice in a row.

Materials name their events in the physical material table. There is no second list of
materials. `SoundLibrary` resolves a binding to its event, then to its fallback, and has
a check that lists every material left without a sound.

## Default mix

The levels come from the third listening demo, which the owner accepted. Each is the level
of a dry sound at close range.

| Role | LUFS | Role | LUFS |
|---|---|---|---|
| impact | -24 | birds | -32 |
| voice | -24 | rain_drops | -32.5 |
| thunder | -25 | wind | -33 |
| rain | -27 | magic | -35 |
| strain | -27 | debris | -37 |
| creature | -29.5 | room_air | -38 |
| footstep | -29.5 | insects | -39 |
| fire | -30 | drip | -39 |
| interface | -30 | foliage | -40 |
| music | -30 | water | -47 |

In the demo, cave reverb was between -24 and -27 LUFS and added 4 to 5 LU to the dry sound.

| Preset | Scene average | Loudest 5 seconds | True peak | Use |
|---|---|---|---|---|
| `stylised_readable` | -25.5 LUFS | -21 LUFS | -1.3 dB | The demo's balance (the default) |
| `cinematic` | -29.5 LUFS | -25 LUFS | -1.5 dB | More music and ambience, less interface (output gain -4.32 dB: -4 dB under the default, less the +0.32 dB its bus trims add on six equal stems; the scene value is not yet measured) |

The names, labels and per-bus trims live in one list, `luminumbra_common/core/MixPresets.h`.
The mixer, the voice policy, saved settings and the settings screen all read that list.
Saved names from earlier versions (`natural`, `clear`, `night`) move to the nearest preset when
settings load.

`default_mix_test.cpp` renders a scene without a device and checks these numbers.

## Budgets

The mixer renders 480 frames at 48 kHz at a time, with at most 64 layers from up to 1,024
sources. When there are more, the lowest priority loses, then the quietest. The audio
thread does not allocate, lock or open files.

## Recordings

The clips are files of the game's sound pack, under `game-assets/sounds/<version>/`, like the
other content packs in [game assets](game-assets.md). Git holds no audio. Without the pack
the world is silent and the log says so.

`data/audio/sound_sources.json` lists every clip with its SHA-256, the cuts and treatment,
and the author, address, licence and SHA-256 of each source recording. Only CC0 recordings
and public-domain recordings of the US National Park Service are used. A test compares the
list with `sound_events.json`.

A worker decodes all clips at start and stores them with 16 bits per sample. The mixer levels
each clip by its measured loudness, so clips of one event sound equally loud.

`soundscape_render <game root> <head filter file> <output.wav>` renders a scripted walk
through the same request functions, mixer and spatializer the game uses, without a device.

## Placement

`ISpatializer` is the seam for headphone sound, walls and reverb. The mixer applies
distance level and Doppler. The spatializer applies everything the air and the
surroundings do, including the loss of high notes over distance.

Doppler is a setting on the audio page and is off until chosen. When on, the mixer follows
each placed sound and the listener from one update to the next and sets the sound's pitch
from the speed along the line between them (speed of sound 343 m/s). The change is held
between 0.8 and 1.25. A step of more than 120 m/s in one update is a jump (a teleport, a
respawn, a new world), not motion, and gives no pitch change; so does a world reset. All
of it is worked out on the control thread; the audio thread only smooths the pitch it is
given. Sounds that are not placed in the world are never shifted.

The game uses `AcousticSpatializer`: terrain between the sound and the listener, traced
reverb, and measured head filters on headphones when Steam Audio and its filter file are
beside the program. `UseTerrainAcoustics` in `AudioManagerFactory.h` connects it.
`AcousticWorldLink` lets it follow the player from world to world and stops reading a world
that has ended. Without a readable `acoustic_materials.json`, `PanSpatializer` takes over.

Distance lowers the reverb send together with the sound, so the mixer raises the send by
`1 / distance gain`, at most 4 times.

## Sound device

Losing the device does not stop the game or the mixer. The output keeps trying to open the
default device again, and follows a new device or sample rate without a restart. Until then,
the settings screen gives the reason and disables the sound controls.

The settings screen has a level for each of master, music, ambient and sound effects. The ambient
level (`user.audio.ambient`, 0 to 1, default 1 = as authored) scales only the ambient bus; sound
effects still scale it as before.

Settings store `listening` (`automatic`) and `preset` (`stylised_readable`) under `user.audio`.
`automatic` uses headphone sound when the device's name says headset, headphones or
earbuds, and follows a change of device. A name that does not say, or a jack shared with
speakers, counts as speakers. `speakers` and `headphones` are fixed choices.

## Tests without a device

`SoundMixer::MixInto` fills a plain buffer, so tests render and measure it directly.
`test/audio/ScriptedOutputDevice.h` is a fake device that can fail, disappear or change
its rate on command.
