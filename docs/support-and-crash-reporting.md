# Support, crash reporting, and diagnostic log bundles

This document defines the crash report flow, local diagnostic log bundle
contracts, privacy and redaction rules, and the `1.x` release support and
End-of-Life (EOL) policy for Luminumbra.

Security vulnerabilities follow `SECURITY.md` and must be reported through
GitHub Private Vulnerability Reporting rather than public issues. General
contribution rules live in `CONTRIBUTING.md`.

For dedicated-server crash capture qualification and OS dump-collection
mechanics, see [crash-capture-qualification.md](crash-capture-qualification.md).
For runtime architecture and configuration details, see
[engine-guide.md](engine-guide.md).

## End-to-end crash report flow

Luminumbra handles crashes and hangs strictly on the local machine. There is no
automatic background upload, crash-reporting daemon, or telemetry endpoint.

The lifecycle has four stages:

1. **Capture (local, automatic on fault or opt-in for frame diagnostics)**
   - **Dedicated server and shared capture (`src/luminumbra_common/core/CrashReport.h`, `src/luminumbra_common/core/CrashReport.cpp`):**
     Installs once on the process entry thread and writes a plain-text report
     using header `luminumbra-crash-report v1` into `--crash-dir`, else a
     nonempty `LUMINUMBRA_CRASH_DIR`, else `logs/crash` under the working
     directory (`src/luminumbra_server/ServerCliOptions.h`).
     - Files are created exclusively without truncation as `crash-<pid>.txt`
       (or `crash-<pid>-<suffix>.txt` on collision, up to 1024 candidate names).
     - Reinstalling into a previously used directory with unchanged file
       identity reuses the existing descriptor/handle and preserves its header,
       contents, and offset. At most 8 distinct report targets are retained
       until process exit so an in-flight handler can finish writing; further
       new targets are refused with a stderr diagnostic.
     - **POSIX:** Installs a 64 KiB `sigaltstack` on the entry thread only
       (cross-thread reinstallation is rejected with a stderr diagnostic).
       Captures `SIGSEGV`, `SIGABRT`, `SIGFPE`, `SIGILL`, and `SIGBUS` using a
       lock-free, allocation-free, async-signal-safe `CrashSink` with a
       1024-byte fixed buffer. Records signal number/name, `si_code`,
       `fault_address`, and on x86_64/aarch64 Linux `pc` and `sp`. It does not
       unwind the stack inside the signal handler; full stacks come from core
       files or an external debugger. After flushing, it restores default
       disposition and re-raises the original signal.
     - **Windows:** Uses `SetUnhandledExceptionFilter` with pre-cached main
       module name/base/size and `ntdll.dll` unwind entry points resolved once
       before publication. Records `exception_code`, `exception_address`,
       `thread_id`, cached module name/base/RVA, and up to 64 unwound frames on
       AMD64 via `RtlLookupFunctionEntry` and `RtlVirtualUnwind`. Returns
       `EXCEPTION_CONTINUE_SEARCH` so Windows Error Reporting (WER) LocalDumps
       can produce a dump.
   - **Client application (`src/luminumbra_client/app/CrashHandler.h`, `src/luminumbra_client/app/CrashHandler.cpp`):**
     Uses `--crash-dir` (default `<root_dir>/build/debug/crashes` in
     `src/luminumbra_client/core/RuntimeScenarioConfig.cpp`).
     - **Windows crash:** The one-shot unhandled-exception filter flushes
       `logs/luminumbra.log`, writes `crash-<timestamp>.txt` (exception code,
       faulting address, `rip`/`rsp`/`rbp`, up to 64 frames via `StackWalk64`
       with `DbgHelp` symbol names, and `module+0xRVA` offsets), records the
       exception code via `RuntimeStateRecorder::mark_unhandled_exception`,
       writes `luminumbra-<timestamp>.dmp` via `MiniDumpWriteDump`, and flushes
       the log again. Sibling threads entering concurrently park so the first
       writer finishes cleanly.
     - **Non-Windows client crash:** `InstallRuntimeCrashHandler` records the
       `RuntimeStateRecorder` pointer so `--forced-crash` plumbing stays uniform
       (raising `0xE0000001u` on Windows or `SIGABRT` elsewhere). Native core
       files and external debuggers provide full stacks on POSIX.
     - **Main-thread hang watchdog (opt-in via `--hang-watchdog-seconds`):**
       When armed (default `0`, disabled), writes `<crash_dir>/hang-<ts>.txt`
       with raw, allocation-free file calls. On Windows it also invokes
       `rundll32.exe comsvcs.dll,MiniDump` to write `hang-<ts>.dmp`, waiting up
       to 30 s with shutdown cancellation (`CancelPendingHangReport`).
   - **Session log (`src/luminumbra_common/core/Log.cpp`):**
     Always writes the current session to `logs/luminumbra.log` (truncated on
     startup so it reflects the session that crashed). Warnings and errors flush
     immediately; buffered messages flush at least once per second.
   - **Portable Windows render crash bundle (`tools/perf/render_crash_bundle.py`):**
     For automated Windows render-failure captures, builds a self-contained
     directory with `manifest.json` (`luminumbra.render_crash.v1`),
     `exception.dmp`, and retained binary/symbol files under `image-NNN/`.
   - **Frame diagnostic bundle (`src/luminumbra_client/rendering/DiagnosticCapture.h`, `src/luminumbra_client/rendering/DiagnosticCapture.cpp`):**
     Strictly opt-in via `--capture-diagnostics` or `LUMIN_CAPTURE_DIAGNOSTICS=1`
     (with optional `--capture-probe=X,Y`). Disabled is a complete no-op.
     Admitted only for `world_visual_sweep`, `--frame-scan`, or
     `--render-benchmark` paired with `--render-benchmark-screenshot`.

2. **Local inspection (offline, user-controlled)**
   - Inspect `logs/luminumbra.log` and the generated `crash-*.txt` or
     `hang-*.txt` file in the configured crash directory before sharing.
   - On Windows MinGW builds, resolve `module+0xRVA` frames in
     `crash-<timestamp>.txt` to `file:line` offline using
     `tools/gates/symbolize-crash.ps1 -CrashFile <path> -Exe <path>`
     (which invokes `addr2line` and `objdump`).
   - For hang dumps on Windows, inspect locally with a debugger (for example
     `cdb -z hang-<ts>.dmp -c "~*k; q"` with matching PDB beside the
     executable).
   - For portable render crash bundles, verify integrity offline with
     `python3 tools/perf/render_crash_bundle.py --bundle <dir>`.
   - Review and redact any sensitive text (see Redaction and sanitization below)
     before copying excerpts into an issue.

3. **Submission (strictly opt-in)**
   - Open a GitHub issue using `.github/ISSUE_TEMPLATE/crash-report.yml`
     ("Crash Report").
   - Paste only the relevant, sanitized excerpts from the crash report and
     session log, plus the version, platform, component, and reproduction steps.
   - Do **not** attach full raw memory dumps, unredacted core files, saved
     worlds containing private data, or complete binary archives to public
     issues. If a maintainer explicitly requests a larger artifact for a
     reproducible defect, share only the minimum needed files over an agreed
     private channel.
   - For suspected security vulnerabilities (including memory corruption that
     appears externally exploitable), follow `SECURITY.md` instead of filing a
     public issue.

4. **Triage (best-effort maintainer workflow)**
   - Luminumbra is an owner-maintained project; triage and response times are
     best-effort (consistent with `SECURITY.md` and `CONTRIBUTING.md`).
   - Triage priority order:
     1. Security vulnerabilities reported privately via `SECURITY.md`.
     2. Reproducible data-loss, save-corruption, or startup-refusal bugs on the
        current supported `1.x` release line.
     3. Reproducible client or dedicated-server crashes with a matching
        `luminumbra-crash-report v1` or symbolized `crash-<timestamp>.txt`
        record and clear reproduction steps.
     4. Non-fatal rendering, audio, or performance regressions with an opt-in
        diagnostic bundle or benchmark capture.
     5. Incomplete reports (missing version, platform, or reproduction steps),
        which receive a request for minimal missing details and may be closed
        if they remain unreproducible.

## Local diagnostic log bundle contents, layout, and bounds

"Diagnostic log bundle" in Luminumbra refers to three distinct, bounded local
artifact sets. None of them is uploaded automatically.

### 1. Crash and session log artifacts

| Artifact | Location / naming | Format / schema | Bounds and limits |
| --- | --- | --- | --- |
| Session log | `logs/luminumbra.log` | Plain UTF-8 text (`[YYYY-MM-DD HH:MM:SS.mmm] [level   ] msg`) | Truncated on each run; current session only |
| Server/shared crash report | `<crash_dir>/crash-<pid>.txt` (collision: `crash-<pid>-<suffix>.txt`) | `luminumbra-crash-report v1` text (`program`, `pid`, signal or exception fields, optional frames) | Up to 1024 collision suffixes; max 8 retained targets; 1024-byte `CrashSink` buffer; max 64 unwound frames on Windows AMD64; 64 KiB POSIX `sigaltstack` |
| Client crash trace (Windows) | `<crash_dir>/crash-<timestamp>.txt` | Plain text with exception code, faulting address, `rip`/`rsp`/`rbp`, symbolized stack, `module+0xRVA` | Max 64 frames via `StackWalk64`; 512-char symbol buffer; one-shot handler |
| Client minidump (Windows) | `<crash_dir>/luminumbra-<timestamp>.dmp` | Windows `MiniDumpWriteDump` (`MiniDumpNormal` for exceptions) | Created only on Windows client crash; no full-memory dump |
| Hang report | `<crash_dir>/hang-<ts>.txt` (and Windows `hang-<ts>.dmp`) | Plain text header (`heartbeat`, `stalled`, `pid`) + optional mini-dump | Raw allocation-free writes; Windows helper wait bounded to 30 s and cancellable; `MAX_PATH` checked at arm time |

### 2. Opt-in frame diagnostic bundle (`DiagnosticCapture.h/.cpp`)

Enabled only by `--capture-diagnostics` or `LUMIN_CAPTURE_DIAGNOSTICS=1` for
admitted capture drivers. Written beside an existing completed capture file
(`<capture>`) and its manifest (`<manifest>`, max 1 MiB). All leaf filenames
must be 1..1024 bytes with no path separators or control characters.

| Member | Encoding / schema | Purpose |
| --- | --- | --- |
| `<capture>.albedo.pfm` | PFM `PF` float32, little-endian (`-1.0`), bottom-first rows | Linear unlit RGB albedo |
| `<capture>.normal.pfm` | PFM `PF` float32, little-endian (`-1.0`), bottom-first rows | Decoded signed view-space XYZ normal |
| `<capture>.depth.pfm` | PFM `Pf` float32, little-endian (`-1.0`), bottom-first rows | Raw hardware depth (including reversed-Z) |
| `<capture>.material.pfm` | PFM `Pf` float32, little-endian (`-1.0`), bottom-first rows | Integral G-buffer material ID (`0..255`) |
| `<capture>.ids.bin` | Binary `LVID` version `1`, little-endian `u32` width/height + `RGBA32UI` pixels | Draw index, mesh index, LOD (`0..255`), `ownership \| (pass << 8)` |
| `<capture>.draws.json` | JSON array/object from `DiagnosticDrawTable::json()` | Capture-local draw and mesh provenance table |
| `<capture>.probe-X-Y.json` | JSON schema `1` (only when `--capture-probe=X,Y` is passed) | Single-pixel top-left coordinate inspection; non-finite values serialized as JSON `null` with `non_finite: true` |
| `<capture>.diagnostics.json` | JSON schema `1`, `status: "complete"`, `surface: "deferred_only"`, camera matrices, `encodings`, `files`, `unsupported_producers` | Completion metadata, staged as `.pending` and published atomically last |

Size and resource bounds enforced by `DiagnosticCapture.cpp`:

- At most **8** bundle members per capture.
- Extent limits: **1..16,384** pixels per axis and at most **16,777,216** total pixels.
- Aggregate staging budget: **512 MiB** (reserving **64 MiB + 4 KiB** overhead for draw/coverage JSON, metadata, and codec scratch).
- Existing capture manifest: **1 MiB** maximum.
- Destination reservation uses exclusive creation (`CREATE_NEW` / `wbx`) and identity-checked rollback via `CreatedWorldArtifacts`; pre-existing files are never overwritten.

### 3. Portable Windows render crash bundle (`tools/perf/render_crash_bundle.py`)

Used by automated Windows render diagnostics and verified offline with
`--bundle` or `--artifacts`:

| Member | Format / schema | Bounds and limits |
| --- | --- | --- |
| `manifest.json` | JSON schema `luminumbra.render_crash.v1` | Max **1 MiB**; SHA-256 checksums, thread/exception/register data, module versions, symbol identity (`pdb` or `embedded_dwarf`) |
| `exception.dmp` | Windows minidump (`MDMP` signature) | Max **64 MiB**; requires threads, modules, and exception streams; no full-memory dump |
| `image-NNN/<filename>` | Retained executable, graphics DLLs, and symbol candidate | Max **512** modules, max **32** retained files, max **512 MiB** total image bytes, **1 MiB** copy blocks; path-free leaf filenames only |

## Redaction and sanitization guarantees

Luminumbra separates what code enforces automatically from what users must
sanitize before voluntarily submitting local files:

**Enforced in code:**
- `luminumbra-crash-report v1` on POSIX contains only the program name passed to
  `InstallCrashCapture`, numeric PID, signal number/name, `si_code`, fault
  address, and optional `pc`/`sp` registers. It does not read environment
  variables, credentials, user profiles, or arbitrary stack memory.
- Frame diagnostic bundles (`DiagnosticCapture.cpp`) serialize only rendered
  pixel planes, camera matrices, draw/mesh metadata, and leaf filenames; they
  reject absolute paths or separators in bundle member names (`BundleLeaf`).
- Portable Windows render crash bundles (`render_crash_bundle.py`) enforce
  path-free module basenames (`_check_name`), reject symlinked or hard-linked
  files (`st_nlink != 1`), verify SHA-256 digests, and refuse full-memory dumps.
- The runtime does not transmit crash reports, logs, or diagnostic bundles over
  the network.

**User-side sanitization required before public submission:**
- Raw `logs/luminumbra.log`, `crash-<timestamp>.txt`, Windows
  `luminumbra-crash-report v1` module lines (which record `GetModuleFileNameA`),
  `hang-<ts>.txt`, CLI invocations, and minidumps can contain local filesystem
  paths, OS usernames in paths, hostnames, world names, or raw stack memory.
- Before pasting into a public issue, replace:
  - User-specific directory prefixes (for example replace personal profile or
    install directories with `<user-dir>` or `<install-root>`).
  - Any secrets, API tokens, auth keys, or private server addresses/IPs if you
    typed or configured them in a CLI flag or custom config.
  - Private world names or paths you do not wish to share publicly.
- Never attach `.dmp` files, POSIX core dumps, or full `image-NNN/` binaries to
  public GitHub issues; summarize only the failing exception/signal, top frames,
  and module+RVA lines.

## Privacy statement

Luminumbra is designed for zero background telemetry.

**What IS collected locally (on disk only, never uploaded automatically):**
- Current-session engine and runtime logs in `logs/luminumbra.log`.
- Crash report text records (`crash-<pid>.txt`, `crash-<timestamp>.txt`) and
  optional opt-in hang records (`hang-<ts>.txt`) inside `--crash-dir`.
- On Windows only: minidump files (`luminumbra-<timestamp>.dmp`, and
  `hang-<ts>.dmp` when the hang watchdog is armed) written locally beside the
  crash report.
- Only when explicitly enabled by the user or test harness: frame diagnostic
  bundles (`--capture-diagnostics` / `LUMIN_CAPTURE_DIAGNOSTICS=1`), audio
  telemetry (`--audio-telemetry-path`), or simulation budget telemetry
  (`--sim-budget-profile`).

**What IS NOT collected:**
- No personally identifiable information (PII), names, email addresses, or
  account identifiers.
- No credentials, passwords, tokens, API keys, or authentication material.
- No browser data, clipboard contents, or unrelated files outside the runtime
  and crash directories.
- No hardware fingerprinting or persistent device/user tracking identifiers.
- No background analytics, usage telemetry, or crash metrics.
- No **automatic background upload** of any file, log, dump, or crash report.

**Submission model:** Strictly opt-in user submission. Nothing leaves your
machine unless you manually inspect, sanitize, and choose to post or share it.

## Support window and End-of-Life (EOL) policy for `1.x` releases

Luminumbra follows semantic versioning (`MAJOR.MINOR.PATCH`) for `1.x` stable
releases:

| Release tier | Support window | Fixes provided |
| --- | --- | --- |
| Current latest `1.y.z` minor line | **Active support** while it is the newest `1.x` minor release | Bug fixes, crash fixes, compatibility fixes, and security fixes |
| Previous `1.x` minor line (`1.(y-1).z`) | **Security and critical-crash maintenance for 90 days** after the next `1.x` minor release is tagged | Critical crash fixes and security fixes only; no new features |
| Older `1.x` minor lines | **End-of-Life (EOL)** once the 90-day maintenance window ends | No patches or backports; users must upgrade to a supported `1.x` minor release |
| Pre-`1.0` releases and development branches | **Unsupported (EOL)** | Best-effort source reference only; fixes land on the active development and `1.x` lines (see `SECURITY.md`) |

**EOL notice and transition rules:**
- A `1.x` release line enters **EOL** only after the 90-day overlap window
  following its successor release (or, for the final `1.x` minor release, at
  least **180 days** of advance notice published in release notes before EOL).
- EOL releases remain available in version control history as read-only tags,
  but receive no new builds, crash triage commitments, or security patches.
- Bug and crash reports filed against an EOL version should first be reproduced
  on the latest supported `1.x` release; reports reproducible only on EOL
  builds may be closed with an upgrade recommendation.
- Saved-world and protocol compatibility boundaries remain governed by the
  explicit version checks documented in [engine-guide.md](engine-guide.md).
  Support for a `1.x` release never weakens format refusal checks or requires
  automatic migration of obsolete world formats.
