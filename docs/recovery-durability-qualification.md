# Recovery durability qualification

Native recovery qualification for issue #508 remains **PENDING**. This recipe
defines diagnostic evidence; it changes no save format, recovery protocol,
authority revision or enforced engine limits. Passing the synthetic
`RecoveryDurabilityEvidenceContract` checks the validator only.

## Scope and collection

Collect on the final repaired candidate, using three independent lanes:
`windows-msvc`, `windows-ucrt64` and `posix`. Record the full lowercase
40-character candidate commit and independently retain each lane's executable
SHA-256. Record compiler version, build configuration, OS version, filesystem
and mount options, virtual disk/controller and backing storage, guest and host
cache/writeback settings, and hypervisor version. Unknown configuration is
incomplete evidence; a storage or cache change requires a new bundle.

The approved interruption method is **abrupt VM reset**. Qualification applies
only to the recorded virtual storage stacks. It establishes no physical-host
power-loss claim. Injected failures and process termination are separate evidence
classes; neither substitutes for reset. Reset receipts need an external
controller's retained raw log, distinct guest boot identities, and confirmation
that no graceful guest shutdown occurred. Process termination retains the same
guest boot identity. The validator checks the declared bindings and content
digests, not producer authenticity or the truth of hardware observations;
maintainers must review controller logs and configuration independently.

Keep the bundle, receipts, raw logs, discovery, JUnit, worlds and generated
verdicts in a new directory outside **all** source checkouts. Keep the collector
and test writers stopped while validating. The validator reads bounded snapshots
through confined file handles and never launches an engine, modifies a world or
writes a report file. Supply additional `--source-root` arguments for other
checkouts. Contained path aliases use the shared Windows/POSIX fixture reader;
drive-relative references, escapes and special files are refused.

For each lane retain unedited CTest discovery from
`ctest --test-dir BUILD --show-only=json-v1` and JUnit from the corresponding
qualification execution with `--output-junit`. Retain the exact discovered test
commands and use a distinct registered testcase for each matrix cell. All
executed tests in that JUnit must pass, and must occur in discovery. Failed,
disabled, skipped, duplicate, missing or partially written results remain
incomplete, even if another attempt passed. Keep separate attempts in separate
bundles. Never manufacture traces from an expected sequence or turn a synthetic
receipt into native evidence by changing its label.

## Linux headless diagnostic {#recovery-qualification-worker}

On Linux, use a non-ASan build with tests enabled, Python 3, a C compiler
and a filesystem supporting directory fsync. The runner builds a small
`LD_PRELOAD` observer and needs to control the preload order. From an
already configured checkout, run the following with a new empty output
directory outside every checkout.

```sh
cmake --build build/clang --target recovery_qualification_worker --parallel 1
ctest --test-dir build/clang -R '^RecoveryQualificationWorker\.Run$' --output-on-failure
out=$(mktemp -d)
python3 -B tools/persistence/recovery_qualification_runner.py \
  --worker build/clang/bin/recovery_qualification_worker --out-dir "$out" --require-linux-model
```

CTest runs the matrix in disposable process sandboxes and checks the Linux
counts. The last command retains evidence. It probes bubblewrap and falls
back to process isolation if the probe cannot observe the worker's own
`SIGKILL`. Use `--sandbox bwrap` to require bubblewrap. Only the worker
process stops at a cut. The host and any shared VM keep running.

The runner supplies `--gtest_filter=RecoveryQualificationWorker.Run` and
starts a fresh worker for each phase in a private cell. `LUM_RQ_MODE`
selects `inspect`, `seed`, `mutate` or `recover`. `LUM_RQ_SCENARIO` selects
an update, initial creation or new plant member, with an `_abort` suffix
for explicit rollback. The worker uses `SaveTransaction` and
`WorldSaveService` in `LUM_RQ_DIR`, binding the existing empty root with
`CreatedWorldArtifacts` for initial creation. The snapshot hashes the
runner's small literal payloads with the engine's raw file digest. These
fixtures exercise transaction durability without loading a playable world.

`LUM_RQ_KILL_STEP` and `LUM_RQ_KILL_NTH` select a production snapshot
hook occurrence. The worker counts `before-replace` only for
`chunks/region/snapshot.json`. The two-stop cases interrupt recovery again
at matching index completion or removal of `chunks/region/plant-entities.json`.
`LUM_RQ_FAULT_STEP` selects an injected failure. At `before-rollback` and
`commit-point` the hook raises an exception caught by the transaction.
At the other boundaries the hook arms the shim to return `EIO` on the
calling thread's next directory sync under the save root. The failed sync
does not appear in the successful flush log. A failed cleanup can leave a
committed index and a pending journal.

Each returning worker writes `LUM_RQ_RESULT` with `mode`, `success`,
`RecoveryOutcome`, `errors`, `steps`, `fault_armed`, `journal_present` and
`recovery_identity`. A cut requires observed signal 9 and a durability log.
The shim records actual successful flushes in `LUM_PL_LOG` with file bytes
in `LUM_PL_BLOBS`. The runner checks recovery, a second `NothingToDo`
recovery, and a read-only inspection. `tools/persistence/recovery_cell_validator.py`
checks receipts, journal records, index digests, ordering and final durability.
When index bytes already match, the retry needs a fresh sync of the index
parent before a payload change becomes durable. For a missing index the
nearest surviving parent supplies the barrier. A shared parent sync may
confirm a payload unlink that happened before the retry. For an explicit
abort the validator starts checking rollback at the last durable forward
write in the fixture. It checks the subsequent recovery separately. The
final durable namespace must omit the journal directory even when empty.

For a simulated reset the runner retains a copy of the last fsynced tree
under `powerloss/save`. Native ownership binds device and inode identities.
The runner replays in the stopped cell only after verifying the durable
bytes and identities of the root and every entry, including empty directories.
It can move one unpublished index stage to `powerloss/volatile` when that
name is absent from the durable directory listing. It never rewrites a
journal or substitutes copied identities. An image that cannot be installed
this way stays unevaluated with a reason.

Keep `verdict.json` and the per-cell `cell.json`, `validator.json`,
`images/`, phase logs, results and blobs together. A missing worker leaves
the matrix unevaluated. A malformed record fails its cell. The default exit
code permits unevaluated cells. `--require-linux-model` requires all 18
Linux cells, including the six simulated resets. The 36 Windows cells stay
unevaluated. `--require-complete` still fails on any unevaluated cell,
including the Windows lanes.

### Diagnostic evidence

The Linux headless Clang release run exercised all six cases in a process
sandbox. The first recovery returned `RolledBack` 12 times,
`DiscardedStale` three times and `NothingToDo` three times after receipt
retirement. All 18 retries returned `NothingToDo` and all final inspections
found no pending journal.

| Lane | Injected fault | Process termination | Abrupt reset column |
| --- | --- | --- | --- |
| `posix` | 6 passed | 6 passed | 6 simulated passes |
| `windows-msvc` | 6 unevaluated | 6 unevaluated | 6 unevaluated |
| `windows-ucrt64` | 6 unevaluated | 6 unevaluated | 6 unevaluated |

The six simulated passes cover the shim's fsync model only. No guest was
reset. The runner keeps `native_qualified`, `vm_reset_qualified` and
`physical_power_loss_qualified` false. Both Windows lanes still need their
own observers and storage evidence. The separate qualification bundle
below still requires independent native receipts.

## Registered qualification command

`test/CMakeLists.txt` registers one selectable case/mechanism command:
`RecoveryQualification.matching_restore.injected_fault`. Its command is
`frontier_gates_test --gtest_filter=RecoveryQualification_matching_restore.injected_fault`
(the executable is `frontier_gates_test.exe` on Windows). The filter selects
the native C++ regression in `test/persistence/recovery_durability_test.cpp`:
it injects an index-flush failure, refuses payload work, and retries completion
with the same recorded identities and matching bytes. This is a fault-injection
unit exercise; it does not collect native member-tree or interruption receipts.

The validator requires that exact CTest name, executable basename and sole
filter argument for the cell. CTest's build-directory prefix may vary, including
Windows path separators and spaces; additional arguments, wildcard filters,
another case or mechanism, and unrelated executables are refused. Retained
discovery is declarative evidence, not executable authentication.

Only `matching_restore` with `injected_fault` currently has a registered command
accepted by `tools/persistence/recovery_durability_evidence.py`.
All other case/mechanism pairs remain unevaluated even if fabricated discovery,
JUnit and receipts claim success. Consequently the full 54-cell verdict remains
incomplete. The synthetic contract fixture checks that every supported cell can
complete diagnostically and that unsupported cells cannot; a complete verdict
is exercised only over the supported submatrix. Process-termination and abrupt
VM-reset observers, and the other cases, still require native implementations
and registrations before they can contribute to a complete matrix.

## Required matrix

Each row is required in all three lanes, for each of `injected_fault`,
`process_termination` and `abrupt_vm_reset`: 54 distinct cells.

| Case | Required observation |
| --- | --- |
| `matching_restore` | Matching index and payload bytes still complete durability on retry; index completion precedes payload work. |
| `absent_create` | Already-absent index and payload creates still complete absence durability on retry, index first. |
| `abort_previous_commit` | An interrupted abort retains owned recovery evidence and restores the prior committed member tree. |
| `abort_initial_creation` | An interrupted creation abort retains its artifact-registry evidence and completes removal of created members. |
| `cleanup_committed_journal` | Interrupted stale committed-journal cleanup retains sufficient evidence until completion, preserving committed members. |
| `cleanup_directory_retirement` | Interrupted recovery-directory retirement remains retryable and preserves committed members. |

Observe failures at the index completion boundary, or the cleanup completion
boundary for cleanup cases. Include namespace publication before unsuccessful
completion, matching-byte retry and already-absent retry in the corresponding
native exercises. The Windows observer must record completion of the approved
identity-bound recoverable namespace protocol with the current journal schema (the writer emits v6; the reader
accepts v4 and v5); flushing a published file alone does not establish durable namespace removal. POSIX
completion includes all relevant destination, restoration and staging parents.
Completion events below describe the full platform contract, not just a return
from one flush call. Missing platform instrumentation or a refused native
operation leaves its cell unevaluated. This recipe does not implement those
native observers or claim their execution.

## Bundle contract

The new diagnostic schema is `luminumbra.recovery_durability_evidence.v1`.
The manifest filename is `recovery-evidence.json`. Its fields are:

| Field | Content |
| --- | --- |
| `schema`, `candidate` | Schema above; full candidate commit. |
| `provenance` | `synthetic` or `native`; applies to the whole bundle. |
| `lanes` | Unique lane objects with `lane`, `candidate`, `binary_sha256`, `compiler`, `configuration`, `environment`, `discovery`, `junit`, `runs`. |
| `environment` | Nonempty strings `os`, `filesystem`, `storage`, `cache`, `virtualization`, with the configuration details listed above. A VM scope is required. |
| `discovery`, `junit` | References to raw lane discovery JSON and JUnit XML. |
| `runs` | Unique cells with `id`, `case`, `mechanism`, `testcase`, integer `exit_code` zero, `before`, `interrupted`, `after`, `expected`, `trace`; external interruptions also have `interruption`. |

Every artifact reference has exactly `path` and lowercase `sha256`. Paths are
portable root-relative names, at most eight components and 256 characters.
Every run artifact has `schema` and an exact `identity` object containing
`candidate`, `lane`, `binary_sha256`, `run_id`, `case`, `mechanism`. The execution
identity also includes `context_sha256`: SHA-256 over UTF-8 JSON containing
`lane`, `candidate`, `binary_sha256`, `compiler`, `configuration`, `environment`,
with sorted keys, ASCII escaping and comma/colon separators without whitespace
(`json.dumps(context, sort_keys=True, ensure_ascii=True, separators=(",", ":"))`).
This binds every run receipt to its recorded build and storage/cache settings;
relabeling the manifest alone cannot reuse an earlier run. The execution
collector must bind the raw discovery and JUnit digests to that same build and
candidate when constructing the lane. SHA-256 binds retained bytes; it is not a
signature. The validator requires independent candidate/build arguments and
refuses mismatched identities.

The four member-tree artifacts use `luminumbra.recovery_member_tree.v1`,
`phase` (`before`, `interrupted`, `after` or `expected`), and `tree`. The latter
uses the existing `luminumbra.save_receipt.v1` encoding from
`tools/persistence/save_receipt.py`: strictly sorted unique `files` entries with
`path`, unsigned 64-bit `size`, lowercase `sha256`, and checked `file_count`,
`total_bytes`, `tree_digest`. The digest is SHA-256 of the concatenated UTF-8
strings `path + NUL + decimal size + NUL + sha256 + newline` in path order.
Capture all committed members and owned recovery artifacts, including creation
registry evidence. Do not exclude unexpected occupants or changed members.
Prepare the independent expected receipt before faulting the candidate.

The interrupted receipt is collected after the failure/interruption and before
retry. Every `recovery_paths` entry must be present there and absent after
completion. Matching restores require index/payload bytes equal to the committed
before receipt in the interrupted receipt. Absent-create retries require both
paths already absent there. Restores/aborts preserve the before tree exactly;
cleanup removes precisely the named recovery paths and preserves every other
member. The after receipt must match the independent expected receipt.

Trace artifacts use `luminumbra.recovery_trace.v1` with `events`, `index_path`,
`payload_path` and unique nonempty `recovery_paths`. Events are a minimal
normalized observer sequence; retain detailed native operation logs separately
for review. The exact first event is respectively
`matching_index_observed`, `absent_index_observed`,
`previous_commit_abort_started`, `initial_creation_abort_started`,
`committed_journal_cleanup_started` or `directory_retirement_started`.

For injected faults, follow it with `fault_injected`,
`index_completion_failed` (cleanup: `cleanup_completion_failed`),
`recovery_retained`, `retry_started`. For external interruptions, follow it with
`index_completion_pending` (cleanup: `cleanup_completion_pending`),
`process_terminated` or `vm_reset_observed`, `recovery_retained`, `retry_started`.
Then record `index_complete`, `payload_started`, `payload_complete` for
restore/abort cases, or `cleanup_complete` for cleanup. End with
`recovery_retired`. Unknown, missing, repeated or reordered events refuse the
cell; detailed syscall traces are not substituted for this normalized sequence.

External interruption artifacts use `luminumbra.recovery_interruption.v1`,
the run identity, `method` matching its mechanism, boolean `observed` true,
`controller`, `controller_log` (a raw artifact reference), `guest_boot_before`
and `guest_boot_after`. Reset additionally requires boolean `graceful_shutdown`
false and `virtual_storage_stack` exactly equal to the lane's `storage` string.
Injected faults have no external interruption artifact.

Parsing budgets are diagnostic only: 1 MiB per artifact, 64 MiB total, 512
artifacts, 4096 member records per tree, 256 trace events, 10000 tests per raw
discovery/JUnit and 80000 JUnit nodes. Duplicate JSON keys, nonfinite values,
DTD/entity declarations and unsupported schemas refuse evidence. Exceeding a
budget leaves qualification incomplete; it does not raise an engine limit.
Failed reads conservatively consume their full byte allowance; each bounded
read permits one lookahead byte solely to detect growth past that allowance.

## Evaluation

Run with independently retained executable hashes and a final candidate SHA;
replace capitalized values and `/path/to` locations with collected inputs:

```sh
python3 -I -B tools/persistence/recovery_durability_evidence.py /path/to/evidence \
  --expected-candidate FULL_CANDIDATE_SHA \
  --build windows-msvc=MSVC_EXECUTABLE_SHA256 \
  --build windows-ucrt64=UCRT64_EXECUTABLE_SHA256 \
  --build posix=POSIX_EXECUTABLE_SHA256 \
  --source-root /path/to/another/checkout
```

Stdout is deterministic JSON; redirect it only outside source checkouts, after
the evidence inputs are finalized. Exit zero means the diagnostic matrix is
complete; exit one means incomplete/refused. `native_declared` is true only
for a complete bundle declared native. The validator cannot authenticate the
producer, so `native_qualified` and `physical_power_loss_qualified` are always
false; native qualification needs owner review of the retained bundle.
`checks` lists every required cell; `artifacts` hashes every read input,
including the manifest. Input order does not affect evaluation order,
but changing raw bytes changes their recorded hashes. Retain failed bundles,
do not claim qualification from incomplete output, and do not publish actual
native results until the final repaired candidate has been exercised.
