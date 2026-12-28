# Luminumbra 1.0 Security and Robustness Threat Model

This document defines the security threat model, trust boundaries, concrete
in-tree mitigations, fuzzing coverage inventory, third-party license and SBOM
policy, and crash-capture policy for the Luminumbra 1.0 engine.

## Scope and 1.0 Release Gate

Luminumbra processes untrusted external data across four primary runtime
surfaces:

1. **Save loader** — untrusted `.lumsav` archives, world save directories,
   region containers, manifests, embedded presets, and entity/field snapshots.
2. **Network replication and packets** — untrusted TCP, Loopback, GNS, and
   Steam socket frames, lockstep messages, admission handshakes, and
   authoritative replication packets.
3. **Mod loader and asset kits** — third-party prop mod packages, kit
   `manifest.json` files, GLB meshes, texture/material sidecars, and compiled
   asset bundles.
4. **Luau scripting sandbox** — untrusted gameplay sampler expressions,
   ecotope authoring scripts, and prop mod script hooks.

**1.0 release gate rule:** Cutting a 1.0 release requires **zero open P0/P1
security findings**. Any memory corruption, out-of-bounds read/write, sandbox
escape, path traversal outside the active save or asset root, or unauthenticated
remote denial-of-service in a shipping binary is classified as P0/P1 and blocks
release until fixed and locked down with a deterministic regression test.

## Trust Boundaries

| Boundary | Untrusted Input | First Enforcement Point | Failure Behavior |
| --- | --- | --- | --- |
| Save persistence | World save directories, `.lumsav` / `r.<rx>.<rz>.lmr`, `world_info.json`, `world-manifest.json`, `active-regions.arl`, `field-pages.fpg`, `explored-areas.exa`, `discovered-places.dpl`, `plant-entities.json`, `preset.json` | `WorldSaveService`, `SaveTransaction`, `SavedInputLimits`, `PublicationFilesystem` | Refuse load with diagnostic; leave on-disk bytes and in-memory state unmodified |
| Network transport | Raw TCP / UDP / socket byte streams, lockstep inputs/hashes, `REPL1` packets, body protocol frames | `TcpTransport`, `NetSocketsTransport`, `LockstepSession`, `ReplicationAdmission`, `ReplicationEndpoint` | Drop malformed/oversized/out-of-window frames; evict unauthenticated peers after timeout |
| Mod and asset kits | Third-party mod packages, `manifest.json`, `.glb` files, emission/finish sidecars, compiled prop bundles | `PropMods`, `WorldContentKit`, `asset_processor`, `kit_loader`, `tools/assets/asset_kit.py`, `tools/blender/validate_glb.py` | Reject package or asset before GPU/simulation admission |
| Scripting VM | Luau source strings, ecotope `.luau` scripts, prop hook programs | `LuaState`, `EcotopeLuau`, `PropMods::Compile`, `SimScriptHost` | Reject disallowed AST/globals/capabilities at compile time; abort on budget exhaustion |
| Build supply chain | Third-party source pins, vendored headers, host shader tool archives | `tools/security/audit_sbom.py`, `tools/ci/offline_deps.py`, `tools/ci/rmlui_source.py`, `tools/ci/stage_shader_tools.py` | Fail audit or configure before compiling unverified or disallowed third-party code |

## Save Loader Threat Model

### Attack Vectors

- **Decompression bombs and allocation exhaustion:** Crafted `LMR1` region
  containers claiming huge uncompressed sizes or high LZ4 expansion ratios,
  oversized `world_info.json` / `world-manifest.json` / `preset.json` /
  `plant-entities.json` documents, or 32-bit integer overflow in record lengths.
- **Parser stack exhaustion:** Deeply nested JSON objects or arrays in metadata,
  manifests, embedded presets, or plant components.
- **Filesystem escape and symlink/reparse substitution:** Symlinks, Windows
  reparse points/junctions, or `..` traversal components inside a save root
  attempting to read or overwrite arbitrary host files during load, atomic save
  replacement, or rollback.
- **Partial writes and silent corruption:** Torn writes at magic, header,
  manifest, or compressed payload boundaries leaving half-loaded chunk state.
- **Schema and authority skew:** Obsolete pre-v0.3.0 saves, unsupported future
  container/manifest versions, mismatched `terrainGenerationRevision` or
  `authorityRulesRevision`, or tampered embedded presets.

### Concrete In-Tree Mitigations

- **Strict input and work budgets (`src/luminumbra_common/persistence/SavedInputLimits.h`):**
  - `kMetadataBytes`, `kManifestBytes`, and `kPresetBytes` are capped at 2 MiB.
  - `kJsonNestingDepth` is capped at 64 containers and verified in a single
    constant-space pass (`JsonDepthAllowed`) before JSON parsing.
  - `kWorldNameBytes` and `kWorldSeedBytes` are capped at 4 KiB;
    `kPlantFileBytes` at 256 MiB (`kPlantComponentBytes` 1 MiB,
    `kPlantComponentAggregateBytes` 128 MiB).
  - `kRegionRecordBytes` is capped at 64 MiB per record; aggregate per-region
    decompression work is capped at `kRegionReadWorkBytes` (1 GiB) and checked
    in 64-bit arithmetic (`RegionFileLengthAllowed`) before buffering payloads.
  - `FPG1` field-page files are bounded at 64 MiB with an 8-byte FNV-1a-64
    footer covering all preceding bytes.
  - `OwnerContinuation` biped/rigid records enforce 4096 bytes per canonical
    state, 64 KiB per scalar, 1 MiB combined owner data, and 1536 KiB encoded
    record limits with a 64-bit FNV-1a checksum.
- **Hardened filesystem boundary (`src/luminumbra_common/persistence/PublicationFilesystem.h`, `SaveTransaction.cpp`):**
  - All persistence filesystem queries route through `PublicationFilesystem`
    rather than raw `std::filesystem` calls, refusing symlinks and Windows
    reparse points.
  - Indexed saves stage changes through a versioned undo journal and publish
    the snapshot index last; failed precommit saves restore the prior committed
    tree without partial adoption.
- **Format and identity verification (`WorldSaveService.cpp`, `WorldClockAuthority.h`):**
  - Strict magic and container/payload checks (`LMR1` v2, `FSD2` v3, `ARL1`,
    `FPG1`, `EFS1`), `terrainGenerationRevision` = 1, `authorityRulesRevision` =
    24, and canonical-JSON FNV-1a verification for `presetFormat: 1`.
  - Obsolete and future versions are refused explicitly with zero disk mutation.

## Network Replication and Packet Threat Model

### Attack Vectors

- **Oversized or truncated framing:** Malicious length prefixes attempting giant
  allocations, negative/overflowing sizes, or mid-frame truncation stalls.
- **Unauthenticated connection and slow-loris exhaustion:** Remote peers opening
  TCP sockets and never completing the version-4 Hello handshake or sending
  mismatched simulation configuration / preset identities.
- **Receive-loop starvation and memory flooding:** A peer streaming continuous
  frames, duplicate/stale/far-future ticks, or conflicting hashes to monopolize
  server tick time or grow retained queues without bound.
- **Wire codec confusion and unnegotiated tags:** Struct-padding/endianness
  hazards, non-finite floating-point injection, or sending body protocol tags
  (`0x10..0x17`) on connections that did not negotiate them or on the wrong
  delivery channel.
- **Replay recorder disk/RAM exhaustion:** Triggering unbounded memory or disk
  growth in lockstep desync capture during sustained traffic.

### Concrete In-Tree Mitigations

- **Bounded wire framing and fixed-point codecs (`src/luminumbra_common/net/LockstepSession.cpp`, `ReplicationProtocol.h/.cpp`):**
  - Hard 64 MiB transport frame ceiling (`kMaxFramePayloadBytes`), with
    overflow-checked `SnapshotEncodedSize()` computed before any allocation.
  - Explicit little-endian, length-prefixed wire formats with zero struct
    padding; positions and angles are quantized to integer millimetres and
    milli-radians.
- **Admission and handshake timeout (`ReplicationAdmission.cpp`, `LockstepSession.cpp`):**
  - Hello v5 binds effective simulation configuration and `PresetContentHash()`;
    mismatched horizons, cadences, budgets, or presets fail before tick
    admission.
  - Runtime and soak TCP slots release peers that fail to complete a matching
    Hello within 10 seconds.
- **Derived retention and bounded per-call receive work (`MessageReceiveQueue.h`, `ReplicationEndpoint.cpp`):**
  - Input and checkpoint hash retention windows are derived from negotiated
    horizons (`L = 2 * horizon_max`, `W = kReceiveQueueFrameLimit + C + 1`) and
    checked for byte overflow at handshake.
  - Every `Handshake`, `PumpTick`, `Disconnect`, and replication receive call
    enforces a shared work budget of at most 1024 receive polls and 256 KiB of
    delivered payload bytes; server receive pumping rotates the first client on
    each call.
  - Body protocol tags (`0x10..0x17`) are refused unless negotiated and enforce
    strict reliable vs. unreliable delivery channels (`BodyTagIsReliable`).
- **Bounded replay recording (`LockstepSession.cpp`):**
  - `QueuedReplayRecorder` / `BoundedReplayRecorder` uses preallocated ring
    slots, caps outstanding work at 4096 ticks and `max(64 MiB, T)` bytes, caps
    disk segments, and latches overload cleanly without altering simulation or
    exhausting storage.
- **Local-only server discovery (`DiscoverySocket.cpp`, `DiscoveryHost.cpp`, `ServerBrowser.cpp`, `DirectoryMain.cpp`):**
  - Off by default. Every discovery socket refuses peers outside private, link-local and
    loopback ranges and sends with an IP hop limit of 1.
  - Fixed-size datagrams, strict decoding, capped tables and budgets per source and in
    total bound the work of beacons, probes and directory requests. Probe replies are never
    larger than the challenge.
  - Directory writes need a per-endpoint random token that is unrelated to reconnect
    credentials and is never logged or listed. Tests compare every discovery message with
    one built from its public fields, so no other session data can enter one. The protocol is plaintext, so a server refuses to
    send its token to another machine without `--directory-plaintext`.
  - Beacons, listings and probe replies are unauthenticated. Someone on the same network
    can forge them, and Hello admission still decides every join.
- **Session links (`SessionLink.cpp`, `SessionProof.cpp`):**
  - Every session frame after the opening is encrypted and authenticated with keys made for that
    connection. On a link that keeps its order, as TCP does, a frame that is changed, shortened,
    repeated or out of order ends the link. On one that does not, a repeated, very old or plain
    frame is dropped, a lost one goes unnoticed by the link, and a changed one ends it.
  - A player's proof or signature covers the connection, the challenge, the whole request and the
    world, so neither a recording nor a relay can take the player's place.
  - The host is not authenticated. A false host can pose as another one to a new player and then
    sees all that this player does there. A player that reconnects during its visit notices, because
    the false host cannot prove that it knows the credential. Somebody on the way can cut or delay a connection, and sees
    the addresses, the times and the sizes of the frames.
  - **Limits before admission (`SessionJoin.cpp`):** no frame of a player may be larger than about
    6 KiB, and a larger one is refused before anything is allocated for it. One address gets four
    waiting connections and four places. A connection has five seconds to encrypt its link, and the
    oldest idle one gives way to a new one. This stops one careless or hostile computer. It
    does not stop somebody with many addresses, who can still fill the waiting connections and
    every free place, because a host lets in anybody who has the same version and content. Players
    behind one shared address share its limits, and somebody there can use them up.
  - **Credentials** belong to whoever has them. The host accepts a new one only after the player
    answered on the same connection, and that ends the older ones. Loading an older save brings back
    the credentials of that time. The save itself holds none, only the salts they are made from.
  - **Key files (`PrivateKeyFile.cpp`):** `session_host.key` makes every credential of its host, and
    `player.key` is the player on every host. They are made for their user alone, whole or not at
    all, and links are refused. Other programs of the same user can still read them, and they are
    not encrypted on the disk. A file system without permissions, such as FAT, cannot close them.
  - **Linking players:** a player shows one public identity per seed and preset, before it knows
    whether it can trust the host. Two hosts of worlds with the same seed and preset can find out
    that they had the same visitor. Hosts of different worlds cannot, except by the address.

## Mod Loader and Asset Kit Threat Model

### Attack Vectors

- **Path traversal and link escape in manifests:** Kit `manifest.json` entries
  referencing absolute paths, `..` parent traversal, Windows drive letters or
  reserved device names, or symlinks escaping the kit directory.
- **Malformed GLB and geometry bombs:** Truncated GLB headers/chunks, invalid
  accessor/bufferView indices in `cgltf`, excessive triangle/joint/morph counts,
  NaN/Inf coordinates, or degenerate/non-orthonormal transform frames.
- **Tier escalation and unauthorized state mutation:** A `ClientCosmetic` mod
  attempting to influence gameplay load ordering, register simulation slots, or
  escalate script capabilities beyond approved policy grants.
- **Tampered mod payloads:** Modified asset or script bytes diverging from
  approved delivery/authority digests.

### Concrete In-Tree Mitigations

- **Kit path and geometric admission (`src/luminumbra_client/app/WorldContentKit.cpp`, `tools/assets/asset_kit.py`):**
  - `GlbPath()` restricts GLB paths to relative `.glb` paths of at most 8
    segments and 255 characters whose segments begin with lowercase ASCII
    alphanumerics, rejecting `.`, `..`, absolute paths, and unsafe characters.
  - Shared `asset_kit.v2` limits enforce finite coordinates within
    `[-100, 100]` m, orthonormal right-handed frames, triangle budgets per LOD,
    at most 32 footprint vertices, and at most 16 bundles.
- **GLB and sidecar validation (`tools/blender/validate_glb.py`, `tools/asset_processor.cpp`, `tools/kit/KitLoader.cpp`):**
  - Validates GLB magic, version 2, JSON/BIN chunk bounds, `cgltf_validate`,
    max 128 joints per skeleton, max 64 morph targets, finite vertex attributes,
    and strict emission/glass finish sidecar schemas.
- **Mod tier isolation and digest pinning (`src/luminumbra_common/mods/PropMods.cpp`):**
  - Strictly enforces `SimData`, `SimScript`, and `ClientCosmetic` package tier
    invariants and verifies SHA-256 `Fingerprint()` against explicit `PropPolicy`.
  - Forbids any `ClientCosmetic` package from introducing load-order edges or
    dependencies that delay or alter `SimData` or `SimScript` resolution.
  - Enforces aggregate limits (max 32 packages, 4096 members, 16 GiB total,
    1 MiB JSON, 256 MiB per asset) and verifies per-binding capability bitmasks
    against both slot definitions and policy grants.

## Luau Scripting Sandbox Threat Model

### Attack Vectors

- **Host escape via standard libraries or loaders:** Calling `io.*`, `os.*`,
  `package.*`, `debug.*`, `ffi.*`, `load`, `loadstring`, `loadfile`, `dofile`,
  `require`, `rawget`, `rawset`, `getmetatable`, `setmetatable`, or accessing
  `_G` / `_ENV` to reach host memory, filesystem, or OS commands.
- **Cross-state contamination and builtin tampering:** Mutating shared host
  tables (such as `world.sample_energy_field` or `math.*`) or leaking globals
  between independent VM instances.
- **Nondeterminism injection:** Calling `math.random`, `os.time`, `os.clock`, or
  generalized `for..in` table iteration that exposes hash-table order.
- **CPU and memory denial-of-service:** Infinite loops, deep recursion, or
  unbounded table/string allocations inside authored scripts or mod hooks.

### Concrete In-Tree Mitigations

- **Gameplay sampler VM (`src/luminumbra_common/scripting/LuaState.cpp`, `LuaApiManifest.cpp`):**
  - Creates a bare Luau VM with zero standard libraries, loaders, or
    environment bindings; installs only the two manifest-audited read-only entry
    points (`sample_energy_field` and `world.sample_energy_field`).
  - Applies `luaL_sandbox()` to freeze builtin tables and `luaL_sandboxthread()`
    to isolate each VM instance's mutable globals.
  - Strict argument count and type checking (`luaL_checktype(..., LUA_TNUMBER)`).
- **Ecotope authoring VM (`src/luminumbra_common/world/EcotopeLuau.cpp`):**
  - Pre-compilation AST visitor (`AuthoringSubset`) rejects any global read
    other than `ecotope`, rejects all `for..in` loops, and rejects embedded NUL
    bytes before emitting bytecode.
  - Runs under a bounded custom allocator (2 MiB maximum) and a Luau step
    callback enforcing a 200,000-instruction execution ceiling, exposing only
    explicitly seeded `ecotope.random(seed, index)`.
- **Prop mod script host (`src/luminumbra_common/mods/PropMods.cpp`, `SimScriptHost.h`, `SimCommandBuffer.h`):**
  - Closed, non-recursive straight-line parser limited to 64 KiB source,
    16,384 compiled instructions, and eight explicit operations (`state.get`,
    `rng.next`, `state.set`, `drive.request`, `verb.request`, `port.emit`,
    `timer.schedule`, `feedback.request`).
  - Executed via `SimScriptHost::Run` with strict per-call (`4096` fuel, `16`
    queries, `8` draws, `8` commands) and per-tick (`32` calls, `131072` fuel,
    `512` queries, `256` commands) limits; emitted proposals are buffered in
    `SimCommandBuffer` and revalidated by the engine before next-tick
    application.

## Fuzzing Targets and Coverage Inventory

Every untrusted input surface is backed by deterministic adversarial corpus
harnesses exercised under ASan/UBSan CI lanes and structured for libFuzzer-style
byte-stream feeding. Any crash, sanitizer finding, or policy bypass discovered
during fuzzing must be minimized and added to the corresponding regression
corpus before closing the finding.

| Target ID | Surface | In-Tree Harness / Corpus | Attack Classes Covered |
| --- | --- | --- | --- |
| `save-loader-corruption-corpus` | Save loader | `test/persistence/save_load_corruption_corpus_test.cpp`, `test/persistence/persistence_hardening_test.cpp`, `test/persistence/world_open_refusal_test.cpp` | Bit-flipped LZ4 payloads, multi-offset truncation, JSON depth/size caps, schema skew, symlink/rollback refusal |
| `network-wire-framing` | Network replication & packets | `test/net/tcp_frame_bounds_test.cpp`, `test/net/message_receive_queue_test.cpp`, `test/net/runtime_tcp_hello_test.cpp`, `test/net/BodyWireRoundTrip_test.cpp` | Oversized/truncated TCP frames, Hello v4 admission & timeout, receive-work saturation, malformed replication/body wire bytes |
| `server-discovery` | LAN beacons, probes & directory requests | `test/net/server_discovery_directory_test.cpp`, `test/net/discovery_sockets_test.cpp` | Malformed, truncated and oversized datagrams and requests, forged sources, floods, wrong tokens |
| `kit-glb-manifest` | Mod loader & asset kits | `test/client/world_content_kit_test.cpp`, `tools/assets/test_asset_kit.py`, `tools/blender/test_validate_glb.py`, `tools/assets/test_validate_prop_container.py` | Kit `manifest.json` path traversal, geometric bounds, corrupt GLB chunks/accessors, prop container & sidecar refusals |
| `luau-sandbox-escape` | Luau scripting sandbox | `test/scripting/lua_sandbox_escape_test.cpp`, `test/scripting/lua_api_manifest_gate_test.cpp`, `test/common/Ecotope_test.cpp`, `test/scripting/SimScriptDeterminism_test.cpp` | Disallowed stdlib/loader probes, builtin immutability, cross-state isolation, AST subset rejection, instruction/memory caps |

## Third-Party License and SBOM Policy

- **Permissive OSS allowlist only:** Shipping and build-time third-party
  dependencies declared in `THIRD_PARTY_LICENSES.md` must resolve to an
  approved permissive SPDX identifier (`MIT`, `MIT-0`, `Apache-2.0`,
  `BSD-2-Clause`, `BSD-3-Clause`, `Zlib`, `FTL`, `Unlicense`, `CC0-1.0`, `ISC`,
  `BSL-1.0`, `0BSD`, `CC-BY-4.0`). Dual-licensed libraries such as FreeType
  (`FTL OR GPL-2.0-or-later`) are consumed strictly under their permissive
  license election (`FTL`). Copyleft-only (`GPL-*`, `LGPL-*`, `AGPL-*`),
  unknown, or empty license declarations fail the audit.
- **Immutable source pinning:** Every declared third-party dependency across
  `vendor/`, `cmake/`, `src/luminumbra_common/CMakeLists.txt`,
  `tools/ci/deps-lock.json`, `vendor/rmlui/rmlui-6.1-source.json`, and
  `vendor/shader-tools.lock.json` must carry an immutable pin (40-hex commit
  hash, 64-hex SHA-256 digest, or lock-verified release version tag). Moving
  branch references (`main`, `master`, `HEAD`, `devel`, `refs/heads/*`) are
  refused. See [dependency-source.md](dependency-source.md).
- **Deterministic SBOM generation and verification:**
  - `tools/security/audit_sbom.py` (`--check`, `--write-sbom <path>`) audits
    all pinned third-party dependencies, verifies the license allowlist, checks
    this threat model and its fuzz-target inventory, and emits a deterministic
    SPDX-2.3 JSON SBOM.
  - `tools/release/generate_sbom.py` and `tools/release/validate_sbom.py`
    generate and schema-validate per-file release package inventories.
- **Proprietary and build-only boundaries:** The Valve Steamworks SDK
  (`vendor/steamworks`) is proprietary and never committed or redistributed.
  Optional Windows GameInput (`cmake/gameinput.cmake`) compiles only the
  SHA-256-verified MIT loader source and never bundles Microsoft's
  redistributable runtime. Host shader tools (`vendor/shader-tools.lock.json`)
  are build-only and never linked into shipping binaries.

## Crash-Capture Policy

Crash capture follows the hardened, bounded design specified in
[crash-capture-qualification.md](crash-capture-qualification.md):

- **Bounded async-signal-safe POSIX handling:** The dedicated server installs
  crash capture once on its entry thread with per-thread `sigaltstack`
  isolation, rejects cross-thread reinstallation, and bounds retained targets
  to at most eight distinct report files without dynamic allocation or locks in
  the signal handler.
- **Exclusive, non-aliasing report creation:** Crash reports
  (`luminumbra-crash-report v1`) are created exclusively (`crash-<pid>.txt` /
  `crash-<pid>-<suffix>.txt`, up to 1024 candidate probes) without truncation
  and detect replaced/removed files by file identity to prevent symlink or
  hard-link clobbering.
- **Windows SEH and WER settling:** Module and unwind facts are cached before
  publishing the first handle; qualification dump collection locks shared dump
  directories, waits for closed writers and a 1-second stability window, hashes
  candidates in full with SHA-256, and publishes artifacts via atomic rename.
- **Privacy and operator custody:** Crash reports, core dumps, and debugger
  logs may contain local filesystem paths and process memory values. They are
  written only to explicit local paths when configured and are never uploaded
  or transmitted automatically without explicit operator consent.
