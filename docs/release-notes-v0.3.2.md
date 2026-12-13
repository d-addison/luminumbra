# Luminumbra v0.3.2 release notes

v0.3.2 is the performance-overhaul release. It follows v0.3.0; no v0.3.1 release
was published, and its planned work shipped here. It covers about 920 merged pull
requests, too many to list on the release page. See
[CHANGELOG.md](https://github.com/d-addison/luminumbra/blob/v0.3.2/CHANGELOG.md)
and the [full comparison with v0.3.0](https://github.com/d-addison/luminumbra/compare/v0.3.0...v0.3.2)
for the complete list.

## Highlights

- Structural performance work on terrain meshing, rendering passes and the shader
  program cache, with per-pass GPU timers and release performance observations.
- Moonlit night and civil twilight now render within the release visual gates.
- Packaged binaries find their installed runtime resources, and release smoke runs
  use the game asset pack.

## Release provenance

- Every release asset has a build provenance attestation from the tag's Release
  workflow. The source archive and both platform packages carry SPDX SBOMs and
  SHA256SUMS.
- Native release gates (Linux and Windows qualification, visual verdicts and
  performance observations) are recorded on `main` and attested by the Release
  records workflow before the tag is cut.
- For this release only, the owner approved reusing existing qualification runs
  and granted gate exemptions. The release records list them.

## Known issues

Open follow-ups are tracked on the
[v0.3.3 milestone](https://github.com/d-addison/luminumbra/milestone/11).
