# Dedicated server crash capture qualification

The dedicated server installs capture once on its process entry thread. POSIX
reinstallation from another thread is rejected with a stderr diagnostic before
the report is opened or truncated: `sigaltstack` belongs to the installing
thread, so its storage must never be shared with a worker. Same-thread
reinstallation remains supported. An unchanged report in a previously used
directory reuses its open writer, header (including the original program name),
contents, and offset. Superseded report descriptors and handles stay open until
process exit so a handler that already loaded one can finish writing. A static
array bounds retention to eight distinct targets (seven superseded plus the
current one); another new target is refused with a stderr diagnostic, leaving
the previous capture target installed. Retained targets remain reusable even
after that limit. This avoids handler-side reclamation and leaves the POSIX
handler's lock-free, async-signal-safe write path unchanged. Same-target
reinstallation consumes no additional descriptors or handles; the server's
normal startup uses one. Windows uses a temporary read-only attributes handle
to check file identity and closes it before reusing the existing writer.
Windows module and unwind entry-point facts are
cached once before publishing the first handle, so reinstall cannot change them
while an exception filter reads them.

New targets are created exclusively, never with truncation: an available name
is `crash-<pid>.txt`, while collisions use `crash-<pid>-<suffix>.txt`. Up to
1024 candidate names are tried before refusing. A removed or replaced report
is detected by file identity and gets a fresh file, so headers and offsets
cannot alias a live old target, including through a pre-existing hard link.
The text format remains `luminumbra-crash-report v1`; `CrashReportPath()` reports
the selected name, and the qualification harness collects artifacts without
parsing report filenames. Child crash tests still expect the unsuffixed name
in their initially empty directory.

Installer tests run in isolated children so gtest repetitions cannot accumulate
retained targets in the test runner. Regressions cover 64 same-thread reinstalls
with stable descriptor counts on Linux when `/proc/self/fd` is available,
preserved report contents, replaced files, existing evidence in other targets,
and refusal after eight targets with subsequent reuse still working. These C++
tests have not been run for this revision.

The POSIX child tests use defined `raise(SIGSEGV)` and `raise(SIGABRT)` triggers
and retain the signal, report header, fault address, and supported register
assertions. They find the test executable through `/proc/self/exe` on Linux,
`_NSGetExecutablePath` on macOS, and `sysctl` on FreeBSD and NetBSD. The macOS
child environment is obtained with `_NSGetEnviron`.

The Windows synthetic unit test calls the installed unhandled-exception filter
with an `EXCEPTION_RECORD` and an empty `CONTEXT`. It asserts the exception code
and address, thread ID, cached module/RVA, frame section, re-entry suppression,
and `EXCEPTION_CONTINUE_SEARCH` return value. Calls run in a normally exiting
child, preserving the parent process's once-only guard. It raises no native
exception and does not exercise a real stack unwind. Actual SEH delivery, unwind fidelity,
re-entry during a real fault, and WER LocalDumps production remain
**NEEDS-NATIVE-RUN** on MSVC and MinGW. Returning continue-search alone does not
prove a dump was produced. These C++ tests have not been run for this revision.

`tools/qualify/repeat_qualification.py` copies the executable once into a private
temporary directory under its run directory. It checks the copy against the
original's initial SHA-256, launches only that copy, and checks the copy again
before and after every child. Replacing the original after staging cannot change
the executable used by later iterations. The receipt records both the original
path and the snapshot path; the snapshot is removed on completion or a Python
exception, while logs and receipts remain. A forcibly killed harness may leave
its staging directory behind.

The child retains `--cwd`, or the caller's working directory when omitted. Use
the original package directory as the working directory for package-relative
assets. On Windows, adjacent `.dll` files are copied beside the snapshot because
the loader searches the executable directory first; the executable's filename
is retained for WER LocalDumps settings. DLLs and assets are not covered by the
executable's SHA-256 identity guarantee. On POSIX, adjacent `.so` files (including
versioned names) and `.dylib` files are also copied to retain `$ORIGIN` and
`@loader_path` library lookup; these libraries are likewise outside that guarantee.

The harness holds an OS file lock on each shared core
or WER directory from its baseline snapshot through child exit, dump settling,
and artifact copying. Concurrent invocations with different receipts serialize
that interval. The persistent `.luminumbra-qualification-dumps.lock` file is
excluded from artifact scans and must not be removed while a harness is running;
closing its handle releases ownership, including when the process exits.
On Windows, byte zero is locked before inspecting or initializing the file;
Windows byte-range locks can extend beyond EOF. The initializer writes and
verifies the byte under ownership. Contention and initialization permission
errors retry within a five-minute acquisition deadline; failed initialization
releases the lock before retrying. In-process regressions pause the first
initializer while a second contender attempts acquisition, and cover retries,
timeout, verification, and existing lock-file reuse.
Python regressions overlap two invocations for both core and WER collection and
check that each receipt contains only its own artifact. This locks cooperating
harness invocations; unrelated dump producers still need a separate directory.

A POSIX dump-preflight failure with `--allow-no-dumps` retains its diagnostics
and disables core-directory locking and collection for that run, allowing the
child checks to run.

After a Windows crash, WER collection requires closed writers and an unchanged
snapshot across a one-second stable window within the existing 30-second settle
deadline. A `CreateFileW` read open probes every observed dump, allowing read
sharing while rejecting writers; sharing or lock violations defer collection.
Size, timestamps and sampled bytes alone cannot establish completion of a
middle-only rewrite. The portable test seam accepts an injected writer probe;
the POSIX fallback uses an advisory file lock, which only detects cooperating
writers.

If scans find no new or changed dump and all observed baseline writer probes
succeed, collection keeps scanning through a five-second creation grace window
before returning an empty result. This named grace window is injectable for tests
and is bounded by the existing settle deadline; it never extends that deadline.
Busy baseline writers defer this return, so deferred timestamps and writes
still require successful probes before collection can finish. A dump appearing
during the grace window must pass the full stable window.

Inventory snapshots read at most 64 KiB per file and 1 MiB total, sampling the prefix and
suffix. Every regular file retains its size, file times and identity even when
the read budget is exhausted, so large dumps remain detectable. Fingerprints
record exact byte ranges and are compared only when coverage matches. A change
in coverage alone does not make stale evidence eligible for copying. Reserved
ranges, including reused baseline samples, consume the read budget even if an
open or read fails. Failed or short reads are recorded and make that file
ineligible for copying; incomplete fingerprint coverage aborts WER settling
without retrying into apparent stability. Direct collection keeps files with
failed baseline reads as candidates once readable, even if their metadata is
unchanged, and requires full content verification before copying. A failed
baseline `stat` retains an unknown entry for the observed path; later successful
inspection cannot make that path appear newly created, but treats it as changed
because replacement cannot be ruled out. Entries whose metadata remains unknown
are ineligible for copying and do not prevent collection of other readable dumps.
Known unchanged files remain excluded. When there are no readable changed candidates, unknown
metadata resets the empty creation grace until inspection succeeds or the
settle deadline expires. Snapshots also record whether directory inspection and
enumeration completed, including recursive traversal for cores. If a folder's
baseline inventory is incomplete, none of its dumps can be attributed to the
iteration, even if later scans succeed. Collection reports the folder as
unattributable without waiting for settling or copying from it; the child's
result and artifacts from other folders remain available.
An incomplete post-run directory scan also fails collection, including scans
that returned an empty or partial inventory; it cannot establish stability or
authorize copying from that folder.
The settle deadline is checked during enumeration, reads, writer probes and
before accepting stability. Expiry or any writer probe exception (including an unavailable
platform API) records a collection error and prevents WER copying for that
iteration, preserving the child's crash classification and other artifacts.
Before successful settling returns, each changed candidate is hashed in full with
SHA-256, using bounded reads. Each hash is limited by the earlier of the original
settle deadline and its size-scaled I/O budget (size divided by 16 MiB/s, with a
30-second floor and a five-minute cap). All candidates share the settle deadline;
starting another hash never extends it. This content hash accompanies the
snapshot used to select copies. Direct core and dump collection also records
full content hashes before copying, bounded by its settle deadline. A middle-only
rewrite between settling and copying must match this hash even when metadata and
sampled ranges remain unchanged; otherwise collection restarts settling within
the original deadline and never publishes the mismatched bytes.

Each file copy and its full source verification pass share a separate deadline,
starting when that copy begins: the source size divided by 16 MiB/s, with a
30-second floor and a five-minute cap. Settling does not consume this budget.
A changed source or sharing conflict still retries settling within the original
settle deadline; a copy deadline expiry records a collection error and discards
the temporary bytes. Reads and verification retain the same source handle,
including the Windows read-only handle that permits only read sharing.
Destinations are staged in their target directory with short names of the form
`.lumdump-<unique suffix>.tmp`, independent of the source basename. The closed
temporary destination is atomically renamed to the final name only after its
full hash matches the settled content and the source verification pass succeeds.
Temporary files are removed on failure.

Stdlib regressions cover large, multiple, growing and middle-rewritten dumps,
stale-file coverage changes and deadline expiry. Native WER production and
share-mode behavior remain **NEEDS-NATIVE-RUN**.

Receipts retain the label `process repetitions`. A passed receipt proves its
process/gtest checks passed; it does not by itself qualify native crash-dump
capture. Dump preflight overrides and collection errors remain recorded.

## Loaded server boot diagnostic on Linux

Use a Debug build of `world_open_refusal_test` and GDB when the host sends
cores to a system handler. Run the ten shards serially in a new private
directory and stop on the first failure.

```sh
out=$(mktemp -d)
python3 -I -B tools/qualify/server_load_diagnostic.py \
  --exe build/lane/bin/world_open_refusal_test --out "$out/diagnostic"
```

Each shard runs 20 fresh processes with a 120-second guard per start.
The focal test in `tools/qualify/server_load_cases.json` uses the loaded
seed-1337 fixture, legacy clock, zero radii and 8×8 water. GDB records
signal information, registers, mappings and thread stacks on a signal stop.
Keep the aggregate `campaign.json` and `repeat.junit.xml` with each shard's
`receipt.json`, `repeat.junit.xml`, debugger logs and gtest reports together.
A failed shard also keeps the executable. These files can contain private
paths and memory values.

The runner pins one executable digest across the 200 starts. Use
`--shard N` to investigate a single shard separately. A clean Linux run
leaves the cause unresolved. The 100-case MSVC campaign, historical evidence,
strict CI and main-promotion server smokes still require their own receipts.
