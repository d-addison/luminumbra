# Voice Packs {#audio-voice-packs}

A voice pack holds spoken lines as data: compressed audio, a small binary performance
file per line (mouth channels, events, word timing, a caption window and a contour) and
three manifests. The engine and the tools know no language, no voice names and no text.
Everything below is generic; a pack supplies the content.

Status of the pieces (see issue #3055 for the slice list):

| Piece | Where | State |
|-------|-------|-------|
| Pack, voice-set and performance validation | `tools/audio/voice_pack.py`, `voice_perf.py` | Tools, tested |
| Binary performance format, writer, Python reader | `tools/audio/voice_perf.py` | Tools, tested |
| Export with FLAC and a loudness value per clip | `tools/audio/voice_export.py`, `flac_codec.py`, `voice_loudness.py` | Tools, tested |
| C++ performance reader, lazy clip store with a memory limit | `src/luminumbra_client/audio/VoicePerformance.*`, `VoicePackStore.*` | Code, needs a build and its tests |

## Pack folder

```
<pack>/
  pack.json            luminumbra.voice_pack.v1
  voices.json          luminumbra.voice_set.v1
  lines/<id>.flac      mono, 16 bit, 48 kHz
  lines/<id>.perf      binary performance file (below)
  text/<locale>.json   luminumbra.locale.v1, captions keyed by text_key
```

File names come from the clip id (`^[a-z][a-z0-9_]{0,63}$`, and not a Windows device name:
`con`, `prn`, `aux`, `nul`, `com1`-`com9`, `lpt1`-`lpt9`). A pack never names a path, so
a hostile manifest cannot point outside its folder. Any file in `lines/` that no clip
lists is refused (`stray-file`).

`pack.json` fields: `schema`, `pack_id`, `revision`, `sample_rate` (48000),
`loudness_meter`, `loudness_ref_lufs`, `loudness_tolerance_lu`, `peak_ceiling_dbfs`,
`max_clip_ms`, `resident_limit_bytes`, `locales`, and `clips[]` with `id`, `line`, `take`,
`kind`, `voice`, `mask`, `feeling`, `frames`, `audio_sha256`, `perf_sha256`,
`loudness_lufs`, `peak_dbfs`. Fields are closed: an unknown field is refused.

`voices.json` lists each voice with the mouth `channels` and `masks` it uses, and optionally
`mask_filters` (see "Mask filters"). A clip's performance must carry exactly its voice's
channels (`missing-channel`, `extra-channel`). A take slot is a voice, a line, a mask and a take number:
a masked variant of a line (or another voice speaking the same line) may reuse the take numbers of the base rendering, and two clips of the same voice in
one slot are `duplicate-take`.

Run the validator with `python3 tools/audio/voice_pack.py PACK_DIR [--decode] [--json]`.
Without `--decode` it checks structure, hashes and the performance files. With `--decode`
it also decodes every clip, compares the frame count, re-measures the loudness and checks
that no sample is full scale. Finding codes: `bad-schema`, `bad-field`, `duplicate-id`,
`duplicate-take`, `duplicate-voice`, `duplicate-channel`, `duplicate-mask`,
`unknown-voice`, `unknown-mask`, `clip-too-long`, `limit-too-small`, `loudness-off`,
`peak-too-high`, `missing-file`, `hash-mismatch`, `stray-file`, `bad-audio`,
`frames-mismatch`, `decode-failed`, `loudness-measure`, `clipped`, `bad-performance`,
`duration-mismatch`, `performance-mismatch`, `missing-channel`, `extra-channel`,
`missing-text`, `bad-text`, `unreadable-json`, and the caption timing codes below.

## Loudness

Every clip is stored at the pack's reference loudness (default -24 LUFS, tolerance 0.3 LU,
sample peak at most -2 dBFS). The meter is the engine's `LoudnessMeter` (ITU-R BS.1770-4,
400 ms blocks every 100 ms, absolute gate -70, relative gate -10 LU), mirrored in
`voice_loudness.py`.

The pack states `loudness_meter: "bs1770-4-dual-mono"`: the value is what the meter reads
when the mono clip is fed to both channels, which is how a mono clip is heard on stereo
speakers. `LoudnessMeter` fed the mono clip as one channel reads **3.0103 LU lower**. A
consumer that re-measures with the engine meter must account for that or feed two
channels. The engine states the offset once (`kVoiceDualMonoOffsetDb`,
`PackLufsToEngineMonoLufs`), `ParseVoicePackManifest` refuses a pack whose `loudness_meter`
is another meter, and the engine tests check the convention against `LoudnessMeter` on a
tone.

## Performance file (`.perf`), version 1

Little-endian throughout. No padding, no alignment. Integers only, so a file reads back to
the same values it was written from. Maximum file size 262144 bytes.

Header, 48 bytes:

| Offset | Type | Field |
|-------:|------|-------|
| 0 | char[4] | magic `LVPF` |
| 4 | u16 | version (1) |
| 6 | u16 | flags (must be 0) |
| 8 | u32 | duration_ms (1..60000) |
| 12 | i16 | gain_cdb, centi-decibels applied on top of the pack level |
| 14 | u16 | distance_dm, decimetres the line was performed for |
| 16 | u8 | level_pct, 0..100 |
| 17 | u8 | reserved (0) |
| 18 | u16 | string index: voice |
| 20 | u16 | string index: mask, 0xFFFF for none |
| 22 | u16 | string index: feeling |
| 24 | u16 | string index: text key |
| 26 | u32 | caption start_ms |
| 30 | u32 | caption end_ms |
| 34 | u16 | contour hop_ms (0 when there is no contour) |
| 36 | u16 | string count (at most 64) |
| 38 | u16 | channel count (at most 16) |
| 40 | u16 | event count (at most 1024) |
| 42 | u16 | word count (at most 512) |
| 44 | u16 | contour sample count (at most 4096) |
| 46 | u16 | reserved (0) |

After the header, in this order and with nothing between:

1. **String table**: per string a u8 length (1..64) and that many ASCII bytes. Strings are
   unique and every one is referred to at least once. Written in first-use order: voice,
   mask, feeling, text key, channel names, then each event's source and style.
2. **Channels**: per channel u16 name index, u16 key count (1..2048), then per key a u32
   time in ms and a u16 value in permille (0..1000). Key times strictly increase and do not
   pass the duration.
3. **Events**: per event u32 start_ms, u32 end_ms, u16 source index, u16 style index (0xFFFF
   for none). 12 bytes each, ordered by start.
4. **Words**: per word u16 index, u16 beat, u32 start_ms, u32 end_ms. 12 bytes each, ordered
   by start.
5. **Contour** (only when the sample count is not 0): `n` i16 pitch values in centi-semitones,
   then `n` i16 loudness values in centi-decibels, one per `hop_ms`. The last sample time
   `(n-1) * hop_ms` does not pass the duration.

Every span has `start <= end <= duration`. A reader checks each count against its limit
and against the bytes left before it allocates or loops, refuses reserved fields that are
not zero, an unknown magic or version, a string that is not ASCII, a duplicate or unused
string, a string index outside the table, and bytes left over after the contour.

The Python reader/writer is `tools/audio/voice_perf.py`; the C++ reader is
`VoicePerformance.cpp`. Both read the same golden bytes in their tests.

## Caption timing

A caption window and its word times are checked against the sound, not only against each
other. The validator (and the exporter, which reports it per clip) anchors on the **last
audible sample**: the last sample whose absolute value is within 40 dB of the clip's peak
(`LAST_AUDIBLE_DB` in `voice_pack.py`). Without decoding it checks one rule that needs no audio;
with `--decode` it checks three more:

| code | rule | limit |
| --- | --- | --- |
| `caption-before-words` | the caption ends before its last word ends | none (any overrun) |
| `word-after-voice` | the last word ends after the last audible sample | 200 ms (`WORD_LATE_MS`) |
| `caption-ends-early` | the caption ends before the last audible sample | 100 ms (`CAPTION_EARLY_MS`) |
| `dead-tail` | the clip runs on after the last audible sample | 600 ms (`DEAD_TAIL_MS`) |

The rules are one-sided on purpose. A voice often ends with a breath or a decay that is quieter
than the anchor, so a last word that ends well *before* the last audible sample is normal; a
word that ends well *after* the voice has stopped is a timing defect (the words are not where
the sound is, and the mouth and the reveal would run past it).

The limits were chosen from the 156 clips of the first real pack (a synthetic pack cannot say
what real speech does). Measured with the anchor above: last word end minus last audible
sample, from -392 ms to +1108 ms with a median of +23 ms, 95th percentile +93 ms, 99th
percentile +433 ms; clip end minus last audible sample, from 101 ms to 1208 ms, median 154 ms,
95th percentile 303 ms, 99th percentile 533 ms; caption end minus last word end, 100 ms to 350 ms
(median 100 ms); caption end minus last audible sample, from -42 ms upward. So the 200 ms word limit
passes all but four of the 156 clips (+420, +424, +445 and +1108 ms), the 100 ms caption limit
leaves room for the earliest caption seen (-42 ms), and the 600 ms dead-tail limit flags one clip.
Those findings (five, on four clips) are real alignment defects in that pack's source, to be fixed there, not
limits to widen.

## Export

```
python3 tools/audio/voice_export.py SOURCE_DIR OUT_DIR --pack-id ID [--locale en-US] [--revision 1] [--clamp] [--report FILE]
```

`SOURCE_DIR` holds `<id>.wav` (mono, 16 bit, 48 kHz) and `<id>.json` (`performed_line.v1`)
per line. The audio is not changed; it is encoded to FLAC, decoded again and compared
sample for sample, measured, and written with its `.perf` file. The report gives clip
count, byte sizes, the loudness error against the reference and, with `--clamp`, what was
cut. The exit code is 1 when any clip breaks a rule (including the caption timing rules above,
listed per clip in the report).

A source in an odd shape (a missing field, a wrong type, null where a list belongs) is a
rejected line with the reason, not a crash. If the export fails part way, or nothing could be
exported, the files and folders it created are removed and no manifest is written, so a
half-pack never stays behind.

- **Ids**: a source id may have capitals; the pack id is the lower-cased id. Two sources that
  differ only by case are refused.
- **Times past the clip end** are refused. `--clamp` cuts an event or caption end to the
  clip end, drops an event that starts after it, replaces a channel key after the end by a
  key at the end holding the interpolated value, and cuts contour samples past the end. Each
  kind of cut is counted in the report so the source can be fixed at its origin.
- **Quantisation**: seconds become milliseconds, mouth values permille, level percent,
  distance decimetres, gain and contour centi-units. The report states the largest rounding
  error of the sources it read.
- **Authoring-only fields** (how a line was acted, measurement notes, seeds and so on) are
  not exported.

FLAC is written by `tools/audio/flac_codec.py` (fixed predictors, Rice coding, MD5 and CRCs
checked on read) because the repository has no FLAC encoder and the CI images carry no
`ffmpeg` or `flac`. The game decodes the clips with the existing `SoundFileDecoder`
(miniaudio).

## Memory limit

`pack.json` states `resident_limit_bytes` (default 24 MiB, at most 256 MiB: the engine does
not take a larger promise from a pack) and `max_clip_ms` (default 12000). The limit has to
hold one longest clip as decoded 32-bit float samples plus the most memory one parsed
performance can take (1 MiB, `kVoicePerfMaxResidentBytes`; the worst legal file takes about
0.5 MiB); the validator refuses a smaller one (`limit-too-small`) and so does
`ParseVoicePackManifest`. The manifest text may be 16 MiB in both readers.

`VoicePackStore` counts, per resident line, what the line really holds: the decoded samples at
the capacity of their vector (a decoder that over-allocates is trimmed first), the parsed
performance with its vectors and strings (`ResidentBytes`, larger than the packed file),
and the object that carries them.
A line is loaded on first request and kept in least-recently-used order. Before the
decoder runs, the line's whole footprint is reserved, unused lines are dropped oldest
first to make room, and if the lines still held by callers leave too little room the
request fails with `OverLimit` and nothing is dropped. So the counted bytes, which include
a line being decoded, never pass the limit; `Stats().peak_resident_bytes` records the
highest value seen. A line is "in use" while any caller holds the handle that `Acquire`
returned. A decoder that fails, throws, returns another length or channel count or returns
non-finite samples leaves nothing behind. The decoder's own working buffers are not
counted.

`Acquire` decodes on the calling thread and loads one line at a time; the game loop is not
to call it. A line that is already resident is returned at once, also while another line
is being decoded.

The store checks the performance file against the manifest (duration equal to the frame
count at 48 kHz rounded to milliseconds, same voice, mask and feeling). It does not hash
the files. Pack hashes are checked by `voice_pack.py` only; the client trusts the bytes it
reads, and no installed-pack check of the hashes exists yet.

The decoder is bounded too: the FLAC reader (`MakeSoundFileDecoder`) takes a frame limit
(default 300 s of audio; the pack passes `max_clip_ms` at 48 kHz), reads at most one frame past
it and refuses the file, so a hostile file cannot grow the buffer beyond the limit. The
resident limit must hold one longest clip, its largest performance **and** the object that
carries them (`kVoiceClipObjectMaxBytes`, 4096; `limit-too-small` in the validator).

## Hearing a line (`SpeechSound`, `SpeechPlayback`)

A spoken line is a sound of the sound mixer, not a second player. `WithSpeechSlots(library)`
adds eight events, `speech.slot.0` to `speech.slot.7`, to a `SoundLibrary` (through
`SoundLibrary::Extended`): role Voice, so the Dialogue bus, its cap of eight, priority 224,
its level of -24 LUFS and the ducking of beds are the engine's defaults, spatial, one
instance per slot. Each slot's one recording is a *lent* path (`lent:speech/<n>`): the clip
store never decodes it. The player lends the decoded line with `SoundClipStore::Lend` before
`Play` and takes it back with `Recall`. The lent clip is a shared pointer. When the sound is gone the player recalls it and the mixer
keeps it in a graveyard until the **audio thread has rendered `kRetireBlocks` (3) more blocks**,
counted by an atomic the audio thread advances at the end of each block, never by wall time or
by update count: a stalled or stopped device keeps every recording until the mixer is
destroyed, and the audio thread never locks, allocates or frees. `~SpeechPlayback` stops its
voices and recalls its clips without waiting. A line is not started while
`SpeechPlayback::kMaxRetiredClips` (16) recordings still wait in the graveyard (counted as
`audio_behind`).

Loudness: the mixer levels a one-shot by `level_lufs - peak_lufs` of its recording, and the
store measures `peak_lufs` as the loudest 400 ms. For speech the whole line has to land at the
level, so `VoicePackStore::Acquire` sets the clip's levels to the loudness of the whole line
(`MeasureWholeLine`) before it hands the line out. The performance's `gain_cdb`
is the sound's `gain_db`. An offline render of a line is within 0.5 LU of
`level_lufs + gain_db`.

`SpeechPlayback::Say` queues a line by its index in the pack (any thread). A worker thread
loads it through `VoicePackStore::Acquire` (decoding never happens on the control thread; with
`SpeechConfig::worker = false`, `Update` loads, for tests). A new line of the same speaker
ends that speaker's earlier line. `Update(dt)` runs on the control thread after the mixer's
own calls and returns, for every line playing, a `SpeechFrame`, and the caption when the line
reaches `caption_start_ms`. `SpeechCounters` counts lines said, started, finished, dropped
(queue full), failed to load, without a free slot and refused by the mixer. Nothing in these
classes knows a speaker, a word or a language: a speaker is a number the caller chooses, and
the caption text is looked up by the `text_key` in the performance in the table read from
`text/<locale>.json` (`ParseVoiceCaptions`).

A line ends one of two ways. When the sound is gone and the last position seen, plus the update's
time and `kEndSlackS` (30 ms), reaches the line's duration, it **ended naturally**: its last frame
is at the duration, so the last events, words and mouth values fire, and a caption whose first
crossing is in that last frame is still sent. Otherwise it was **interrupted** (a newer line of the
speaker, a stolen voice, a stopped mixer): the frame has `interrupted` set, `finished` is set, and
nothing fires beyond where the line was (`SpeechCounters::interrupted`). A caption is sent at
most once per line.

Words are revealed by their order in the performance. The receiver splits the caption text into
words itself and the player assumes the two counts are equal; it does not check (a text with a
double space, a no-break space or a script without spaces would show its words early or late),
and the validator does not check the text against the words either. `word_ms` is counted from
the caption start, so a caption that starts late after a game hitch still gets its whole window.

## The playback clock

`SoundMixer::PlayClock(handle)` is where the sound is *in the recording*: the audio thread
publishes, after each block, how many frames of each voice it has rendered, with the id of the
sound it belongs to; the control thread reads that. It is the clock of the mouth, the breath
and the caption words, not the frame time, so they stay with the sound when the game stalls.
It is as fine as a block (`kMixBlockFrames`, 10 ms) and does not include the output buffer, the
limiter's look-ahead or the device's own delay, so it runs a little ahead of what is heard. Until
the audio thread has rendered the sound (a spatial sound starts on the second update) it is the
control thread's estimate, and `from_audio` is false.

`SpeechClock` turns a position into a `SpeechFrame`: every channel at that time (linear
between keys, held before the first and after the last), the events that have started (each
once), how many words have started, whether the caption is up (from `caption_start_ms` up to
`caption_end_ms`), and whether the line has finished. A position never goes back, and one that
is not a finite number is ignored. The last frame of a line is at its duration, so the
words and the mouth do not stop short of the file.

## Word timing in subtitles

`SubtitleQueue::PushTimed(category, speaker, text, window_s, word_reveal_s)` takes the ages
at which the words appear (`SpeechCaption::word_ms` / 1000: the start of each word counted
from the start of the caption). The cue lasts exactly `window_s`, at most 12 s, with no minimum:
it never outlives `end_ms`. Words show in order; a word with no time appears with the last
timed one; a time past the window is pulled into it. `FormatSubtitleCue` shows the words
reached. `Push` without timing is unchanged: the whole text, one second at least.

## The guard

`tools/audio/check_speech_no_names.py --pack DIR` reads the voice ids and caption keys (and,
with `--kinds all`, masks, channels, feelings and line ids) out of a pack and fails if one is
written in speech code, tests, tools or this document. It carries no name; it is the pack
that supplies them. The report hides the names (first letter and length) unless `--show`.
It cannot see a name that the pack does not list, and the vocabulary kinds are opt-in because
a pack may use ordinary words, which cannot be told from code words.

Matching is on words, not on characters: text is split into words at case changes (`CamelCase`,
also after a digit) and at anything that is not a letter or digit, and a name is found when one to
eight neighbouring words, joined, equal it. Neighbours may be separated by up to eight characters
of whitespace, quotes, `+`, `_`, `.`, `-` or backslash. So `Name`, `name_x`, `NAME`, `na me` and
`na-me` all find `name`, while `names`, `name2` and pieces far apart do not. The guard exits 2, not 0, when it could not look: the chosen kind has
no name in the pack, every name was too short or allowed, there were no files to scan, or the scanned
text was empty. A guard that scanned nothing must not read as clean.

## No names in the engine

Pack, voice, channel, mask, feeling and event names are data. Engine code, tests and this
document contain none of a real pack's names, words or text; the tests build a small
synthetic pack of tones themselves (`tools/audio/voice_pack_fixture.py`).

## Choosing a take (`VoiceTakeChooser`)

A line can have several takes: clips of one voice with the same `line` and mask. Two voices may
speak the same line id; their takes are separate sets and never mix. `VoiceTakeChooser(manifest,
seed, base_mask)` indexes them once and `Choose(voice, line, mask, speaker, feeling)` returns one:
never the take that speaker played last for that voice, line and mask (when the voice has another), one whose
`feeling` matches the one asked for when there is one, otherwise a random one from a seeded
generator (SplitMix64), so the same seed and requests give the same takes in a replay. Mask
variants are separate sets, not takes of the base line. When the pack has no clip of the line in
the asked mask the base rendering is chosen and `needs_runtime_mask` is set, so the caller puts
the runtime filter on it. `base_mask` is the pack's unmasked rendering (empty when clips without a
mask); a request with no mask asks for it. The last-played table holds 4096 entries; when it is full
the entry added first is dropped: the worst result is one repeated take for that speaker, never a
refused line. The caller finds the filter with the voice of the chosen clip (`clips[choice.clip].voice`). The chooser is not
thread safe and not wired into the game yet; the caller (not this class) decides the speaker,
mask and feeling.

## Mask filters (`VoiceMaskFilter`, `voice_mask_fit.py`)

A mask is played as its own rendered clips or, when the pack has none for a line, as the base
rendering through a runtime filter: `voices.json` gives a voice, per mask, `mask_filters`:

```
"mask_filters": { "<mask id>": { "pitch_ratio": 0.9, "lowpass_hz": 2500, "gain_db": -4 } }
```

with `pitch_ratio` 0.5..2 (playback rate: slower and darker together, like a slower tape; the
mixer reads a clip played faster than 1 without an anti-alias filter, so content above 24 kHz /
ratio folds back, which for speech clips at a ratio near 1 is below hearing and at 2 is the
limit we accept, because a filter measured on a real pair is expected to sit near 1),
`lowpass_hz` 200..20000 (20000 is open) and `gain_db` -24..12; all three are required, the mask
must be one the voice declares, and `voice_pack.py` and `ParseVoiceMaskFilters` refuse anything
else. In the engine the speech slots carry a low-pass curve on the Cover parameter (open at 0,
200 Hz at 1; `CoverForLowpassHz` gives the exact inverse), `ApplyVoiceMaskFilter` multiplies the
request's pitch, adds the gain and raises Cover to the mask's cutoff (a Cover already on the request that is further closed is kept), and `SpeechRequest::mask_filter` does this when the
line starts. Clock and captions run in line time, so a slowed line still ends where its file
ends.

The numbers are fitted, not typed: `tools/audio/voice_mask_fit.py --voice ID --mask ID --pair
BASE.wav MASKED.wav [--pair ...] [--into voices.json]` takes pairs of renderings of the same
words with the same acting (mono, 16 bit, 48 kHz) and sets `pitch_ratio` to the ratio of their
lengths, then the cutoff and gain that bring the resampled base's third-octave spectrum closest to
the masked one (least squares in dB, with the engine's one-pole magnitude). It then checks the
emulation on every pair: duration within 5 % and spectral centroid within 15 %. Exit 0 fitted and
verified, 1 when the filter cannot reproduce the pair (nothing is written), 2 bad input.
