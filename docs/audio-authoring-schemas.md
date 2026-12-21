# Audio authoring schemas

Audio authoring manifests describe client-side environmental audio packs using
closed JSON Schemas (Draft 2020-12) under `docs/schemas/`. Every schema pins
`tier` to `client_cosmetic` so packs stay in render/client residency and never
enter simulation authority or `world_hash`. Private production banks remain
external to this repository.

## Schemas

| Schema file | `schema` constant | Purpose |
| --- | --- | --- |
| `docs/schemas/acoustic-profile.v1.schema.json` | `luminumbra.acoustic_profile.v1` | Reverb parameters, low-pass cutoff, occlusion gain, and reserved `impulse_response` slot |
| `docs/schemas/ambient-layer.v1.schema.json` | `luminumbra.ambient_layer.v1` | Looping ambient beds, fades, spatial attenuation, day/night curve, and seasonal weights |
| `docs/schemas/weather-loop-set.v1.schema.json` | `luminumbra.weather_loop_set.v1` | Weather loop entries mapped to intensity ranges, pitch bounds, and reverb boosts |
| `docs/schemas/thunder-profile.v1.schema.json` | `luminumbra.thunder_profile.v1` | Propagation speed, distance attenuation, ambient duck floor, and distance-band variants |
| `docs/schemas/audio-bank-manifest.v1.schema.json` | `luminumbra.audio_bank_manifest.v1` | Pack bank manifest declaring sample rate, streaming mode, events, and companion manifest lists |

All five schema identifiers are registered in `kClientCosmeticAudioSchemas` in
`src/luminumbra_common/mods/ModManifest.h`. Companion `mod.json` files inside an
audio pack must declare `luminumbra.mod.manifest.v1` with
`tier: "client_cosmetic"`, and packs may not contain paths under `sim/`.

Existing runtime manifests under `data/audio/` keep using the legacy format
validated by `tools/audio/bank_validate.py`.

## Known mix buses

Bus fields accept the six client mix buses defined in
`src/luminumbra_client/audio/IAudioManager.h`:

- `master`
- `music`
- `sfx`
- `ambient`
- `events`
- `ui`

## Reserved impulse response slot

`luminumbra.acoustic_profile.v1` includes an optional, validated
`impulse_response` object so future convolution reverb can be combined with
algorithmic library reverb without breaking the schema:

- `path`: relative POSIX `.wav` path contained strictly within the pack root
  (no absolute paths, backslashes, drive prefixes, `..` traversal, or symlinks).
- `sample_rate`: one of `8000`, `16000`, `22050`, `24000`, `32000`, `44100`,
  `48000`, or `96000` Hz, verified against the WAV header.
- `channels`: integer in `[1, 8]`, verified against the WAV header.
- `gain_db`: optional finite trim in `[-60, 24]`.
- `blend_mode`: optional `replace`, `combine`, or `early_only`.

## Pack validator

`tools/audio/validate_audio_pack.py` validates audio authoring packs using only
the Python 3.10+ standard library with explicit UTF-8 reads and deterministic
sorted traversal:

```sh
python3 -I -B tools/audio/validate_audio_pack.py <pack-dir>
python3 -I -B tools/audio/validate_audio_pack.py <pack-dir> --json
```

The validator rejects:

- missing required fields, unknown extra fields, and duplicate JSON keys;
- non-`client_cosmetic` tiers or any `sim/` path inside the pack;
- unknown mix buses, non-finite numbers (`NaN`, `Infinity`), booleans in numeric
  slots, and out-of-range gains or parameters;
- asset or `impulse_response` paths escaping the pack root or traversing
  symlinks;
- invalid or truncated WAV headers, unsupported sample rates, sample-rate
  mismatches, and channel-count mismatches;
- inverted distance, intensity, pitch, or low-pass ranges;
- unresolved `acoustic_profile_id` references and duplicate IDs.

## Public synthetic pack

`test/fixtures/audio_pack/` contains valid checked-in JSON manifests covering
all five schemas plus a `client_cosmetic` `mod.json`. Because this repository
does not track binary audio files, `test/fixtures/audio_pack/make_audio_pack.py`
generates the matching deterministic 0.05 s, 48 kHz, mono PCM16 sine-tone and
impulse WAV payloads using Python's `wave` and `struct` modules:

```sh
python3 -I -B test/fixtures/audio_pack/make_audio_pack.py <temp-pack-dir>
python3 -I -B tools/audio/validate_audio_pack.py <temp-pack-dir>
```

`tools/audio/test_validate_audio_pack.py` materializes the pack into a temporary
directory, verifies deterministic output and C++/Python schema parity, and tests
each validation refusal independently. For playback defaults and startup policy,
see [audio-release-policy.md](audio-release-policy.md).
