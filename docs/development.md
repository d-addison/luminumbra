# Development and testing

## Toolchain

The required tools are CMake 3.20 or newer, Ninja, Git, Python 3.10 or newer,
and a C++20 compiler. Python is required during configuration even with
`BUILD_TESTING=OFF` to verify and materialize the Jolt startup overlay. This
minimum follows the existing local-check Python policy; the overlay helper uses
`Path.is_relative_to`, available since Python 3.9. CI runs a newer interpreter,
so `tools/ci/check_python_floor.py` reads this floor and refuses unguarded newer
standard-library APIs and syntax in `tools/` and `test/` (guard with
`sys.version_info`, `hasattr`, `try`/`except ImportError` or `unittest.skipUnless`).
The first configure downloads
pinned dependencies. Subsequent configuration can reuse
the populated dependency sources without probing upstream repositories.

Windows builds with `LUMINUMBRA_ENABLE_GNS=ON` or `LUMINUMBRA_ENABLE_STEAM=ON`
require CMake 3.21 or newer for runtime DLL staging. Configuration rejects older
CMake versions for these builds; builds with both backends disabled still support
CMake 3.20.

Linux builds require OpenGL, X11/Wayland development headers, FreeType, and the
usual compiler and package-configuration tools. The Ubuntu build packages are in
`tools/ci/packages/apt/build.txt`. [Daily Windows](windows-daily-runner.md) validates
both Visual C++ and MSYS2 UCRT64 through `.github/workflows/windows-build.yml`.

## C++ style

Include public headers by their `luminumbra/...` path (for example,
`#include "luminumbra/core/Types.h"`) and use quoted `./` or `../` paths only
when they resolve from the including file's directory without an `-I` fallback.

## Presets

| Preset | Use |
|---|---|
| `debug` | Normal local development |
| `dev` | Optimized local development with fast links; not for packages, qualification or determinism captures |
| `debug-asan` | Clang/GCC AddressSanitizer validation |
| `release` | Optimized builds, full CI, and measurements |
| `coverage` | GCC/Clang coverage instrumentation |
| `debug-simo0` | Simulation optimization-parity investigation |

Debug ASan builds compile first-party targets at `-O1` on GCC and Clang, keeping Debug assertions and all sanitizer checks. In GNU Debug ASan builds, `luminumbra_client` uses `-O1` too. GCC Debug ASan builds keep `maybe-uninitialized` a warning rather than an error for `test/rendering/diagnostic_bundle_test.cpp` only, because GCC 13 reports a false positive inside libstdc++'s `std::regex` at `-O1` there. Every other first-party source, and GCC release builds, still treat it as an error.

Configure, build, and test a preset with matching names:

```sh
if [ ! -e build/release ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/release || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/release || exit
cmake --preset release "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset release --parallel
ctest --preset release -LE manual --no-tests=error --output-on-failure
```

For everyday optimized builds use `dev` in place of `release` in these commands.
`release` compiles Jolt with link-time optimization (Jolt's own
`INTERPROCEDURAL_OPTIMIZATION` option, default ON, Release only), so every
executable that links Jolt starts parallel LTO jobs that `ninja -j` does not
limit. `dev` turns that off, and its test preset runs four tests at a time;
CTest resource locks and serial tests still apply. `dev` also disables
dependency precompiled headers, which ccache refuses to cache under its default
`sloppiness`. Release packages, qualification and determinism captures keep
using `release` or a configure without a preset, with Jolt LTO unchanged.

On Linux, `dev` and `debug` link with mold when the compiler can use it, and
with the default linker otherwise (`cmake/fast_local_link.cmake`). An explicit
`-fuse-ld`, `--ld-path`, `LDFLAGS` or `CMAKE_LINKER_TYPE` choice wins, and
`-DLUMINUMBRA_PREFER_MOLD=OFF` turns mold off. With Jolt LTO on, mold relinked
slower than GNU ld, so a Release build that sets
`-DINTERPROCEDURAL_OPTIMIZATION=ON` keeps the default linker.
`tools/ci/test_local_build_defaults.py` checks these defaults.

`NetworkingRuntimeContract` exercises runtime selection and staging refusals
with CMake scripts on all platforms. On Windows with CMake 3.21+, `NetworkingRuntimeBuildIntegration`
(labels `ci;tools;net`, timeout 30 seconds) reserves four CTest slots and builds
a small DLL fixture through the real staging module and PE scanner. The current
generator and Ninja Multi-Config run concurrently in separate build trees.
Ninja Multi-Config schedules Debug and Release together for the initial staging
and preview builds. Repairs run separately to check configuration isolation.
Each inner configure loads the outer compiler and ABI metadata before enabling
C++ and reuses the resource compiler, launchers and binary inspection tools.
The fixture checks generated input files, configuration-specific stamps, and
staged DLL hashes, then deletes a scanned transitive DLL and rebuilds only the
application to require repair without relinking. The driver prints each step's
wall seconds (`networking-runtime-step:`) and each generator's per-phase totals
(`networking-runtime-phases:`); a passing run keeps them in the test's JUnit
output, so UCRT64 runs show how the time splits between configure and build.
Both Windows CI lanes run these labels in their full test suite and provide the
compiler and Ninja.
UCRT64 speed qualification still needs 20 consecutive hosted runs with the
complete test well below 15 seconds. Use the CTest wall time for this measurement
because the two generators overlap.

The earlier post-build-only wiring cannot repair a deleted DLL when the
application is already up to date. Its combined configuration inputs also admit
DLLs with equal basenames from different configurations: this fixture rejects
foreign configuration paths and checks Debug hashes again after building Release.
A staging target using a shared output directory instead of the configuration's
executable directory fails the staged-file checks before the application builds.

Use `ctest --preset <name> -N` to inspect discovery. Tests marked `manual` are not
part of the normal CI suite. Narrow local runs with `-R <expression>` only after a
full configure has proved that the expected executable exists.

The serialized cold-world latency diagnostic is intentionally host-specific and
is not a portable performance gate. Run it explicitly when investigating world
streaming latency:

```sh
ctest --preset release -L manual \
  -R '^WorldLoadBounded\.' --no-tests=error --output-on-failure
```

## Dependency caches and offline builds

### Linux CI image {#linux-ci-image}

`tools/ci/image/digest` controls all Linux build, test and analysis jobs. An
empty file uses the dependency caches below. With a digest, the runner pulls
once after checkout and runs build scripts without network access. A pull
failure reports `external dependency outage (image)` and uses the same caches.
An invalid pin or a failing build fails the job. Checkout, cache transfers,
asset downloads and publication stay on the host.

1. Update the pinned bases and signed Ubuntu snapshot in `tools/ci/image/` as
   needed. Review the full amd64 `dpkg-query` package and version set in
   `apt.lock`, including the base and transitive packages. Update the hashed
   lists in `tools/ci/packages/pip/`, interpreter bootstrap versions in
   `pip.lock` and resolved commits including submodules in `git.lock` alongside
   any changed dependency declarations. Clear the digest for an incompatible
   dependency change until the replacement is available.
2. After merge, check the **Linux CI image** push run on `devel`, or run
   `gh workflow run ci-image.yml --ref devel` once the workflow is on `main`.
   The weekly build also checks apt, `pip freeze --all` and Git revisions
   before publishing. Inspect any reported differences before revising pins.
3. Verify the full `ghcr.io/<owner>/<repository>-ci@sha256:…` reference from
   the successful run summary with an anonymous `docker pull`. The package
   must allow public reads. Copy only the `sha256:` prefix and its 64 lowercase
   hex digits into `tools/ci/image/digest` on one line. Run
   `python3 -I -B tools/ci/test_ci_image.py` and open a digest-only PR to
   `devel`. Check that the package steps were skipped. Empty the file to revert.

### Layered dependency caches

CI restores exact keys. An intact hit skips the upstream request. A miss
downloads the closure, installs or verifies it locally, then saves it on
eligible runs. A failed download or invalid cache fails the step. For a failed
log, `python3 -B tools/ci/dependency_outage.py job.log` identifies common
mirror and DNS errors and always exits unsuccessfully.

- `packages-v1` hashes the selected package list in `tools/ci/packages/`.
  Apt also keys on the Ubuntu source list and runner `ImageOS` and `ImageVersion`.
  Only signed Ubuntu Noble repositories participate. A cold update must
  succeed, while a hit installs local debs with `--no-download`.
- Python keys include the platform and interpreter tag. The wheelhouse uses
  exact versions and SHA-256 hashes for direct and transitive requirements.
  Both cold and warm installs use `--no-index --find-links`.
- UCRT64 keys include the pinned MSYS2 base action. Its
  [built-in cache](https://github.com/msys2/setup-msys2/blob/3c51bf698df1e37b2261f53cb67797b97761185c/index.js)
  still refreshes databases during upgrades. The helper restores package
  archives and sync databases together and uses only local servers on hits.
  The attribution job also keys on its experiment script and caches both
  compiler cohorts, their signatures and the archives needed for rollback.
- `sources-v1` includes the OS, source profile, dependency lock template,
  vendor declarations, RmlUi manifest and verification inputs. The resolved
  lock travels with the snapshot. Each build gets private source copies.

To refresh, edit the relevant list and hashes or update the source declarations
and lock template together. For unchanged inputs, delete the matching entry in
**Actions → Caches** and rerun a trusted writer with network access. PRs only
read dependency caches. Daily Windows uses separate keys.

For an offline Linux build, first install the build packages above, Git and
Python. While connected, populate fresh source and asset caches from the
repository root. Use a separate asset root so an existing install cannot skip
archive acquisition.

```sh
python3 -I -B tools/ci/offline_deps.py snapshot --profile core \
  --cache scratch/seed/sources --lock scratch/seed/lock.json
python3 -I -B tools/assets/acquire.py --cache .asset-cache --root scratch/seed/assets
```

Keep the lock with its source directory. After disconnecting, stage once in
a fresh checkout of the same revision with those caches available.

```sh
python3 -I -B tools/ci/offline_deps.py stage --profile core --build-local \
  --cache scratch/seed/sources --lock scratch/seed/lock.json
python3 -I -B tools/assets/acquire.py --offline --cache .asset-cache
if [ ! -e build/release ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/release || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/release || exit
cmake --preset release -C scratch/offline-init.cmake "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build build/release --target luminumbra_common -j4
```

Reuse the build directory for incremental builds. Choose the same profile at
snapshot and stage time. Use `gns` for GameNetworkingSockets and Tracy,
`diligent` for DiligentCore, or `all` for both. Install the corresponding
system prerequisites before going offline. The staged CMake file supplies
the RmlUi and Basis Universal packs for ownership and patch verification.

## Continuous integration

Linux/GCC and Diligent RHI each use a 500M ccache on the runner during
compilation. Before saving to Actions they trim to 400M and 350M respectively.
ASan uses 3G during compilation and trims to 1500M before saving.
Preview-frame and paired performance use 250M each.
UCRT64 uses 1200M (1.2 GB) and MSVC 4G on the daily runner's disk, outside
the repository cache limit. Qualification captures bypass the cache.
Hosted lanes' immutable save keys include
the commit SHA; restores prefer the matching CMake configuration prefix where
available, then the lane prefix. Caches are trimmed with `ccache --cleanup`
before saving, and cache-save failures cannot
fail a job. At the five hosted lanes' save caps, one generation per branch totals
400 + 1500 + 350 + 250 + 250 = 2750 MB (2.75 GB), or 5.5 GB across
main/devel, fitting within the 9.5 GB cleanup budget with 4.0 GB to spare. That
leaves 4.5 GB of the repository's 10 GB cache limit for package and analysis
caches, grace-window generations and saves in progress. Devel receives frequent pushes; main rarely
does. Main's newest caches remain reserved even when old, so infrequent main
pushes do not create more headroom. The hosted lanes use standard runners and the
existing cache actions, with zero extra cache spend and no paid cache service.

Only devel and main pushes save compiler caches. Pull requests restore the base
branch's newest cache through the lane prefix and never save their own copy: a
pull request run builds its merge ref, which already contains the latest devel,
so devel's cache is the best match, and per-pull-request copies (about 390 MB
each) had filled more than half of the 10 GB limit.
`tools/ci/test_cache_retention.py` fails if any cache save can run on a pull
request.

Linux jobs that compile with ccache set
`CCACHE_SLOPPINESS=pch_defines,time_macros` so GCC can cache both the Jolt
and RmlUi precompiled headers and the objects that use them. Keep build
timestamps out of cached code. A cache hit can reuse an earlier expansion
of `__DATE__`, `__TIME__` or `__TIMESTAMP__`. Windows disables precompiled
headers in its cached builds. Local presets keep the caller's
ccache settings, and `dev` disables precompiled headers.

The runner needs room for a restored generation and a full build of misses.
Otherwise ccache can evict restored objects that later compilations need.
The original Release estimates of 141 MB for Linux/GCC and 157.2 MB for
Diligent RHI (devel `2c2db18d67`) excluded 324 Jolt and RmlUi compiler calls.
On `18e2328468` with GCC 13.3, ccache 4.9.1 and Jolt LTO off, those entries
used 64.2 MB after eviction. Rebuilding both targets from the warm cache
gave 324 direct hits with identical output hashes. Allowing 70 MB for these
entries brings the budgets to 211 MB and 227.2 MB. The 500M runner cap
holds two full builds in both lanes. A debug ASan tree is at least 1.3 GB:
at the old 1200M cap, each shard of devel run 50288743536 ended at 109.6% of
the cap after 701 cleanups, with under 20% hits and 46-54 minute builds.
The 3G ASan cap holds two such builds and its 1500M save cap holds one.
`tools/ci/test_cache_retention.py` checks the build and save caps of all
three lanes, and fails on the old ASan workflow.

Before cleanup, `tools/ci/ccache_report.py cleanups` warns if ccache evicted
entries during compilation. If that happens, measure a full build again.
On a successful push build, `ccache --evict-older-than` removes entries older
than the build plus a one-minute margin. The final `ccache --cleanup` applies
the smaller save cap.

Fast compile also saves verified FetchContent sources under an exact dependency
key, with a 500 MB uncompressed save cap and one retained generation per branch.
Those two source generations add at most 1 GB to the 5.5 GB compiler-cache total,
leaving 3.0 GB within the unchanged 9.5 GB cleanup budget for other caches and
protected generations. See [fast hosted validation](ci/local-checks.md).

The Linux/GCC and Diligent RHI lanes configure with
`-DINTERPROCEDURAL_OPTIMIZATION=OFF -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold
-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=mold` and install `mold` from their apt
package lists. Linking took 14.5-19.4 minutes of those 60-minute jobs. Relinking
all 156 executables of a local Release build (GCC 13.3, `ninja -j3`, shared
host) took 922.8 s with GNU ld and Jolt LTO, 1737.0 s with mold and Jolt LTO,
46.6 s with GNU ld and no Jolt LTO, and 19.6 s with mold and no Jolt LTO.
The `release` preset, release packaging and the Linux GCC qualification
builder keep Jolt LTO and the default linker. `tools/ci/test_workflow_fast_linker.py`
fails if either lane drops a flag or the package.

Pushes to `devel` also start the [devel compile sentinel](ci/devel-compile.md),
which compiles `luminumbra_common` and `common_tests` per commit, restores the
Linux/GCC ccache read-only and saves no cache of its own.

Package caches can be saved on main, devel and release tags outside pull
requests. Source snapshots are saved on main/devel pushes and schedules.
`cache-cleanup.yml` sweeps repository storage after CI, AddressSanitizer or
Performance observations completes for a push to main/devel. Package archives
and optional source profiles share the remaining budget.
The completion trigger must be installed on the default
branch (main) to activate retention. There is no direct push trigger, so completion
runs cannot cancel pending push cleanup runs and freeze devel. All cleanup runs
share one concurrency group and never cancel an active cleanup.
It retains the newest generation by creation time per branch and lane across
configuration changes and SHA keys, protecting both live branch heads' keys and
the triggering SHA (`workflow_run.head_sha`)
even when cleanup is delayed until the branch advances. The named `RECENCY_GRACE`
constant in `cache-cleanup.yml` is one hour: caches created within that window are
never deleted, preserving concurrent saves. Access time is ignored, because every
pull-request restore refreshes it through the lane prefix; counting it kept every
generation of a frequently pushed branch inside the window. Instead, cleanup lists
requested, pending, waiting, queued and in-progress workflow runs and keeps every
cache whose key ends in one of their SHAs, so queued or running reruns of older
pushes keep their caches. If that listing fails, cleanup deletes nothing. It also
targets 9.5 GB total repository cache storage, including package and other caches,
when reserved caches fit that budget. Both branches' newest compiler generations
at the hosted save caps total 5.5 GB, leaving cleanup room to retire obsolete generations outside
the grace window. Extra protected or grace-window caches can exceed the budget
and force cleanup to skip deletion. The 4.5 GB margin below the 10 GB
repository limit must accommodate all other caches and grace-window generations;
GitHub's free least-recently-used eviction can still apply at that limit. Frequent
devel saves within the one-hour grace window can retain more than one generation;
eviction can remove reusable caches, including main's rarely refreshed caches.
The margin is therefore not a guarantee against cache churn.
Cleanup uses trusted inline workflow code with no checkout or PR triggers;
`contents: read` applies throughout and only the deletion job gets `actions: write`.
It rechecks branch heads before deletion and deletes by cache ID so concurrent
replacements of the same key survive. Saves in progress can temporarily add
storage until the next cleanup; protected and grace-window caches are never deleted
to make room. If those caches alone exceed 9.5 GB, cleanup warns with their size and
budget, skips deletion, and exits successfully. Cleanup is best-effort:
API/auth deletion errors warn and do not fail the run; malformed input is logged
clearly and remaining cleanup is skipped.

Pull requests first classify changed paths with a merge-base diff of the base and
head SHAs. Deleted paths and both sides of renames count. On PRs, the workflow
reads the classifier from the trusted base using `git show` against the history
already fetched by checkout, without an extra fetch. It passes the checkout root
explicitly and uses isolated Python imports. Changes under `tools/ci/`,
`.github/workflows/` or `scripts/` force all lanes before any classifier executes,
including when the base predates the classifier. A missing base script or failed
classifier also forces all lanes. The classifier runs on a standard
`ubuntu-latest` runner; fork PRs, missing repository identity, shallow or
missing history, an empty diff, unknown paths, or missing classifier outputs keep
the build lanes enabled. Pushes, schedules, manual dispatches, and every PR whose
base is main always enable every path-gated lane, regardless of changed files. In CI and ASan, the
trusted bootstrap forces this policy before executing a classifier. It validates
all four outputs (`needs_cpp`, `needs_python`, `needs_heavy`, `heavy_reason`);
missing, malformed or older two-output classifiers force all lanes, including
heavy correctness. Failed classification never grants a heavy exemption.

Compiler and analysis caches can be restored on eligible PR and manual runs.
The MSYS2 package cache is an exception: its setup action enables both restore
and save together, so package caching is disabled outside main/devel pushes.

GCC, MSVC and UCRT64 each configure and build independently on two standard
hosted runners. `tools/ci/ctest_shards.py` partitions the built CTest discovery
roster after the existing `-LE manual` policy. Before correctness selection,
the helper requires the full discovered inventory to meet the existing floor:
2340 on GCC and 2320 on MSVC, UCRT64 and ASan. It also verifies the exact reviewed
heavy roster and its labels, so a missing, renamed, newly added or unlabelled
heavy case refuses selection. No shard-placement duration observations
are checked in, so placement uses stable SHA-256 name hashing. If timing observations
are supplied later, they affect placement only; unknown tests receive at least a
60-second weight or the largest known duration. Fixture setup, consumers and
cleanup, dependencies and resource locks stay together; CTest keeps its existing
`RUN_SERIAL` properties. GCC's prefab cases share a producer so installed-runtime
qualification still sees all required cases. Explicit serial NetSoak, packaging
checks and diagnostic artifacts remain enabled.

The shared helper partitions ASan across five shards with a 90-minute job
deadline. Fixture groups and each of `SimBudgetWorldParity.` and
`AmbientDeterminismReceipt.` stay together. Each runner has its own Xvfb
server, so tests holding `luminumbra_gl_context` can run on separate shards.
ASan gives the render cases three independent asset fixtures. Each setup
stays with its consumers. Other resource locks still require a shared shard.

The planner uses seconds from `tools/ci/asan_timings.json`, then CTest
`COST` hints. Without either it estimates 0.25 seconds per individually
discovered GoogleTest case and one second per other test. For each shard,
`plan` reports the longest lock chain and the predicted wall time. The
prediction is the maximum of the longest chain, the longest test and half
the summed seconds for two workers. The planner tries spreading locked
groups and balancing total work under successively tighter chain limits.
It chooses the lowest worst-case prediction, breaking ties by the longest
chain and then the largest total. Planning, execution, merging and manual
qualification capture share the shard count. The planner rejects a heavy-only
ASan selection because its single suite cannot fill three nonempty shards.
ASan retains its execution settings.
Immediately before execution, every producer rechecks
the ordered discovery roster in the execution environment and refuses drift.
Indices address the filtered roster and support literal names with regex syntax.
The reports must match their assigned names exactly. The aggregate checks reject
duplicate execution, omissions, failures, errors and skips and preserve JUnit
output. Producers must agree on inventory and partition digests. The inventory
contract includes commands, ordered arguments, every CTest property and any
additional execution fields; only diagnostic backtrace IDs are excluded.
Source and build roots are recorded in partition evidence and included in the
inventory digest. Both producers must record byte-identical roots; different
roots refuse merging, independently of the aggregate's artifact download path.
Execution must also reproduce the exact source and build roots recorded at planning;
case, separator, trailing-slash and drive-spelling differences refuse execution.
Each lane's shard matrix uses the same hosted runner image and default checkout
location. Discovery, planning and execution share one test step: PowerShell for
MSVC, the MSYS2 UCRT64 shell and native Python for UCRT64, and Bash for GCC/ASan.
No step switches the checkout between short/long Windows paths or MSYS and
Windows spellings. The aggregate compares the recorded producer roots, including
when Windows evidence is downloaded on Linux; it does not resolve those roots on
the aggregate host.
Execution strings are compared byte for byte, including paths, case-sensitive
regexes, literal environment values and quoted or nested assignments containing
roots. The fresh execution discovery uses the same contract, so
command, filter, environment or working-directory drift refuses execution even
when CTest names stay unchanged. Evidence uses version 4; older partition evidence
must be regenerated by its producers before merging.
The full discovery floors are 2340 for GCC and 2320 for MSVC, UCRT64 and ASan.
After selection, exact JUnit coverage and explicit required developer cases
protect the selected report. Its count floor permits only the two reviewed heavy
cases to be absent on the light route. Partition digests bind the selection as
well as shard membership; merged
`ctest.junit.selection.json` receipts record that selection, the inventory and
partition digests, and the executed count and name digest.
GCC/MSVC keep four CTest workers and a 180-second default; UCRT64 keeps four
workers and 360 seconds. Job limits remain 60, 90 and 85 minutes respectively.

Heavy correctness runs after merge and on affected PRs. The reviewed heavy set
contains exactly the `Disabled` and `Enabled` active-region variants of
`SimBudgetWorldParity.Populated3600TicksPreserveWorldHashAndReplayWork`.
GoogleTest's `TEST_LIST`, with `NO_PRETTY_VALUES` for stable parameter names,
feeds `test/HeavyTestsCTest.cmake` after discovery; only these two cases receive
`heavy`. Quick world-opening refusal and catalog cases remain in light.
The same hook adds relative CTest `COST` hints based on measured ASan seconds:
830 for each populated parity variant, 180 for
`FarLodWorker.CameraRegionCoveragePreservesLiveTerrainAndWaterOwnership`, 125 for
`FarWorldCaveSelection.ProductionFacadeAdjacentTilesShareBordersHalosAndVerticalBrickSamples`,
and 120 for `WaterDeterminism.WaterResolutionMigrationConvergesAtLoadBothWays`.
The upper observed durations prioritize the longest cases in fresh build trees
without `CTestCostData.txt`. Each name must exist in its target's discovered
`TEST_LIST`; missing or renamed cases fail when CTest loads the discovery hook.
These hints affect execution order within the selected shard and balance ASan
placement. Other lanes retain their existing placement. Registration order, names
and full/light/heavy selection stay unchanged. The hints are properties in the
inventory digest, so all producers and execution discovery must agree on them.
No assertions, seeds, tick counts, test timeouts or manual-test policy change.
The skip allowlist remains empty: deferral is selection, never a skipped test.

The explicit exemption list is `HEAVY_EXEMPT_FILES` in `tools/ci/ci_paths.py`:
`README.md`, `LICENSE`, `docs/index.md`, `docs/development.md`, and the `.cpp` and
`.h` files for the common UI `Button` and `Panel` components. Directory membership
never grants an exemption. All common/server code, other client code (including
world opening), simulation/persistence tests and fixtures, worlds, data, config,
dependencies, build configuration, CI machinery, validation entrypoints,
persistence tooling and unknown paths require full correctness. Mixed changes
combine with OR semantics, including both sides of a move and deleted paths.

| Event or change | Correctness selection | UCRT64 |
|---|---|---|
| Every main/devel push | Full | Full |
| Every manual dispatch, including qualification | Full | Full |
| Any main-bound PR | Full | Full |
| Ready devel PR with heavy-sensitive or unknown changes | Full | Full |
| Ready devel PR changing only listed UI primitives | Light | Light |
| Ready devel PR changing only listed docs | Existing Python-only route | Existing path exclusion |
| Fork, uncertain classification, or missing/older outputs | Full | Full |
| Draft PR | Existing guards refuse merge | Producer excluded; aggregate refuses merge |

Full is the complete non-manual correctness inventory; light is full minus the
reviewed heavy set; heavy selects exactly those two cases. The helper offers
`--selection full|light|heavy` for explicit selection. Workflow producers and
aggregates instead pass `--needs-heavy`; only the exact value `false` selects
light, and missing or unknown values select full. Single-producer qualification
refuses any selection other than full. Aggregates accept light only after exact
selected coverage succeeds, and then print `heavy subset deferred:` with a reason.
ASan also supports light and keeps both heavy cases together on the full route.
Full native validation and the existing platform limits remain required after
merge; offline policy tests do not establish hosted-runner qualification.

### Linux worker admission tooling

**Linux self-hosted routing is disabled.** Keep Linux instances offline, leave
the repository variable `LUM_SELF_HOSTED` unset or false, and keep the host
switch off. No workflow calls this tooling. Existing checks, labels, workflow
trust and the Windows daily runner are unchanged. Routing requires a separate
owner-approved change.

#### Where admission happens

A job-start hook runs too late. Bash can process `BASH_ENV` before the hook,
and a failed hook can still leave `always()`, `failure()` or `cancelled()` steps
eligible. A fork can request labels directly. Treat workflows, actions, event
files, environment variables, checkout contents and the job account as hostile.

`tools/ci/self_hosted_listener.py` is a single-threaded, one-assignment Linux
supervisor. Its trust boundary is a private, accepted Unix stream on stdin from
a dedicated local service bridge. The bridge must authenticate the actual
service assignment, bind its dispatch and event, and obtain the repository
variable independently of job inputs. Before reading, the supervisor checks
the [Unix peer credentials](https://man7.org/linux/man-pages/man7/unix.7.html)
for a positive PID and the exact policy UID and GID. The host
must reserve that account exclusively for the bridge and prevent descriptor
sharing. The supervisor does not implement the remote Actions protocol.
A stock listener hook or stock worker cannot consume this contract.

The bridge sends a four-byte network-order length, one UTF-8 JSON object of at
most 65536 bytes, then closes its write half. It keeps its read half open for
the lifetime of that job and closes the connection to cancel. Unknown fields,
duplicate keys, extra frames, malformed identities, cancellation, disconnects
and unsupported events deny execution. The dispatch fields are exactly
`job_id` (nonzero lowercase UUID), positive integer `run_id` and `run_attempt`,
`LUM_SELF_HOSTED` (string), `repository`, `event`, `ref`, `revision`, `cancelled`
(boolean false) and `payload`. The payload is a strict projection.

- For `push`, send `repository.full_name`, `ref` and `after`. The ref and SHA must
  match the dispatch.
- For `pull_request`, send `repository.full_name`, `number`, `pull_request.number`,
  `pull_request.head.repo.full_name`, `pull_request.head.sha` and
  `pull_request.base.repo.full_name`. Both numbers must identify the dispatched
  merge ref. The dispatch carries the execution SHA separately from the head SHA.
  All repository identities must equal `d-addison/luminumbra`.

`tools/ci/self_hosted_admission.py` validates the normalized record against the
dispatch plan and opens the fixed ELF adapter through protected descriptors.
Admission uses one five-second monotonic deadline. The supervisor exclusively
creates and syncs a permanent job UUID entry before launch. A retry after an
exec failure needs a new UUID. Never clear or roll back the replay directory.
Multiple instances eligible for the same assignment need the same durable,
atomic replay store.

The normalized record retains the dispatch fields except `payload` and
`LUM_SELF_HOSTED`. It adds `head_repository`, `base_repository`, `head_revision`
and `pull_request` (number or null). Pushes use the dispatch repository on
both sides. The adapter receives the JSON directly on sealed stdin without
the length prefix.

The adapter gets a new session, a non-root UID and GID, no supplementary
groups, a private umask and only fixed `PATH` and `LANG`. Standard output
and error go to the null device. The adapter
must run only the exact admitted job. The supervisor enables no-new-privileges
and acts as a [child subreaper](https://man7.org/linux/man-pages/man2/PR_SET_CHILD_SUBREAPER.2const.html).
Before exec the child joins the locked [cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html)
through a pre-opened control and closes that handle. A failed join prevents
exec. On cancellation, source loss, host switch failure, SIGTERM, SIGHUP,
SIGINT, lifetime expiry, worker failure or normal completion, the supervisor
kills the entire leaf, reaps the worker and adopted descendants, and checks
that the leaf is empty. Cleanup has a five-second bound. Treat any error or
supervisor crash as a stop condition. Quarantine the instance and verify the
leaf and replay state before reuse. There is no alternate launch path.

#### The service bridge

`tools/ci/self_hosted_bridge.py` is the source of those assignments. It runs
unprivileged as the policy's `source_uid` under a host service manager and reads
everything from the GitHub REST API of `d-addison/luminumbra`, with no proxy and
no redirect. It trusts no event file, checkout or job environment.

1. It reads the `LUM_SELF_HOSTED` repository variable. Unless it is `true`, the
   bridge reads nothing else and offers nothing.
2. It considers only queued jobs of same-repository `push` and `pull_request`
   runs whose labels are exactly `self-hosted`, `linux` and the configured
   `lum-` label. Fork runs are dropped before their jobs are read. No workflow
   requests that label.
3. A push is admitted only while the named branch still points at the run's
   commit, so tags are refused. A pull request must be open, mergeable, unmoved
   and have its head and base in this repository.
4. It derives the job UUID from the run, attempt and job numbers, so the replay
   store also covers bridge restarts.
5. It connects to the root-owned supervisor socket, sends one frame and keeps
   the connection open. The switch going off, a cancelled or timed-out job, or
   any API failure closes it, which cancels the worker.

The pull request execution revision is the merge commit GitHub reports when the
bridge reads it, which can differ from the one the run was created with if the
base branch has moved since. The adapter must check out exactly the dispatched
revision.

The configuration is a root-owned strict JSON file:

```json
{
  "socket": "/run/lum-ci/admission.sock",
  "token": "/etc/lum-ci/github.token",
  "label": "lum-linux",
  "poll_seconds": 30
}
```

Run it as `python3 -I -B -S self_hosted_bridge.py /etc/lum-ci/bridge.json` from
the reviewed root-owned copies. The token file must be root-owned, readable by
the source group only and hold a fine-grained token for this one repository with
read access to Actions, Contents, Pull requests and Variables, and nothing more.
The host's socket unit must own the socket as root, let only the source group
connect, and start one supervisor per connection (`Accept=yes`) with the accepted
socket as standard input and output and errors sent to the journal.

#### Host policy and read-only qualification

Use reviewed root-owned copies of all four Python files, a protected absolute
interpreter, isolated Python with `-I -B -S`, a clean service environment and
a fixed absolute policy argument outside all job directories. Never start the
privileged interpreter from a checkout, shell hook or workflow. The host must
protect interpreter startup, imports, the supervisor, bridge, worker and their
dependencies. Each policy is a strict JSON object. These are example values
for an offline instance.

```json
{
  "source_uid": 2101,
  "source_gid": 2101,
  "worker_uid": 2102,
  "worker_gid": 2102,
  "command": ["/opt/lum-ci/worker-adapter"],
  "home": "/var/empty/lum-ci",
  "state": "/var/lib/lum-ci/admitted",
  "cgroup": "/sys/fs/cgroup/lum-ci/worker",
  "LUM_SELF_HOSTED": "/etc/lum-ci/LUM_SELF_HOSTED",
  "max_seconds": 3600
}
```

All paths must be absolute and canonical. Protect every component against
symlinks and group or other writes. The policy, switch, empty account home,
state directory, cgroup leaf and native adapter must be root-owned. The
adapter must be executable by the worker after the privilege drop. Give the
replay directory mode 0700 on durable storage. Reserve an empty, unfrozen
cgroup v2 domain leaf per instance, with no delegation or writable migration
controls available to jobs. Give each instance a dedicated non-login worker
account with a private primary group and no supplementary groups. Use a
separate disposable work area for each job. The lifetime in seconds is a
positive integer capped at 3600. It does not change workflow timeouts.

The host switch file contains `false` while offline. Only a case-insensitive
`true` in **both** the host file and the trusted dispatch permits launch. The
file accepts one optional final newline. The host switch is checked again
before creation and while the job runs. Missing or invalid values fail closed.

On a separate offline candidate, an operator can run the reviewed copy of
`tools/ci/qualify_self_hosted.py` with the same privileges as the supervisor.

```sh
/usr/bin/python3 -I -B -S /opt/lum-ci/qualify_self_hosted.py /etc/lum-ci/policy.json
```

The script prints PASS or FAIL for the policy, account separation, empty
protected home, protected ELF, private replay store, empty cgroup and writable
controls, and switch readability. An off switch passes the readability check.
A failure returns nonzero. The script checks directory entries without reading
home files. It makes no reservations, writes no controls and starts no worker.
A pass cannot establish service provenance, sudo policy, isolation of external
credentials, actual migration or cleanup.

#### Evidence required before routing

1. Review and pin the service bridge, provide and pin a stdin-compatible worker
   adapter (the repository has none), disable
   unreviewed updates, and verify the only launch path on an isolated candidate.
   Confirm the bridge authenticates assignments and cancellation and that the
   adapter binds the admitted identity to the exact job before any preparation.
2. Provision separate accounts, protected files, durable replay storage and
   isolated per-instance cgroups and work areas. Audit sudo, service sockets,
   credentials, cgroup permissions and crash recovery. Record all qualification
   results and installed versions outside the checkout.
3. Exercise same-repository push and PR admission and direct-label fork refusal
   with synthetic service traffic while routing remains off. Verify no denied
   job starts a status step, shell, checkout, action preparation, container or
   pre/post action. Test malformed and repeated deliveries, startup injection,
   switch-off, cancellation, expiry, escaped sessions, restart, prior-job
   tampering and concurrent instances. Verify real privilege drop, sealed input,
   empty cgroups and complete reaping without affecting another instance.
4. Submit the evidence for owner review in a separate routing change. Keep the
   switch off pending explicit approval. The offline `SelfHostedAdmissionContract`,
   `SelfHostedListenerContract` and `SelfHostedBridgeContract` suites model the
   GitHub API, privileged account transitions and cgroup controls. They do not
   qualify an installation.

### Hosted validation and required checks

AddressSanitizer is not a required check. On pull requests it runs only when the
pull request carries the `ci:asan` label: adding that label starts a run, and later
`synchronize`, `reopened`, `ready_for_review` and `converted_to_draft` events
rerun it while the label is present. Without the label every ASan job skips.
Adding any other label starts a no-op run in its own concurrency group, so it never
cancels a running ASan pull-request run. Pushes to main/devel, and manual
dispatches, always run ASan exactly as before. Labelled pull requests whose
changes are only documentation or reviewed Python (see the native route below)
take ASan's existing routed skip.

For labelled ready pull requests needing native validation, ASan first runs a
Python-only fast lane with the `ChangedTranslationUnitsContract` and
`OfflineDependenciesContract` suites registered by the compiler-free contracts
project. All five shards wait for its success; a failed fast lane skips the shards and
fails the `Linux / GCC ASan` aggregate. The fast lane skips drafts and
non-C++ routes, preserving their existing rejection and successful path skip,
respectively. Pushes to main/devel and manual dispatches skip the fast lane and
retain their existing shard admission and full ASan build/test execution.

The required `Linux / GCC` check and the `Linux / GCC ASan` check are ordinary aggregates.
Workflow cancellation stops aggregates with valid dependencies; invalid dependencies
still reach an explicit failure step. They reject drafts, missing draft metadata,
cancellations and missing or unsuccessful expected producers. GCC retains its
Python-only route. Full Windows MSVC and MSYS2 UCRT64 validation, including the
same shard unions and inventory checks, runs in [Daily Windows](windows-daily-runner.md)
on the self-hosted runner. It reports failures through one tracking issue and
gates the v0.3.1 tag, not landings. Manual native qualification captures use a
single full-suite producer, explicitly distinguished from two-shard evidence.
Their binary-bound manifests, report bytes and artifact paths remain intact.
Qualification validation checks both the full producer and its aggregate.

Native shard artifact names include lane, shard, SHA, run and attempt. Reports,
inventories and partition evidence are retained for 30 days. An aggregate-only
or failed-shard rerun selects the latest attempt of each producer within the same
run, retaining evidence from successful earlier attempts. ASan retains its
existing overwrite-per-shard artifact contract and the same 30-day retention.
Only shard 1 saves each hosted lane's compiler cache. Daily Windows keeps its
compiler caches on the runner's disk and disables the MSYS2 package cache. The
compiler-cache caps described above apply per lane, shared by its test shards;
the 9.5 GB cleanup budget covers repository-hosted caches,
leaving 0.5 GB of the 10 GB limit beyond the budget for other caches and grace-window
generations, so free least-recently-used eviction can still apply.

Both Windows lanes keep their compiles cacheable: dependency precompiled headers
are off (`CMAKE_DISABLE_PRECOMPILE_HEADERS=ON`), MSVC embeds debug information
with `/Z7` and turns off Jolt's `/Zi` (`GENERATE_DEBUG_SYMBOLS=OFF`), and UCRT64
builds with `-g1`. Each lane's compiler-cache report step prints `ccache -s -v`
and then `tools/ci/ccache_report.py report`, which writes the uncacheable share
and every reason to the step summary and, from the ccache log, names the input
files behind unsupported options and precompiled-header failures. The target is
an uncacheable share below 5%. `tools/ci/test_ccache_report.py` pins the flags
and the report. To check that a cache hit reproduces a miss, build with an
empty cache, run `ccache_report.py snapshot --root build/release --out cold.json`,
clean the objects (`cmake --build --preset release --target clean`), rebuild with
the now warm cache (all calls should be hits), snapshot again to `warm.json`, and
run `ccache_report.py compare cold.json warm.json --sample jolt --sample rmlui
--sample <first-party object>`. Use the same checkout path for both builds,
because `/Z7` objects embed source paths.

The GCC aggregate checks acceptance-matrix execution after merging and validating
the exact selected JUnit union. It also consumes unfiltered discovery and serial NetSoak
evidence from shard 1, or shard 0 for manual full qualification. Those inputs and
the acceptance execution receipt are retained with the merged report and its
selection receipt for 30 days, so aggregate reruns can reuse successful producers'
evidence.

Native validation against each platform's unsharded inventory is still required
before rollout; offline regressions do not establish platform qualification.

Blocking clang-tidy analysis runs in six path-hash shards on standard Ubuntu
runners, each with a 60-minute timeout. Together they analyse every configured
first-party translation unit and its headers on every executed merged-tip run;
pushes use `writeonly` caching and never skip analysis. PRs restore only their
matching shard's cache. The required `Static analysis / clang-tidy` check aggregates the
shards and requires all six to succeed whenever native analysis is needed.
The shards and the required `GNS transport / compile probe` job use the native
route: on ready PRs to `devel` whose classification from the base revision
reports `needs_native=false`, skipped shards produce a successful aggregate with an
explicit routed-skip summary, and the skipped GNS probe reports success. Missing or failed classification
keeps analysis required; skipped, failed, or cancelled shards then fail the
aggregate. Both the shards and the aggregate check skip draft pull requests.
Local `scripts/tidy.sh` still analyses the full scope by default;
`--shard INDEX/COUNT` selects one stable partition.

Draft pull requests run the cheap routine checks: changed-file formatting, public
tree inventory, path-routed runner contracts, Doxygen, game assets, and the authoring mock
(subject to its existing paths filter). Linux/GCC, ASan, Windows/MSVC,
Windows/UCRT64, clang-tidy, GNS, Diligent RHI, preview-frame, and the paired server
comparison do no heavy work on draft pull requests. Linux/GCC, ASan, and
preview-frame start with a lightweight guard that fails drafts before checkout or
dependency installation. The native test aggregates also reject drafts when
Windows producers skip; the other heavy jobs skip drafts. The separate
path-filtered UCRT package attribution diagnostic also skips draft PRs and uses
the same native-input path classifier.

C++ sources and headers, CMake inputs, `src/`, `include/`, `test/`, `cmake/`,
`res/` (including shaders and test data), `data/`, `config/`, `worlds/`, vendored
and third-party dependencies, vcpkg/dependency files, `.gitattributes`, and workflow
changes, all `tools/ci/**` and `scripts/**` changes, and scripts invoked by CI
(including executable tests and validation entrypoints) require builds. These
rules take precedence over the Python allowlist. Git attributes affect exact
fixture bytes on checkout.
Only explicitly exempt documentation can use the Python-only route in CI and
ASan. The exemption list and standalone test plan live together in
`tools/ci/ci_paths.py`. Existing standalone Python coverage is retained on mixed
and native routes; membership in that coverage list alone no longer exempts a
file from heavy correctness.
Unknown tooling remains on the build path. Heavy sensitivity takes precedence
over standalone Python exemptions, so persistence tooling and validation
entrypoints also require native correctness tests.

The native route (`ci_paths.py classify-native`, `needs_native`) is narrower and
only feeds clang-tidy, the GNS compile probe, ASan and the paired server
comparison. A path is native-inert only when it is documentation-only (as above)
or reviewed Python with standalone coverage that no configure, build, generator
or install rule names. CTest-registered Python still runs on `Linux / GCC`.
Changes to `tools/ci/**`, `.github/workflows/**` or `scripts/**`, non-PR events,
non-`devel` bases, fork PRs and any classification failure keep every native lane.
The paired server comparison also keeps running for `tools/perf/**` and
`tools/persistence/**`, which it executes.

The performance workflow's three `Runner contract` checks depend directly on
`changes` and skip PRs only when classification succeeds with both `needs_cpp`
and `needs_python` false. Covered Python changes therefore retain these contracts
on Linux, Windows, and macOS. Preview-frame retains its existing native-input
gate, including the draft refusal. This reuses the path-routed skip already used
by the required GNS and Diligent RHI checks. Missing outputs or failed
classification keep the runner contracts and ready-PR package attribution runnable;
cancellation stops them. Push, schedule, and manual routing is unchanged.

Draft pull requests cannot merge. GitHub does not allow draft PRs to merge and
may report jobs skipped by a condition as successful, so a draft skip alone does
not block required checks. The guards keep the existing `Linux / GCC`,
`Linux / GCC ASan`, and
`Preview frame / software OpenGL` check names and report
failure on drafts. Their failure prevents a draft head from satisfying all
required checks, including immediately after marking it ready while the new
runs are pending. For PR events, they can turn green only after a non-draft run
completes its routed validation. Linux/GCC runs Python contracts or native tests;
ASan applies the correctness selection when native validation is needed;
preview-frame runs its existing lane.
The draft guards use the existing required-check configuration.

Marking a pull request ready for review triggers the full checks on its current
head. The CI, AddressSanitizer, and performance workflows listen for `opened`,
`synchronize`, `reopened`, `ready_for_review`, and `converted_to_draft`; existing
branch and path filters still apply. CI does not listen for `labeled`,
`unlabeled` or `edited`: no CI job reads labels and its required check names are
plain strings. AddressSanitizer additionally listens for `labeled` for its
`ci:asan` opt-in. The separate Base retarget workflow reports `Base retarget / fresh CI
required` on every CI pull-request event listed above and on `edited`, including
drafts. Its job always computes a verdict; title/body edits cannot clear a base
mismatch. Bases outside `ci.yml`'s pull-request branch filter (`main` and `devel`)
fail closed; a source-contract test pins the script's allowed bases to that filter.
CI-triggering events supply evidence that validation starts against the event
base. On `edited`, the check compares the event base with the newest
`ci.yml` pull-request run for this head and pull request, using the Actions REST
workflow-run record's `pull_requests[].base.ref`. Missing runs or base metadata
(including empty fork-run associations), incomplete API pages and API failures
fail closed. Immediately before any successful verdict, the check fetches the
live pull request and requires its number, `base.ref` and `head.sha` to match the
event payload. A stale rerun after a retarget or new push fails and asks the author
to re-trigger CI; missing or malformed live responses also fail closed. The verdict
records the base and head; the check uses a sparse checkout of the base revision
and never executes pull-request code. A missing base-revision script fails.

After retargeting, start fresh CI with `synchronize` (push a new head), `reopened`,
`ready_for_review` or `converted_to_draft`; `opened` also starts CI. Rerunning a previous-base run retains its old event payload and is
insufficient. Per-pull-request concurrency uses `cancel-in-progress: false`, so a
stale rerun cannot cancel a running guard. [GitHub concurrency semantics](https://docs.github.com/en/actions/using-jobs/using-concurrency)
allow one running and one pending run per group, replacement of pending runs, and
arbitrary ordering. Consequently, serialization alone does not establish freshness:
each finishing guard checks live state immediately before reporting success, even
if an older event runs last. A replaced pending run may require CI to be
re-triggered. The context is not yet required: after this lands, the owner adds
`Base retarget / fresh CI required` to the ruleset separately. Landing must use a
CI run whose base matches the current pull-request base.
Windows validation separately admits only same-repository PRs labelled
`windows-proof`; admitted proof runs select full MSVC and UCRT64 validation,
including for confirmed non-C++ changes. Every other pull-request event of
`windows-daily.yml` (no proof label, a fork, or adding an unrelated label) is a
no-op run in its own concurrency group and cannot cancel a running proof. Their aggregates require successful
native producers. Other workflows retain their existing event types.
Maintainers must not merge until the `ready_for_review` run's required checks are green on the current head, and must
wait again after any head update. This repository does not implement a separate
merge gate. The external campaign gate (`campaign_control.py land`, outside this
repository) requires actual `SUCCESS` for required checks on the exact head,
with one routing exception: for non-draft engine PRs, it accepts `SKIPPED`
heavy checks only when every same-head `Classify changed paths` check succeeded.
Drafts and push/recovery validation remain `SUCCESS`-only. A routed skip is not
evidence that native validation ran. No additional job runs on draft pushes
to enforce this policy; the guards use existing required jobs. The paired server
comparison still runs only for
main-bound ready PRs or eligible main/devel pushes.

Rerunning a draft-era workflow reuses its stored event payload, including
`pull_request.draft=true`; marking the pull request ready does not rewrite that
payload or the old failed aggregates. A new `ready_for_review` run has its own
payload and checks. Changing only the aggregate's draft guard to read live state
would not repair the old run: producer guards, job and artifact conditions, and
the native aggregate route validator also consume the stored draft state.
Accepting the live ready state without successful routed producers could hide
missing validation. The guards remain unchanged; use fresh ready-event checks
on the current head rather than an old draft-event rerun. Persistent stale
merge-ref checks require a fresh pull request event/ref, such as closing and
reopening the pull request.

The required `Linux / GCC` aggregate waits for all three GCC shards and the separate
`Linux / Python contracts` job. The Python job runs on Ubuntu 24.04 with a
20-minute timeout and the same draft rejection as the GCC producer. It installs
numpy, Pillow and jsonschema and runs `ci_paths.py python-tests --jobs 2`, which runs
two test files at a time and keeps the job well inside its limit, when
`needs_cpp=false` or `needs_python` is true or missing. This retains standalone
coverage for documentation-only, mixed Python/native and full push/manual runs.
The GCC shards retain their 60-minute timeouts and run no standalone Python plan.
`ci_paths.py python-tests` exports `LUMINUMBRA_TEST_TIMEOUT_SCALE=10` (an explicit
value wins), which multiplies the child-process deadline of
`tools/ci/test_check_acceptance_matrix.py` from 12 s to 120 s, capped at 600 s, so
host load alone cannot fail it. `tools/ci/test_load_sensitive_tests.py` stalls that
test's child past the nominal deadline to prove it, and the RmlUi containment check
polls for the exit with a bound instead of reading the process state once.

When `needs_cpp=false`, the GCC producer skips native dependencies, compiler
caches, configure/build/CTest, native qualification, packaging and native artifacts.
It logs and summarizes `route: python-only (native build skipped by Classify
changed paths)` and exposes a `route` job output of `python-only`. When `needs_cpp`
is true or missing, it reports and exposes `native` and retains its full native
path. Consumers requiring native qualification must check that output alongside
the job conclusion; a successful Python route provides Python coverage through
the separate Python job.

The standalone plan includes `tools/ci/test_ci_paths.py` and cache retention
regression tests. The required Linux aggregate rejects an unsuccessful or skipped
Python job and unsuccessful classification on either route; daily Windows failures
are report-only for landings.

The standalone plan explicitly lists tests in `tools/ci`, `tools/perf`,
`tools/release`, `tools/assets`, `tools/audio`, `tools/persistence`, and
`tools/rendering/acceptance`, plus visual-critique, timelapse, SDF doc,
runtime-manifest, visual-montage, and Blender core/GLB contracts. This preserves
Windows coverage for CTest-registered Python suites. The interpreter-launched
fixtures in `test_tidy_cache.py` run on Linux and Windows. Heavy classification
exemptions are exact reviewed files; new files require full native correctness
even when a standalone Python suite covers them.
Native integrations such as `qualify_prefab_runtime.py`, its packaged service and
installed acceptance inputs, `test_render_runner.py`, its native fixture generator
and imports, and simulation capture tools stay on the build path.
Extension helpers and viewport fixtures retain standalone and authoring mock
coverage on Linux and Windows, alongside full native correctness in CI, ASan and Daily Windows.
Executable authoring test entrypoints also retain native builds.
Authoring service implementation and native probes require builds.
The public-tree job also runs SDF documentation lint so doc-only edits retain that
CTest-registered check. Doxygen always runs because `docs/` feeds its input.

Required job names remain present for admitted validation events. CI metadata
edits use the distinct skipped names described above. Native lanes depend
directly on the classifier, which runs for every admitted validation event. The
clang-tidy aggregate also depends on the shards and reports their result, including routed skips.
Workflow cancellation stops aggregates with valid dependencies; invalid
dependencies reach an explicit failure step. Linux/GCC selects its native steps
and waits for the separate Python job. Other unaffected heavy lanes report a
terminal `skipped` conclusion,
which GitHub accepts for required checks, rather than leaving a missing status
pending. Public tree, Format, Doxygen, and runner contracts run independently
of the classifier. Assuming those checks pass, the following table describes listed-docs-only and
heavy-sensitive changes on ready devel-bound PRs (main-bound PRs require full):

| Required check | Listed docs-only PR | Python tooling PR | C++ PR | Devel push |
|---|---|---|---|---|
| Linux / GCC | success (Python) | success (native) | success | success |
| Public tree / inventory honesty | success | success | success | success |
| Format changed files | success | success | success | success |
| Linux / GCC ASan | skipped | success | success | success |
| Build Doxygen reference | success | success | success | success |
| Runner contract / ubuntu-24.04 | success | success | success | success |
| Runner contract / windows-2025 | success | success | success | success |
| Runner contract / macos-15 | success | success | success | success |
| Preview frame / software OpenGL | skipped | success | success | success |
| Static analysis / clang-tidy | success (routed skip) | success | success | success |
| GNS transport / compile probe | skipped | success | success | success |
| Diligent RHI / software GL | skipped | success | success | success |

Python tooling changes require native correctness; coverage-list membership
does not grant a heavy exemption. Failures still
report failure; `success` here describes an executed check that passes. Devel push
columns describe runs that reach execution, subject to batching below.
Windows/UCRT64 runs on main/devel pushes and every manual dispatch as well as
every ready PR into main; ready PRs into devel retain label and path admission.
Every ready main-bound PR requires successful UCRT64 native producers. Other routes
require C++ classification; unknown outputs run, and confirmed non-C++ changes skip
even with the label or sensitive paths. Drafts retain their existing guards. Devel pushes
seed the devel-scoped compiler cache restored by PRs into devel; the MSYS2 package
cache also saves on these trusted pushes. It shares the workflow-wide devel
push concurrency group described below. The paired server comparison retains
its main-bound ready PR and eligible main/devel push routing, with the same path
gate. Manual qualification captures retain full build/test coverage and cache bypass.

Devel pushes share one concurrency group per workflow and ref with
`cancel-in-progress: false`. A running run completes; GitHub's queue of one
supersedes a pending run with the newest devel push.
The campaign freeze audit covers a devel push run that ended cancelled
only with a newer devel push run of the same workflow path on a descendant
SHA that is pending or successful, or whose first attempt failed but has
an accepted automatic rerun request. Coverage is recomputed on every audit.
If the covering run later fails, or itself ends cancelled without its own
covering run, the freeze re-latches. Failed runs are never covered by
descendants; only their own successful rerun or an explicit resolution
can resolve them.
Scheduled runs use a separate group so their cancellation cannot interrupt devel
pushes. Main pushes and manual dispatches, including qualification captures, have isolated
non-cancelling groups, preserving their individual evidence. PR runs retain ref
batching and cancellation where previously configured, so `ready_for_review`
supersedes earlier draft runs and `converted_to_draft` cancels in-flight ready
runs. CI title/body edit events use isolated non-cancelling groups and leave
in-flight validation untouched. Authoring PR runs retain their independent,
non-cancelling behaviour.
The authoring workflow keeps its existing path triggers. The diagnostic
`ucrt-attribution.yml` workflow is not a required check. Its devel PR triggers
retain their existing paths: the attribution workflow,
`tools/ci/ucrt_attribution.sh`, `tools/ci/ci_shell.py`,
`tools/ci/test_ucrt_attribution.py`, `tools/ci/test_ucrt_gcc_cohort.py`,
`tools/ci/check_worldgen_probe_smoke.py`,
`tools/ci/test_check_worldgen_probe_smoke.py`, and `test/diagnostics/worldgen_probe.cpp`.
Admitted PR events classify paths before `Toolchain package cohorts (UCRT64)`;
the Windows job runs only for ready PRs whose classification does not establish
`needs_cpp=false`. The shared classifier covers C++/CMake, vendor, toolchain,
package-list, workflow and diagnostic inputs, but this diagnostic retains its
narrower workflow filter rather than adding cohort runs for every native change.
Forks, unknown inputs, missing history, and empty diffs keep native validation
enabled for admitted ready PRs. Missing draft metadata skips the diagnostic.
Devel pushes retain those same paths plus `tools/CMakeLists.txt` and `test/CMakeLists.txt`.
Attribution also runs weekly on Sunday at 04:43 UTC on the default
branch and supports manual dispatch. Other scheduled and release routing stays
unchanged.

All runners remain standard hosted runners; no paid actions, larger/GPU runners,
or repository visibility changes are introduced.

CTest produces JUnit and runtime artifacts. CI verifies a minimum discovered-test
count so an empty or severely truncated suite cannot report success. Once a
non-draft test or sanitizer lane runs, its sanitizer and test artifacts are uploaded
even on failure to support diagnosis. The draft guard failures described above stop
before checkout and upload no artifacts.

`WorldgenProbeSmoke` validates the `luminumbra.worldgen_probe.v1` smoke report
with seed `424242` and spawn `(8, terrain height + 1.95, 8)`. Valid evidence requires
`selected_chunks == requested_chunks == 2` and `phases.polygonise.mesh_triangles >= 1`.
The report adds a top-level `terrain_height` number sampled at `(8, 8)`, preserving
the schema identifier and existing `spawn` fields for report consumers. Smoke
validation requires this finite height, exact `spawn.x == spawn.z == 8`, and
`spawn.y == terrain_height + 1.95` within an absolute tolerance of `1e-5` metres
(no relative tolerance), allowing C++ float rounding. Reports missing the height
or using a different spawn fail validation.
The probe scans a 25-by-25 initial surface neighborhood, including each column's
surface-height span and one vertical chunk of margin on either side, until it
finds the requested surface chunks. Reduced coverage or an empty mesh fails
validation. Timing values may be zero; the check imposes no speed threshold.

## UCRT64 package attribution setup

The dedicated attribution workflow explicitly provisions `libatomic` before
`tools/ci/ucrt_attribution.sh` records its package baseline. The pinned GCC
intervention includes `cc-libs=16.2.0-4`, whose package transaction requires
`libatomic=16.2.0-4`. Every changed package must already be installed when the
baseline is recorded; interventions do not install previously absent members.

For a direct script run, provision `mingw-w64-ucrt-x86_64-libatomic` in a disposable
UCRT64 environment before starting the script. Restart the complete run after any
provisioning change. The recorded baseline is the environment after that setup:
restoration returns `libatomic` and other changed members to their recorded
versions using staged archives. It does not undo the initial provisioning.
Baseline-only and CRT-only selections do not require this GCC prerequisite.

The script requires Python and validates each full-mode probe report before
recording `OK`. Full reports must cover all 24 requested chunks, contain a
non-empty mesh, satisfy the spawn contract above, and include every phase,
scaling entry, and both libm observations (eight shaped-height repetitions and
one million calls per libm function). Invalid JSON, missing reports, or incomplete
evidence produce `INVALID_REPORT` in the cell's `status.json` and summary row;
the validation reason is appended to `probe.txt`. Nonzero probe exits remain
`TEST_FAILED`, and probe or validation timeouts remain `TIMED_OUT`.

The actual installed baseline version is recorded rather than inferred from the
compiler version. Missing archives, package dependency refusals, and unsuccessful
restoration remain explicit failures; the script does not repair dependencies or
claim a measurement for an unavailable intervention. A run with a different setup
has a different provisioning profile, so its observations must retain that identity.

## Deferred persistence evidence

For issue #617, `tools/perf/capture_deferred_stack.py` wraps the four existing
render regressions and both unchanged 3600-tick SimBudget parity cases. Capture
uses 180 seconds for each render process and 1800 seconds for each parity case.
It does not change registered native test limits. Run this only on a native host
with the built client, `world_open_refusal_test`, and synthetic render content
prepared by the existing `RenderBenchmarkAssets` fixture.

Supply an external build record produced for those exact binaries. It is a JSON
object with `source_sha` (the full clean Git SHA), `source_root` (the absolute
`CMAKE_HOME_DIRECTORY` used to compile all supplied binaries), `binaries` (SHA-256 strings keyed
by `client` and `parity`, plus `server` when supplying `--server`), and
`build_flags` (the complete `configuration` object from the existing
`performance-build.json`: `build_type`, `effective_flags_sha256`, `asan`,
`coverage`, `diligent`, `frame_pointers`, `tracy`, and `warnings_as_errors`, with
all switches recorded as `ON` or `OFF`). The record is operator-supplied
build provenance; the wrapper verifies its SHA and executable hashes before and
after capture. The source root must match `--source`: parity fixtures read from
that compiled root. Keep evidence outside the source checkout and use a new directory
for every capture:

```sh
python3 -I -B tools/perf/capture_deferred_stack.py capture \
  --source . --assets "$renderAssets" --client "$clientBinary" \
  --parity "$parityBinary" --build-record "$buildRecord" --evidence-dir "$evidenceDir"
python3 -I -B tools/perf/capture_deferred_stack.py report --evidence-dir "$evidenceDir"
```

Failures retain process receipts, logs and available captures. A report classifies
observed boot breadcrumbs, streaming-drain waits and save stages; absent
breadcrumbs remain unknown. Missing durations and profiles are JSON `null`, never
inferred as zero. The report always leaves native qualification pending; this
capture alone cannot close the epic. The capture directory cannot be reused.

Optional `report --populated-capture "$populatedDir/capture.json"` validates the
existing `capture_sim_budget.py` artifacts against the same source, server binary
(supply `capture --server`) and resolved fixture identity. These observations
supplement the parity cases. They do not replace either parity workload.

For profiler attribution, supply `report --profile "$profileExport"`. This export
uses schema `luminumbra.deferred_stack_profile.v1`, the capture's complete
`identity`, and a `runs` array. Each row contains `case`, `commands_sha256`
(SHA-256 of the report process commands list encoded as UTF-8, ASCII-escaped JSON with sorted keys,
two-space indentation and a final newline), `artifacts` (relative contained file
paths beside the export), and `samples` (symbolized `stack` string arrays and positive integer
`samples` counts). Include worker and blocked-wait stacks in the export. The report
hashes the artifacts and counts inclusive samples for `SaveTransaction::commit`,
`WorldSaveService::member_digest`, `DecodeChunkRecord`, and
`quiesce_streaming_jobs_for_save`. Sample counts are observations, not durations.
Empty sample sets remain missing. Record profiled and unprofiled executions in
separate capture directories because profiling changes elapsed time. JSON, logs
and attached artifacts are limited to 16 MiB each, with at most 4096 stacks of
128 frames and 64 artifacts per profile row. The fast, mocked contracts are
registered as `DeferredStackEvidenceSmoke` and `DeferredStackEvidenceContract`.

## Local validation

Run the preset that matches the affected platform and configuration. At minimum:

```sh
scripts/lint.sh --format-only
if [ ! -e build/debug ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/debug || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug || exit
cmake --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset debug --parallel
ctest --preset debug -LE manual --no-tests=error --output-on-failure
```

Use `debug-asan` for memory-ownership changes and `release` for deterministic hash
or performance comparisons. Software OpenGL can exercise shader and rendering
paths in automation, but a successful software run is not evidence of hardware GPU
performance or driver correctness.

## Generated and local-only data

Build products belong under `build/`. Test captures belong under the active build
tree unless a tool explicitly selects another local artifact directory. Do not
commit audio sources, generated captures, compiler caches, IDE state, or local task
records.

### Acceptance matrix

`tools/ci/acceptance_requirements.json` accounts for every extracted prose, bullet,
and table statement in `docs/distant-world.md` and `docs/active-regions.md`.
`tools/ci/acceptance/rows/` maps requirement IDs to evidence and status.
Validate both inventories with the command below. Generate the optional view
using the [acceptance refresh recipe](ci/acceptance-refresh.md).

```sh
python3 -I -B tools/ci/check_acceptance_matrix.py
python3 -I -B tools/ci/validate_public_tree.py --root .
```

After moving contract text or merging documentation changes, set `callerMetadata`
to an existing directory outside the checkout and Git metadata, then run with a
new receipt filename:

```sh
python3 -I -B tools/ci/check_acceptance_matrix.py --refresh-inventory --preparation-receipt-file "$callerMetadata/enrollment.json"
```

Refresh reserves unchanged occurrences, then updates a locator only when one
unmatched inventory entry and one unmatched source statement have identical full
extracted text. Soft line wrapping is already normalized by extraction;
punctuation and wording changes require review. Ambiguous duplicate statements
are never paired. Stable IDs, requirement mappings, evidence, and statuses are
preserved. A matrix row's source follows its mapped requirements when they all
resolve to one locator. Changed inventory entries and matrix rows are sorted by
stable ID and written as deterministic JSON. A consistent tree is left untouched.

An audited exclusion can follow only a unique exact quote that has disappeared
from its reviewed locator. Its ID, category, full quote hash, and existing
historical or Current behaviour context checks remain enforced. Refresh cannot
create exclusions or extend the closed audit table.

New or reworded statements still fail validation. Each `inventory decision:` line
contains a JSON fragment with the exact full statement and suggested stable ID,
plus candidate matrix rows for review. These candidates are suggestions only;
edit the inventory and row mappings explicitly after reviewing the statement.
Inventoried requirements without a row mapping receive fragments with their
existing IDs.
Removed entries remain in the inventory and are printed in decision fragments
with their existing IDs and candidate rows. Review their removal or replacement
explicitly. Rows with several possible source locators also receive a fragment.
Any unresolved decision or static validation error makes refresh exit unsuccessfully
without changing any outputs. Repeating refresh reports the same decisions until
the inventory and mappings are explicitly resolved.

Refresh updates changed acceptance row files and the requirement inventory when
all decisions and validation errors are resolved. Writers
hold an operating-system lock in the checkout's Git metadata from input reads
through the final replacement. Lock acquisition fails clearly after two seconds;
a crashed holder releases its lock automatically. The persistent lock file stays
outside the public tree and must not be removed while a writer is running.
Refresh also checks the input bytes and discovered test sources before and during
publication, refusing changes made while it was running. All output bytes and
rollback copies are staged before replacing any file. A failed replacement,
including a locked file on Windows, restores the previous outputs. Close the
locking program and retry after resolving concurrent source edits. After manual
accounting or evidence edits, use `--write-doc build/acceptance-matrix.md` with a new
`--preparation-receipt-file` outside the checkout and Git metadata, and rerun
`--check-doc`.
The inventory-completeness error for `iss.126` clears exactly when the inventory
and mappings are complete; refresh does not change that row's status to hide it.
