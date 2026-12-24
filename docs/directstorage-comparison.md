# DirectStorage comparison: paper study {#directstorage-comparison}

Status: research for issue #1410, December 23, 2026. **Nothing was measured.** No
timing, hitch, throughput or memory figure below comes from a run, and the
ranking rests on reading source and public pages only. The DirectStorage SDK was
not downloaded and its terms were not accepted. No engine code, saved format or
replay hash changes with this document. The load-time and hitch measurements the
issue requires are still to be done.

## How the engine reads today

| Topic | Current behaviour | Source |
|---|---|---|
| I/O lane | Two dedicated workers, a fixed queue of 64, priorities Blocking, Coverage and Refresh, with a bound of four bypasses of the oldest task | `src/luminumbra_common/core/IoExecutor.h`, `IoExecutor.cpp` |
| Batching | The far authority producer submits up to four source windows as one task, at a priority chosen by whether the caller is loading or refreshing | `FarWorldAuthorityProducer.cpp:954-996`, `FarWorldAuthorityProducer.h:30` |
| File access | Blocking `read` / `ReadFile` into CPU memory | `persistence/SavedInputFile.h:234-243` |
| Owner waits | Restoring a committed chunk runs on a worker, but the caller waits for it, to keep simulation order. Other world operations use the same boundary | `systems/SHIELD_WorldSystem.cpp:10404-10406`, `persistence/WorkerBoundary.h` |
| Cancellation | Far volume *builds* can be cancelled. `IoExecutor` offers no way to cancel a queued read | `FarVolumeBuildQueue.h:158`, `IoExecutor.h` |
| Compression | Region records use LZ4, decompressed on the CPU | `persistence/WorldSaveService.cpp:2909-2914` |
| Upload | Uploads are bounded by a caller-supplied byte limit and copied with OpenGL buffer updates | `FarVolumeUpload.h:109-115`, `rhi/gl/FarDraw.cpp:825-835` |

## The DirectStorage model

From Microsoft's
[developer guidance](https://github.com/microsoft/DirectStorage/blob/main/Docs/DeveloperGuidance.md):

- Reads are enqueued and start on `Submit` (or when the queue is half full);
  requests may complete in any order.
- Each queue has a priority. Completion is reported once per batch, by a D3D12
  fence or a status array, not per request.
- Reads of at least 32 KiB are advised; request data is compressed in isolation.
- A configurable staging buffer bounds memory in flight.
- GDeflate (and Zstandard) can be decompressed on the GPU; memory destinations
  are decompressed on the CPU.

The API also has tagged cancellation (`CancelRequestsWithTag`). That comes from
general knowledge of the API; the guidance page does not cover it and it was not
checked here. Adoption needs D3D12, so it waits for the backend in #93. Linux
keeps a portable path either way.

## Comparison

| Design point | DirectStorage | Luminumbra | Gap |
|---|---|---|---|
| Batching | Many requests per submit | Four windows in one path; other reads are one task or direct | Partial |
| Priority | Per queue | Three classes in one queue | Close; not tied to residency budgets |
| Cancellation | By tag (unchecked, see above) | Builds only | Missing for reads |
| Staging bound | Sized staging buffer | Task count and per-subsystem budgets; no single in-flight byte limit for reads | Partial |
| Decompression | Off the caller, CPU or GPU | LZ4 on the CPU, on whichever thread reads; some callers wait | Needs measurement |

## Ranked changes

The order is a judgement to revisit after measurement. Each first slice is at
most ten files.

0. **Measure first** (prerequisite, not one of the changes). Count reads, bytes,
   read time, decompression time and owner wait time per operation tag, during a
   saved-world load and a scripted traversal, on Linux and Windows. First slice:
   counters in `IoExecutor`, `WorkerBoundary.h` and `SavedInputFile.h`, a report
   and tests.
1. **Cancellable reads bounded by bytes in flight.** Give queued tasks a
   cancellation token, and admit by bytes as well as task count, taking the limit
   from residency budgets (#133). First slice: `IoExecutor.h/.cpp`, its test, and
   the far authority producer as the one caller.
2. **Batch small reads by file.** Group requests for the same region file and
   read it once. First slice: the far source window path and `WorldSaveService`'s
   read scope, with a test that results and their order do not change.
3. **Stop the owner waiting where order allows.** Request likely chunks before
   they are needed and publish them at the same simulation boundary. First slice:
   prefetch for committed chunk reads behind an off-by-default setting, with a
   replay-hash test. This has the most determinism risk, so it needs evidence
   from step 0.

**Not proposed now: a new codec.** Changing LZ4 changes saved data and needs its
own approval and migration. GDeflate on the CPU has no shown advantage for this
engine, and its GPU path needs D3D12.

## Licences against the dependency policy

The [policy](security-threat-model.md) allows listed permissive licences and
requires immutable pins. Nothing is vendored.

| Component | What the public pages say | Verdict |
|---|---|---|
| DirectStorage SDK (NuGet `Microsoft.Direct3D.DirectStorage`) | Two licence files: `LICENSE.txt` for `native/bin/`, `LICENSE-CODE.txt` for `native/include/`; the headers moved to MIT in 1.2.0. The full terms were not opened | **Not cleared.** Treat the binaries as proprietary until the owner reads and accepts or rejects the terms |
| DirectStorage repository | The page labels it MIT | Permitted licence, pending a read of the file at the pinned commit |
| GDeflate code and its libdeflate fork | No licence statement on the GDeflate page; the fork's licence file was not located. Upstream libdeflate is known as MIT | **Not confirmed.** Check the file headers at a pinned commit before vendoring |

Sources:
[repository](https://github.com/microsoft/DirectStorage),
[GDeflate](https://github.com/microsoft/DirectStorage/tree/main/GDeflate),
[NuGet page](https://www.nuget.org/packages/Microsoft.Direct3D.DirectStorage).
