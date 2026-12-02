# Native release verdicts

Keep one directory per release version: `v0.3.2/` for a final release or
`v0.3.2-rc.1/` for a release candidate. Each directory holds the unmodified
`luminumbra.verdict.v1` JSON files written by `luminumbra_client_app` capture runs
through `CaptureVerdict::WriteJson`.

Commit the reports through a reviewed PR alongside the gate record. That reviewed
commit is their provenance; the release workflow reads only the tagged tree.
Gate records stay separate at `docs/release-gates/v<version>.json`, outside the
verdict directories. Missing or empty verdict directories refuse release.

The release-records workflow produces these verdict files automatically on the
self-hosted Windows runner and uploads the raw files as run artifacts. Keep the
files unmodified when copying them into the reviewed release records.
