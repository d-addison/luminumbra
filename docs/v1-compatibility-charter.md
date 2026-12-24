# Luminumbra 1.0 compatibility charter

Effective at `v1.0.0`, this charter defines Luminumbra's compatibility
guarantees for the `1.x` release line. It covers saved worlds, modding
surfaces, the native C ABI, the network protocol, supported release platforms,
stability tiers, deprecation windows, and CLI/configuration contracts.

Pre-1.0 releases (`0.x`) remain governed by the versioned format and refusal
rules recorded in [engine-guide.md](engine-guide.md) and the milestones in
[roadmap.md](roadmap.md). Beginning at `v1.0.0`, every `stable` surface listed
below obeys the rules in this charter.

## Summary matrix

| Surface | Tier | 1.0 promise | Breaking changes |
| --- | --- | --- | --- |
| Save format | `stable` | Pre-1.0 saves refused; `1.x` forward-compatible within `1.x` | `2.0.0` only |
| Mod data schemas | `stable` | SemVer 2.0 compatible | `2.0.0` only |
| Luau scripting API | `stable` | SemVer 2.0 compatible manifest entries | `2.0.0` only |
| Native C ABI | `stable` | SemVer 2.0 compatible C procedure tables | `2.0.0` only |
| C++ SDK and engine internals | `experimental` / `internal` | No binary ABI stability; rebuild against matching SDK | Minor or any release per tier |
| Network protocol | `stable` | Same-minor negotiation (`1.X` ↔ `1.X` only) | Minor version boundary for wire changes |
| Release platforms | `stable` | Signed Windows x64 and Linux x64 binaries | `2.0.0` only (with deprecation window) |
| Simulation determinism | `stable` | Exact replay and world hashes across qualified x64 builds | Changes require new pins and compatibility review |
| CLI flags, config keys, exit codes, structured outputs | `stable` | Additive-only evolution within `1.x` | `2.0.0` only |

## Stability tiers

Every public header, schema, script API entry, protocol surface, CLI flag,
configuration key, and machine-readable output belongs to exactly one tier:

| Tier | Guarantee | Change and removal policy | Intended consumers |
| --- | --- | --- | --- |
| `stable` | Covered by SemVer 2.0 compatibility across the `1.x` line | Additive, backward-compatible changes only in minor/patch releases; breaking changes or removals require a deprecation notice and a major release (`2.0.0` or later) | Players, mod authors, server operators, SDK and plugin integrators |
| `experimental` | Published for evaluation and early feedback; not yet frozen | May change or be removed in a minor release with release-note notice; no major-version wait required | Opt-in integrators and test harnesses |
| `internal` | Implementation detail of the engine or its test/tooling suite | May change or be removed in any release without deprecation notice or compatibility shim | First-party engine targets only |

When a surface omits an explicit stability annotation in `1.0` documentation,
headers, or schemas, treat it as `internal` until explicitly promoted to
`experimental` or `stable`.

## Save format

Luminumbra makes a clean save-format break at `v1.0.0`:

- **Pre-1.0 refusal:** Worlds and standalone snapshots created before `v1.0.0`
  are explicitly refused at open/load time with an actionable diagnostic naming
  the obsolete format and advising creation of a new world. There is no silent
  migration and no legacy load fallback, including when obsolete artifacts
  coexist beside current region files.
- **Forward compatibility within `1.x`:** Saves written by a `1.X` release load
  cleanly on any later `1.Y` release where `Y >= X`, preserving authoritative
  world state, edits, clock/ledger state, entities, and embedded presets.
- **Future-version refusal:** Opening a save written by a newer minor version
  (`1.Y` opened by `1.X` where `Y > X`) fails explicitly with an
  unsupported-future-version diagnostic rather than discarding fields or
  partially loading state.
- **Distinct failure classes:** Readers distinguish between (1) obsolete
  pre-1.0 saves, (2) unsupported future versions, (3) corrupt or malformed
  durable data (magic, headers, checksums, compressed payloads, truncation), and
  (4) incompatible configuration or authority markers. Every refusal leaves
  on-disk save files unmodified.
- **Covered artifacts:** World metadata (`world_info.json`), region containers
  (`LMR1`), world manifests, far-LOD payloads (`FSD2`), active-region ledgers
  (`ARL1`), field/energy records (`EFS1`, `FPG1`), plant envelopes, owner
  continuations, and embedded preset identity records.
- **Atomic durability:** Save publication preserves atomic commit and rollback
  semantics so failed saves never corrupt the previously committed world state.

Pre-1.0 identity constants such as `kContainerVersion` (`2`),
`kIndexedMetadataVersion` (`3`), `kTerrainGenerationRevision` (`1`), and
`kAuthorityRulesRevision` (`26`) are documented in
[engine-guide.md](engine-guide.md) and establish the baseline frozen or
cleanly advanced at `v1.0.0`.

### Frozen 1.0 headers

The engine's numeric release version selects the policy. A 0.x build keeps
the existing codecs and refusal in the [engine guide](engine-guide.md).
Starting with 1.0, a recognized legacy header or a zero format major produces
this diagnostic verbatim.

> This world predates the v1.0.0 format and cannot be opened. Create a new world; migration is not supported.

The save version starts at major 1, minor 0. It advances independently of
game releases, terrain revisions, authority rules and individual codec revisions.
A reader refuses a future major or minor before publishing any state.

| Artifact | Frozen representation |
| --- | --- |
| Region | `LMR1`, then the binary prefix fields below, then the existing little-endian `u16` record count, 18-byte directory entries and LZ4 blocks |
| Far-LOD tile | `FSD2`, then the same prefix fields, then the existing tile body starting with the tier byte, including descriptor and brick checksums |
| World manifest | Existing unindexed v1 or indexed v2 schema with integer `format_major`, `format_minor` and `format_crc32` |
| World metadata | Both integer version fields on every present `world_info.json`, including metadata-only worlds |

Immediately after the four magic bytes, each binary file stores the discriminator
`0xffff` (u16), major (u16), minor (u16) and IEEE CRC-32 (u32), all little-endian.
The checksum covers every byte after this 14-byte header. The discriminator
occupies the old codec revision slot so legacy readers reject a stable save.

The manifest is UTF-8 JSON with sorted keys, four-space indentation and one
final LF. Its checksum is the unsigned IEEE CRC-32 of compact, sorted UTF-8
JSON with `format_crc32` omitted and no trailing newline. The 2 MiB limit
includes the checksum and final LF. Readers enforce the canonical bytes.

For a later minor, register each consecutive step with
`SaveFormatRegistry::RegisterMigration`. The registry checks the entire
route, validates the input, runs each step on a private copy and validates
the resulting version and payload before continuing. Only the final bytes
are released to the caller. Publication remains the save transaction's job.
The fixed 1.0 examples and corruption corpus are in
`test/persistence/save_format_v1_freeze_test.cpp`.

## Modding surfaces

Starting at `v1.0.0`, the documented modding surfaces follow SemVer 2.0
(`MAJOR.MINOR.PATCH`), matching the existing manifest parser and resolver
(`ModManifest`, `ModTier`, and `ModVersionMatches` in
`src/luminumbra_common/mods/ModManifest.h`):

- **Data schemas:** Versioned JSON schemas under `docs/schemas/`, mod manifest
  schema v1, and documented content/preset schemas are `stable`. Minor releases
  may add optional fields with safe defaults. Removing, renaming, retyping,
  tightening bounds, or changing the meaning of an existing `stable` field is a
  breaking change reserved for `2.0.0`. Invalid or unknown required inputs fail
  validation explicitly rather than being silently ignored.
- **Luau scripting API:** Every entry published in the active script API
  manifest (see [scripting.md](scripting.md)) is `stable` starting at `1.0.0`.
  Minor releases may add new read-only queries, modules, or optional bindings
  and bump the manifest minor version. Removing bindings, changing signatures,
  changing return types, or altering authoritative behavior requires `2.0.0`.
  Standard libraries remain closed unless explicitly exposed by a versioned
  manifest. Human-readable Lua diagnostic text is not a stable error-code
  contract unless explicitly assigned a stable diagnostic identifier.
- **Residency and determinism:** Mod tiers (`ClientCosmetic`, `SimData`,
  `SimScript`, `SimNative`, and `ClientNative`) preserve their client vs.
  authoritative residency boundaries. Authoritative mods participate in
  deterministic identity validation and cannot bypass peer or replay checks.

## Native ABI

The native C ABI is the sole binary-stable extension boundary across compilers,
standard libraries, and engine patch/minor builds:

- **Versioned C contract:** `include/luminumbra/abi/luminumbra_abi.h`
  (`LUM_ABI_MAJOR` / `LUM_ABI_MINOR`) and companion C procedure tables such as
  `include/luminumbra/abi/body_feature.h` are `stable` starting at `1.0.0`.
- **SemVer rules:** Breaking ABI changes—including changing struct layouts,
  field offsets, calling conventions, exported entry-point signatures, status
  codes, or callback ownership rules—are permitted only when `LUM_ABI_MAJOR`
  advances to `2`.
- **Additive evolution:** Minor releases may append fields guarded by
  `struct_size` negotiation and may expose additional named procedures through
  `LumHostApi::get_proc_address` without breaking compiled `1.0` plugins.
  Plugins declare `required_abi_major` and `min_abi_minor` in `LumPluginInfo`
  and are refused before `init` on incompatibility.
- **Boundary safety:** Only plain sized C buffers and POD types cross the ABI
  boundary. C++ objects, standard-library containers, exceptions, and allocator
  ownership must never cross it. Native plugins remain explicitly opt-in,
  trust-pinned by exact binary hash, and platform-locked.
- **C++ SDK boundary:** C++20 headers and libraries outside the C ABI (such as
  `Luminumbra::SessionHost`, `Luminumbra::Runtime`, and internal headers under
  `src/`) do **not** carry a cross-toolchain C++ ABI guarantee. Consumers of
  C++ targets must build against the matching SDK release and compatible
  toolchain/runtime.

## Network protocol

Multiplayer and lockstep networking use strict **same-minor negotiation**:

- **Compatibility rule:** A `1.X` client connects only to a `1.X` server, and a
  `1.X` lockstep peer connects only to a `1.X` lockstep peer. Patch releases
  within the same minor line (`1.X.p` ↔ `1.X.q`) remain wire-compatible unless
  explicitly invalidated by a security advisory.
- **Explicit mismatch refusal:** Any difference in negotiated protocol version
  or minor compatibility line causes an immediate handshake refusal reporting
  both local and remote versions before simulation ticks advance or
  authoritative state is adopted. There is no silent downgrade, partial join,
  or fallback to unversioned framing.
- **Identity binding:** Alongside the protocol version check, admission
  continues to enforce matching effective simulation configuration
  (`SystemConfigIdentity`) and resolved content/species identity
  (`PresetContentHash`), as specified in
  [development/system-config-identity.md](development/system-config-identity.md).
  The current pre-1.0 baselines (`kLockstepProtocolVersion = 5` and
  `kReplProtocolVersion = 1`) anchor the `1.0` freeze.
- **Replays:** `LREC1` replay artifacts remain bound to their recorded rules,
  configuration, and content identities. Playback refuses incompatible or
  elided-prefix diagnostic recordings explicitly.

### Frozen network frames

Session Hello version 5 ends with a mandatory 24-byte block and a package list
after the retention limits. The block carries the engine major, minor, patch and replication
version as four little-endian unsigned 16-bit integers, then the ordered
authoritative mod-set digest and the rock-kit identity as little-endian
unsigned 64-bit integers. The fields before it already bind the lockstep
version and content hash. An unmodded session uses the dependency solver's
empty-set identity, and a build without kit rocks sends a zero kit identity.

The package list names the [script packages](scripting.md) in
load order. It is a little-endian unsigned 16-bit count of at most 64, and for
each package its id as a string and a 64-bit digest of its content. A session
without packages sends a count of zero.

A Hello of any other lockstep version is refused as soon as its version is
read, with text naming both versions. Lockstep version, replication version,
content identity, mod-set identity, rock-kit identity and the package list must
match in every build.

The freeze follows the engine version, like the save freeze. In `0.x` builds
it is off: the wire versions may still change, and the engine version is sent
but not compared. From `1.0.0` it is on: the build fails if either wire version
differs from its frozen value, and peers must share the same major and minor
version. Patch versions interoperate.

Replication keeps its existing message tags and payloads.

## Supported release platforms

Official `v1.0.0` binary releases support two platforms:

- **Windows x64:** Signed release binaries and runtime packages.
- **Linux x64:** Signed release binaries and runtime packages.

Every official release publishes platform signatures, SHA-256 checksums, a
software bill of materials (SBOM), and build provenance attestations. Matching
configuration, seed, and content identity must produce deterministic
simulation outcomes across signed Windows x64 and Linux x64 builds.

Other operating systems and CPU architectures (including 32-bit platforms,
ARM64, macOS, and unverified custom source builds) are outside the `1.0`
supported release matrix and are treated as `experimental` or unsupported
unless explicitly promoted in release notes. Engine/game ownership boundaries
remain governed by [engine-game-boundary.md](engine-game-boundary.md).

## Packaging and installation

The following policy applies to official 1.0 runtime archives. The separate
source tarball is for building from source. The machine-readable policy lives
in `tools/release/packaging_policy.json`.

| Platform | Runtime archive | Excluded from 1.0 |
| --- | --- | --- |
| Windows x64 | Portable ZIP (`.zip`) | Installer |
| Linux x64 | Gzip tarball (`.tar.gz`) | AppImage |

Verify the download before extracting it. Install each version in a separate
empty directory outside the user data directories. Keep the archive layout
intact, including `bin`, `data`, `res` and the supplied presets in `worlds`.
On Linux preserve executable permissions. Launch `bin/luminumbra_client_app`
or `bin/luminumbra_server_app` (with `.exe` on Windows). Neither package
requires an installation service or system registration.

Portable means the application directory can move. Personal files stay with
the OS account. A future opt-in Windows installer must keep the portable ZIP
available, use its own install directory and leave existing portable copies
and their data untouched. Any future AppImage must meet the same verification
and data-location guarantees before it can join the supported matrix.

### Manual updates

Updates are manual. There are no background checks, downloads or silent
updates. Never extract an upgrade in place over an existing version.

1. Choose the official release tag and your platform. Download the archive,
   the matching `luminumbra-windows.spdx.json` or `luminumbra-linux.spdx.json`
   and its `SHA256SUMS-windows` or `SHA256SUMS-linux` file.
2. Check SHA-256 for the archive and SBOM against that list. On Windows
   use `Get-FileHash -Algorithm SHA256` on each file. On Linux run
   `sha256sum -c SHA256SUMS-linux` in the download directory. A matching hash
   alone cannot establish origin. Confirm signed provenance and the SBOM
   attestation for the archive against the expected tag commit and
   `.github/workflows/release.yml`. The **Verify published release** workflow
   runs `tools/release/verify_release.py` for these checks. Stop if evidence
   is missing, fails verification or refers to a different release.
3. Shut down the client and server. Back up the full save tree and settings.
   Extract the verified version side by side and switch launchers to its
   executables. Keep the old directory until the new version works. Versions
   share user data by default. Never open a world in two processes at once.
   For rollback, restore the matching backup before starting the older version.
   A newer minor release can write worlds that an older release must refuse.

### User data locations

These are the packaged defaults. Each world has its own ID directory under
the listed parent. The client and server use the same account's world catalog.
The settings overlay and disposable shader cache belong to the client.

| Platform | Saved worlds | User settings | Shader cache |
| --- | --- | --- | --- |
| Windows x64 | `%LOCALAPPDATA%/Luminumbra/worlds/saves` | `%APPDATA%/Luminumbra/settings.json` | `%LOCALAPPDATA%/Luminumbra/cache/shaders` |
| Linux x64 | `$XDG_DATA_HOME/luminumbra/worlds/saves` | `$XDG_CONFIG_HOME/luminumbra/settings.json` | `$XDG_CACHE_HOME/luminumbra/shaders` |
| Linux fallback | `$HOME/.local/share/luminumbra/worlds/saves` | `$HOME/.config/luminumbra/settings.json` | `$HOME/.cache/luminumbra/shaders` |

Windows world saves require local NTFS storage, including when overriding
the default. On Linux each missing, empty or relative XDG base falls back
to the corresponding path under an absolute `$HOME`. Without an absolute
save root or required settings location, packaged startup refuses to continue.
Without a cache location, disk caching stays off.

The client's absolute `--save-root` replaces the parent of `worlds/saves`.
`LUMINUMBRA_SHADER_CACHE_DIR` overrides the shader directory itself. Keep both
outside every install directory. The client's `--runtime-root` and server's
`--root` select packaged content. Source builds with binary packaging disabled
can still store worlds under the runtime root. Check for such worlds before
removing an old tree. Pre-1.0 saves remain subject to the save-format refusal.

### Uninstall

Remove only the selected install directory. Uninstall preserves player saves,
worlds and settings by default.

Stop the applications first and check for manually placed files or overrides
inside the directory. Back those up separately. Removing personal data requires
a separate, explicit user action. The shader cache can be cleared independently
while the client is closed and will be rebuilt as needed.

## Cross-platform determinism

For the same seed, resolved content, effective configuration, boot workload
and ordered inputs, Release builds must agree exactly on authoritative replay
checkpoints and world hashes. The four required x64 toolchains are Windows
MSVC, Windows MSYS2 UCRT64, Linux GCC and Linux Clang. A single differing
hash blocks the cut. There is no floating-point tolerance, majority vote or
per-platform baseline. This guarantee excludes render output, timings,
asynchronous streaming arrival order and arbitrary intermediate floats.

`tools/release/v1_determinism.json` freezes the following 1.0 identities.

| Identity | Pin |
| --- | --- |
| Active regions enabled | `kAuthorityRulesRevision = 26` |
| Active regions disabled | `kNonRegionalAuthorityRulesRevision = 21` |
| World hash revision | `1`, corresponding to `luminumbra.persistence.world_hash.v1` and `fnv1a_64_stable_json` |
| Complete ordinary replay with boot descriptor | `LREC1` version `5` |
| Replay of a session with script packages | `LREC1` version `11`, which holds one of the versions `3` to `10` |

The world hash is a 16-digit lowercase hexadecimal checksum. Its canonical
input preserves chunk order, the water cursor when present, and the ordered
wind, weather, aether, scents, ecology and plants slots, followed by any
registered authority contributors. The hash revision identifies this contract
separately from the authority rules negotiated at admission. A change to
either requires explicit compatibility review and renewed qualification.
See the [simulation identity contract](development/system-config-identity.md).

### Floating-point and SIMD rules

The engine's `luminumbra_pin_fp_determinism` sets `-ffp-contract=off` for
GCC and Clang, including UCRT64 GCC, and `/fp:precise` for MSVC. These flags
also reach consumers of inline simulation arithmetic through the libraries.
Implicit fusion can change a binary32 rounding decision and the resulting
authoritative state. The simulation targets keep fast math disabled.

Vendored FastNoise2 uses a separate numeric policy. Terrain and ambient
noise cap x86 FastSIMD dispatch at AVX2 to prevent AVX-512 selection on
newer machines. The AVX2 path fixes the Simplex skew and unskew operation
order and explicitly fuses fractal octave accumulation. The generator uses
`-mavx2 -mfma -fno-associative-math` over the vendor fast-math defaults or
`/arch:AVX2 /fp:precise` on MSVC. The separate `PreciseAVX.cpp` uses vector
division and square root for reciprocal and inverse square root, with
`-mavx2 -fno-fast-math -ffp-contract=off -fno-lto` or
`/arch:AVX2 /fp:precise /GL-`. Lower SIMD fallbacks do not qualify the
AVX2 terrain bit goldens. See the [terrain investigation](msvc-terrain-determinism.md)
for historical compiler differences and the
[release-candidate process](v1-release-candidate-process.md) for the equality gate.

## Deprecation windows

| Tier | Minimum notice | Diagnostic requirement | Removal boundary |
| --- | --- | --- | --- |
| `stable` | At least one full minor release (`1.X` → `1.X+1`) prior to removal | Deterministic warning naming the deprecated item, deprecation release, replacement, and target removal version | Major release only (`2.0.0` or later) |
| `experimental` | Documented notice in release notes for the preceding or changing minor release | Marked as experimental in docs, headers, or load-time diagnostics where applicable | Minor release permitted |
| `internal` | None | None | Any release |

Deprecation warnings use the channel appropriate to the surface: compiler
deprecation attributes for C/C++ headers, validation warnings for schemas and
mod manifests, and stderr/log warnings for CLI flags and configuration keys.

**Security exception:** Critical security or data-corruption defects may
require an immediate incompatible mitigation in a patch release. When invoked,
the release notes state the exception explicitly and the runtime refuses the
unsafe path with a clear diagnostic rather than failing silently.

## Configuration and CLI stability

### CLI flags

- Documented `stable` flags for `luminumbra_client_app`,
  `luminumbra_server_app`, and `asset_processor` retain their names,
  argument arity, parsing rules, and semantics across `1.x`.
- New flags may be added in minor releases with backward-compatible defaults.
- Headless client automation continues to require explicit window and audio
  suppression (`--hidden-window --no-audio`).

### Configuration keys

- Persisted user settings overlays (`user.*` and `settings_schema_version`)
  remain forward-readable across `1.x`. Malformed, unreadable, or unsupported
  future user settings files enter Recovery mode and are never overwritten.
- Simulation (`sim.*`) and rendering (`render.*`) configuration keys retain
  their documented names, defaults, and residency boundaries. Changes to
  effective simulation settings continue to participate in
  `SystemConfigIdentity`.

### Exit-code contracts

| Exit code | Meaning |
| --- | --- |
| `0` | Clean success |
| `2` | Startup, argument, validation, configuration, content, or save/load refusal error (emitted before creating save roots or modifying durable files) |
| `6` | Shipping client refusal of QA-only scenario flags |
| Other non-zero | Reserved for documented runtime or fatal failure classes; automation must treat any undocumented non-zero code as failure |

### Machine-readable output schemas

- Every JSON or structured artifact designated `stable` declares an explicit
  schema identifier and version field.
- Within `1.x`, schema evolution is strictly additive (new optional fields
  only). Existing fields are not removed, renamed, or retyped.
- Unstructured log output and human-readable diagnostic prose are **not**
  stable machine-readable contracts and must not be parsed for control flow.
