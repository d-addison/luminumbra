# Changelog

## v0.3.2 — in preparation

- Add instanced oriented-box deferred decals and data-driven prop stamps with a schema-validated manifest, receiver classes, a per-frame cap and a quality setting; scenes without decals render byte-identically (issue #2748, see docs/decals.md).
- Reduce volumetric tile render vertices from 28 to 12 bytes and optimize terrain triangle/cache order (issue #1418).
- Refuse scheduled-weather recording and lockstep workloads that LREC1 versions 7/8 cannot reconstruct, and reject non-default workload options during scheduled playback (issue #1152).
- Prewarm the luminance meter program and reduction buffer during world entry so enabling metered exposure later avoids a shader compile hitch (issue #1416).
- Stream plain-JSON terrain snapshot samples into native arrays while preserving fallback decoding and complete-load validation.
- Make `--net-host` listen only on the address given by `--host`. The default `127.0.0.1` now
  accepts only the same computer; hosting for other computers needs `--host 0.0.0.0` or one
  of the server's addresses. This also applies to `--udp` and `--steam` hosts (issue #83).
- Add opt-in LAN server discovery (`--lan-announce`, `--lan-discover`), registration with
  a separate directory service on Linux and Windows, and a server browser API for client
  screens. Rows show the world name (`--world-name`), human and bot counts, and whether new
  players are accepted. Discovery stays on the local network (issue #83).
- Make terminal Hello refusals stop input admission and simulation while allowing pending connected handshakes to retry.

## v0.3.1 — in preparation

- Development continues on top of v0.3.0.

## v0.3.0 — 2026-10-16

- Enable all shipping simulation/render SystemConfig gates in compiled and
  packaged defaults, plus rendering and ordinary client audio defaults. Explicit
  false config values, renderer overrides and saved user settings remain honored;
  debug toggles, Vulkan, Steam and GNS remain opt-in.
- Default server autosave to 9000 ticks (five minutes at 30 Hz); zero disables it.
  Capture and determinism fixtures explicitly retain 30-tick autosaves.
- Default replication to acknowledged deltas and radius-3 chunk AOI, with explicit
  full-snapshot and AOI opt-outs.
- Bind TCP admission, lockstep and replay to effective simulation configuration
  and resolved preset content, including exact biome/structure dependency bytes
  consumed from an immutable snapshot. Runtime/soak TCP Hello has a 10-second
  deadline and releases expired slots (issue #315). Lockstep Hello is
  version 4 and validates admission limits. Complete LREC1 output remains byte-identical
  at version 3; diagnostic suffixes with an elided prefix use version 4. Replay readers
  accept both versions; older layouts are refused.
- Add revision-7 preset defaults while retaining revision-6 omission semantics.
  Current-format saves lacking embedded presets for the eight packaged
  names resolve to frozen revision-6 copies; new saves embed resolved choices.
- Check shipping simulation budgets for default, archipelago and mountains with
  complete stage/total coverage; historical gates-off workloads remain explicit.
- Retain v0.3.1 scope for regional plants/water continuation (issue #242) and FW S8
  saved-world far authority. Production far authority remains fixture-only with
  an explicit renderer unavailable/refusal diagnostic. Regional continuation
  performance/default enablement remains v0.4.0 (issue #320).

Current-candidate results are pending native verification. Source landing does
not establish native render, save/load, networking or audible qualification.
See [release notes](docs/release-notes-v0.3.0.md) for the full included scope,
obsolete-world format break and publication gate.
