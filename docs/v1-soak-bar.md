# 1.0 soak bar

The 1.0 soak bar defines the multi-hour populated stability, memory, frame pacing,
and owner playtest sign-off requirements that must pass together before cutting a
1.0 release. The authoritative threshold table lives in
`config/v1-soak-bar.json` (`schema: "luminumbra.v1_soak_bar.v1"`), and the
standalone evaluator lives in `tools/perf/v1_soak_bar.py`.

This gate complements the shorter traversal drift checks in
[far-streaming-budgets.md](far-streaming-budgets.md) and the per-pass timings in
[performance.md](performance.md) by requiring sustained multi-hour populated runs
in both single-player and multiplayer alongside explicit owner sign-off.

## Required soak profiles and thresholds

Both profiles are required and must execute against a populated world
(`populated: true`) with zero crashes, zero hangs or watchdog trips, and zero
desyncs.

| Criterion | Single-player (`single_player`) | Multiplayer (`multiplayer`) |
|---|---:|---:|
| Minimum run duration | 2.0 h | 2.0 h |
| Minimum memory samples | 12 | 12 |
| Minimum memory sample span | 1.5 h | 1.5 h |
| Maximum RSS growth slope | 8.0 MiB/h | 10.0 MiB/h |
| Maximum heap growth slope | 4.0 MiB/h | 5.0 MiB/h |
| Peak RSS cap (`max_rss_mib`) | 4096.0 MiB | 4096.0 MiB |
| Maximum crashes (`max_crashes`) | 0 | 0 |
| Maximum hangs (`max_hangs`) | 0 | 0 |
| Maximum desyncs (`max_desyncs`) | 0 | 0 |
| Frame pacing p95 (`p95_frame_ms`) | 22.0 ms | 24.0 ms |
| Frame pacing p99 (`p99_frame_ms`) | 33.3 ms | 33.3 ms |
| Maximum frame hitch (`max_hitch_ms`) | 100.0 ms | 120.0 ms |

## Memory growth slope measurement

Each profile records a time-ordered `memory_samples` array of objects with
`elapsed_seconds`, `rss_mib`, and `heap_mib`. Timestamps must be nonnegative and
nondecreasing, with at least `min_rss_samples` samples spanning at least
`min_sample_span_hours`.

`tools/perf/v1_soak_bar.py` converts each sample timestamp to hours
(`t_i = elapsed_seconds / 3600.0`) and computes the ordinary least-squares linear
regression slope in MiB/h independently for RSS and heap:

```text
slope = sum((t_i - mean_t) * (y_i - mean_y)) / sum((t_i - mean_t)^2)
```

Peak RSS is the maximum across all sampled `rss_mib` values and any optional
high-water `peak_rss_mib` field recorded for the profile. Both the computed
slopes and the peak RSS must stay at or below the configured caps.

## Owner playtest sign-off checklist

Passing automated telemetry alone is insufficient. Every 1.0 soak evaluation
requires an owner playtest sign-off (`owner`, `recorded_at`, and `verdicts`) with
non-empty observation notes and a `pass` verdict on every required checklist
item:

| Item ID | Category | Criterion |
|---|---|---|
| `visual_composition` | `visual` | Composed world lighting, terrain continuity, foliage, water, and UI remain coherent without visual artifacts |
| `audio_coherence` | `audio` | Ambient soundscape, spatial cues, and mix transitions stay clean without dropouts, clipping, or stuck voices |
| `gameplay_feel` | `feel` | Movement, camera response, interaction latency, and multiplayer responsiveness feel steady across the full session |

The sign-off block may be embedded under `owner_playtest_signoff` inside the
soak record (`schema: "luminumbra.v1_soak_record.v1"`) or supplied separately
with `--signoff` (`schema: "luminumbra.v1_soak_signoff.v1"`), never both at once.

## Running the validator

Validate the shipped threshold configuration:

```sh
python3 -I -B tools/perf/v1_soak_bar.py --check-config --config config/v1-soak-bar.json
```

Evaluate a recorded soak run (with embedded sign-off or `--signoff`):

```sh
python3 -I -B tools/perf/v1_soak_bar.py \
  --evaluate soak-record.json \
  --config config/v1-soak-bar.json \
  --json-out soak-evaluation.json
```

Exit codes:

- `0`: Configuration is valid (`--check-config`) or every profile threshold and
  owner playtest sign-off verdict passed (`--evaluate`).
- `1`: Evaluation completed on valid inputs, and one or more criteria failed;
  each failure is emitted as a structured refusal entry in `refusals`.
- `2`: Invalid arguments, unreadable or malformed JSON, or invalid schema.

See [engine-guide.md](engine-guide.md) for how soak evaluation fits into the
broader runtime and qualification documentation.
