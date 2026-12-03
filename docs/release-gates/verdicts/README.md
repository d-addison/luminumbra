# Native release verdicts

Keep one directory per release version: `v0.3.2/` for a final release or
`v0.3.2-rc.1/` for a release candidate. Each directory holds the unmodified
`luminumbra.verdict.v1` JSON files written by `luminumbra_client_app` capture runs
through `CaptureVerdict::WriteJson`, plus exactly one passing `smoke.json` using
`luminumbra.smoke.v2` from the automated native Windows smoke (gate 6). The smoke
record requires Windows platform metadata and identifies the copied client by
SHA-256 and size, bound to the qualified commit.

Commit the reports through a reviewed PR alongside the gate record. That reviewed
commit is their provenance; the release workflow reads only the tagged tree.
Gate records stay separate at `docs/release-gates/v<version>.json`, outside the
verdict directories. Missing or empty verdict directories refuse release.

The release-records workflow produces the capture verdicts and calls the reusable
`native-smoke.yml` workflow on the self-hosted Windows runner. It requires job
success, output `result=pass` and record validation before accepting gate 6
evidence. Both producers upload their raw files as run artifacts. Keep the
files unmodified when copying them into the reviewed release records.

The external verifier requires a real, non-symlink verdict directory whose JSON
file names and bytes exactly match this version's directory in the expected tagged
commit, and validates those tagged reports through the capture or smoke schema.
Package verification validates smoke when present but does not require it; release
qualification and records assembly/apply require the passing smoke record.

The validator recomputes twilight, clear moon-night luma and weather churn from
the frame records with the engine's math, including the twilight passages,
weather eligibility and ground-band diagnostics. Reports require `weather_pin`
(`clear` or `none`), matching the twilight check's pin in timelapse mode, and each
frame requires `ground_band_luma` (null or a finite number in [0, 255]).
Reported values and twilight passage fields must match the recomputed values;
floating measurements use relative and absolute `math.isclose` tolerance `1e-9`
to allow decimal rounding. Integers, booleans, strings and nulls match exactly by
type. Statuses come from exact recomputed values and must all be `pass`. Values
outside that tolerance or differing statuses refuse release.
