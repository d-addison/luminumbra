# Local compile and lint checks

These checks compile selected translation units and run clang-tidy. Never link
engine or test executables, build all targets, run those executables, or invoke
CTest. `BUILD_TESTING=ON` exposes test translation units in the databases so
their source can be compiled and linted without running tests. The only allowed
unit tests in this workflow are the stdlib Python suites for the helpers.

Use a local merge base. Direct `compile` and `tidy` selector invocations and the
shell recipe below use a nonempty `LUMINUMBRA_BASE_REF` instead of `origin/devel`;
an unset or empty variable defaults to `origin/devel`. An explicit `--base-ref`
takes priority over the environment, including an explicit empty value (which
Git refuses). A nonempty invalid or unavailable ref fails without falling back.
The selector never fetches. The owner must provision that ref and enough local
history for `git merge-base` to succeed. Committed, staged, unstaged and
untracked files are included by default. `--no-worktree` and
`--no-include-untracked` are available for callers checking committed inputs.

## Pre-landing gate for devel

Before landing a change, run this from a networked environment with GitHub CLI
authenticated for the target repository. Replace `OWNER/REPO` with its full name.

```bash
python3 -B tools/ci/devel_health.py --repo OWNER/REPO
```

Land only on exit 0. The probe checks push runs of `.github/workflows/ci.yml`
on `devel`. It skips pending and cancelled runs. The newest remaining completed
run must have succeeded on the branch tip or one of its two preceding first-parent
commits. A newer failure blocks landing even if an older success is still in
that window. Use `--branch NAME` to check another branch and `--k N` to set the
window length, including the tip.

Exit 1 means CI is red or lacks a recent result. Inspect the reported commit
and wait for a qualifying green push run before landing. Exit 2 means the
probe could not verify the result. Check the arguments, GitHub CLI access and
API response, then rerun. The offline tests use recorded scenarios and need
no GitHub access.

## Literal array sizes

Run `python3 -B tools/ci/check_literal_arrays.py` to check first-party C++
sources and header templates. For a fully populated table of eight or more
entries, use `std::to_array<T>({...})` so concurrent additions cannot leave a
stale element count. Shorter fixed-size values such as colours and offsets,
symbolic sizes, partial initializers and empty buffers are outside the check.

`tools/ci/literal_arrays_baseline.txt` records one path and name per existing
declaration. Repeated lines count separate declarations in the same file.
Remove the matching line when converting a table. CI refuses new entries and
reports stale ones. If a table still has a literal size, check for a mismatch
before removing its entry. Two branches can add different elements and make
the same size change, leaving the merged list longer than the declared size.
Use `--report` to list the current declarations.

## Owner provisioning

Outside the sandbox, install GCC/G++, Clang/Clang++, clang-tidy (prefer version
18), CMake, Ninja, ccache, Git, Python 3.10 or newer, and the Linux development
packages in `tools/ci/packages/apt/build.txt`: `build-essential`,
`extra-cmake-modules`, `libfreetype6-dev`, `libgl1-mesa-dev`, `libglu1-mesa-dev`,
`libwayland-dev`, `libxkbcommon-dev`, `mold`, `pkg-config`, `python3-numpy`,
`python3-pil`, `wayland-protocols`, `xorg-dev`, `xauth`, and `xvfb`.
Workers cannot install missing packages.

The committed `tools/ci/deps-lock.json` records the declared revisions with
`status: unresolved`, null commits, null source digests, and null submodule
maps. It is a provisioning template, not a usable snapshot. Both `verify` and
`stage` refuse it. The owner must run the following **with network access,
outside any sandbox**, from this clone, using a fresh empty cache directory:

```bash
: "${LUMINUMBRA_DEPS_CACHE:?Set a fresh dependency snapshot directory}"
nice -n 10 python3 -I -B tools/ci/offline_deps.py snapshot \
  --cache "$LUMINUMBRA_DEPS_CACHE" --lock tools/ci/deps-lock.json
nice -n 10 python3 -I -B tools/ci/offline_deps.py verify \
  --cache "$LUMINUMBRA_DEPS_CACHE" --lock tools/ci/deps-lock.json
```

`snapshot` shallow-fetches each declared revision, resolves tags to commits,
checks out detached sources, and initializes submodules recursively with
shallow fetches. The lock includes every recursive submodule revision and a
SHA-256 source digest covering relative paths, file contents, executable bits
and safe relative symlinks. Git bookkeeping is excluded. GLAD's bundled Python
generator, `gl.xml` and `khrplatform.h` must be present. The entire source tree,
including generator resources and submodule contents, is retained. Publish the
resolved lock with its matching snapshot; keep the cache read-only while any
workers use it. Verification reads Git identities locally and never fetches.
It reads committed gitlinks with tree plumbing and checks every initialized
submodule HEAD, without running submodule status. All cache Git commands ignore
system/global configuration and inherited Git environment overrides, disable
filesystem monitors, hooks, SSH commands, credential helpers and automatic
submodule recursion, and deny transports. Only snapshot fetch/update commands
allow HTTPS. Metadata symlinks and submodule gitdir, common-directory and
alternate-object references must stay inside the cache; dangling metadata links
are refused. Redirections are checked recursively, including relative alternate
paths and alternates in common directories or other object stores. Blank and
`#` comment lines in alternate lists are ignored. Only LF separates alternate
paths; other separator bytes remain part of the pathname checked for containment.
Write these lists with LF endings on every platform. Redirection cycles and chains
deeper than 32 edges are refused, as are quoted alternate path encodings.
Inherited object-directory and alternate-directory environment overrides are
removed before Git runs. Top-level source `.git` directories cannot be symlinks.
Internal metadata links are checked before Git runs; a linked config receives the same
execution restrictions as an ordinary config.

The `core` profile covers these 16 FetchContent dependencies.

```text
entt glm glfw glad nlohmann_json joltphysics freetype soil2
miniaudio meshoptimizer luau spdlog imgui_src stb
googletest lz4_upstream
```

The default `all` profile also includes DiligentCore, Tracy and
GameNetworkingSockets. Use the same profile for snapshot, verify and stage.
The snapshot carries separate Git object packs for RmlUi and Basis Universal.
The resolved lock records a digest for each pack.

`tools/ci/dependency_source.py` verifies each pinned manifest and patch.
The compatibility command `tools/ci/rmlui_source.py init` enrolls both sources.
Never supply `FETCHCONTENT_SOURCE_DIR_RMLUI`, `FETCHCONTENT_SOURCE_DIR_BASISU`
or a dependency provider. Each build root needs its own owner and two ready
receipts. A shared FetchContent base directory cannot supply that ownership.

A vendor revision or dependency-set change requires a new snapshot and lock.
Never fill in a digest by guessing, or mark an unresolved lock resolved by
hand. A failed snapshot leaves a partial cache; retry into a new empty cache.

FastNoise and the RenderDoc header are committed locally. Keep Diligent, Tracy,
GNS and Steam disabled for this baseline. Changes to those configurations need
separately provisioned dependency profiles; Steam needs an owner-provided SDK.
The baseline database cannot validate disabled configurations. A changed source
fails explicitly when neither a database entry nor a configured translation
unit's dependency closure consumes it. Sources included only by unconfigured
translation units also fail.

Once the snapshot is verified, the owner can provision both build roots
offline using the two cached packs.

```bash
set -euo pipefail
: "${LUMINUMBRA_DEPS_CACHE:?Set the provisioned dependency snapshot path}"
nice -n 10 python3 -I -B tools/ci/offline_deps.py prepare \
  --root "$PWD" --cache "$LUMINUMBRA_DEPS_CACHE"
for build_root in scratch/local-gcc scratch/local-tidy; do
  nice -n 10 python3 -I -B tools/ci/rmlui_source.py init --root "$build_root"
  nice -n 10 python3 -I -B tools/ci/rmlui_source.py download --root "$build_root" --pack "$LUMINUMBRA_DEPS_CACHE/rmlui.pack"
  nice -n 10 python3 -I -B tools/ci/rmlui_source.py verify --root "$build_root"
  nice -n 10 python3 -I -B tools/ci/dependency_source.py download --dependency basisu \
    --root "$build_root" --pack "$LUMINUMBRA_DEPS_CACHE/basisu.pack"
  nice -n 10 python3 -I -B tools/ci/dependency_source.py verify --dependency basisu --root "$build_root"
done
```

`prepare` checks all original path components and existing entries before
creating only `scratch/tmp` and `scratch/ccache`. Absent build roots remain
absent, so `init` can enroll them afterwards. `init` refuses every preexisting
build root, even an empty one; do not create those directories manually. An
unknown, interrupted, nonempty or unowned root requires a fresh root, never
adoption. Reuse only roots whose existing owner and both receipts verify
with the unchanged helper, manifests and patches. On reuse, omit `init` and
`download` and run both `verify` commands for each root. Keep both roots exclusive to this
checkout. The worker checks below perform no download or network operation.

## Worker recipe

Run from the clone after provisioning. All generated sources, temporary files,
objects, logs, dependency copies, build state and compiler-cache entries belong
under this clone's `scratch/`. Keep the shared dependency cache read-only.
Run `prepare` before creating temporary/cache directories or exporting their
paths. It checks the checkout and original scratch path components, fresh stage
and init paths, and every existing entry under `tmp`, `ccache`, `local-gcc` and
`local-tidy`. Symlinks, Windows reparse points, non-directory path components,
special files and escaped paths are refused before directory creation. Ordinary
nested directories and files in reused build/cache trees are allowed. Checks
are fresh on every invocation.
Staging uses ordinary copies, never writable hardlinks. Destinations and the
initial CMake cache must be fresh paths strictly inside `scratch/`; path
traversal outside that directory, a symlinked `scratch/` root, and any symlinked
component between the checkout root and either output path are rejected before
creating directories or files. Ordinary nested output paths are allowed. Reuse
a verified stage only with its matching lock; remove an old stage before staging
again.
The initial cache is written to a temporary file in its destination directory
and published with an atomic replacement. A failed write or publication removes
the temporary file and staged sources, so the same paths can be retried.

```bash
set -euo pipefail

: "${LUMINUMBRA_DEPS_CACHE:?Set the provisioned dependency snapshot path}"
base_ref="${LUMINUMBRA_BASE_REF:-origin/devel}"

nice -n 10 python3 -I -B tools/ci/offline_deps.py prepare \
  --root "$PWD" --cache "$LUMINUMBRA_DEPS_CACHE"
export TMPDIR="$PWD/scratch/tmp"
export CCACHE_DIR="$PWD/scratch/ccache"
export CCACHE_MAXSIZE=250M
export CCACHE_COMPILERCHECK=content
export PYTHONDONTWRITEBYTECODE=1
export GIT_OPTIONAL_LOCKS=0

for build_root in scratch/local-gcc scratch/local-tidy; do
  nice -n 10 python3 -I -B tools/ci/rmlui_source.py preflight \
    --root "$build_root" --fully-disconnected
  nice -n 10 python3 -I -B tools/ci/dependency_source.py preflight --dependency basisu \
    --root "$build_root" --fully-disconnected
done

nice -n 10 python3 -I -B tools/ci/offline_deps.py stage \
  --cache "$LUMINUMBRA_DEPS_CACHE" \
  --lock tools/ci/deps-lock.json \
  --dest scratch/offline-deps \
  --init scratch/offline-init.cmake

configure_local() {
  nice -n 10 cmake --preset release -B "$1" "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')" \
    -C "$PWD/scratch/offline-init.cmake" \
    -DFETCHCONTENT_BASE_DIR="$PWD/$1/_deps" \
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DCMAKE_C_COMPILER="$2" \
    -DCMAKE_CXX_COMPILER="$3" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DBUILD_TESTING=ON \
    -DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON \
    -DLUMINUMBRA_ENABLE_DILIGENT=OFF \
    -DLUMINUMBRA_ENABLE_TRACY=OFF \
    -DLUMINUMBRA_ENABLE_GNS=OFF \
    -DLUMINUMBRA_ENABLE_STEAM=OFF \
    -DFASTNOISE2_NOISETOOL=OFF \
    -DFASTNOISE2_TESTS=OFF \
    -DGLAD_REPRODUCIBLE=ON
}

configure_local scratch/local-gcc gcc g++
configure_local scratch/local-tidy clang clang++

nice -n 10 cmake --build scratch/local-gcc --target glad --parallel 2
nice -n 10 cmake --build scratch/local-tidy --target glad --parallel 2

nice -n 10 python3 -I -B tools/ci/changed_tus.py compile \
  --root "$PWD" \
  --build-dir scratch/local-gcc \
  --base-ref "$base_ref" \
  --worktree --include-untracked \
  --ccache --jobs 2

nice -n 10 python3 -I -B tools/ci/changed_tus.py tidy \
  --root "$PWD" \
  --build-dir scratch/local-tidy \
  --base-ref "$base_ref" \
  --worktree --include-untracked \
  --config-file .clang-tidy \
  --also-ci-gate --jobs 2
```

The two `glad` target invocations prepare generated headers and the GL loader
only; verify these work with networking disabled and bundled inputs before
handing the snapshot to workers. No other targets are built. Reconfigure both
trees after build-system, dependency, compiler or flag changes. Keep configuration
and GLAD preparation output in `scratch/` if saving logs.

Budget **3–8 GiB additional scratch space per clone**, beyond approximately
445 MiB of inspected source/data and Git history. Reserve about **10 GiB** for
broad header edits. This is an unmeasured allowance: record actual peak disk
use during rollout. The allowance covers copied dependencies, two configured
trees, generated headers, selected Release objects, and a **250 MB ccache**.
Do not copy runtime assets. Use `nice -n 10` and `--jobs 2` on the shared
machine. Remove temporary directories after checks; remove only scratch trees
owned by the current checkout and no longer in use.

## Selection and diagnostics

First-party TUs are `.c`, `.cc`, `.cpp` and `.cxx` files below `src/`,
`include/`, `test/` and `tools/`, excluding the upstream RmlUi GL3 backend at
`src/luminumbra_client/ui/gl3/`. Changed sources select every database command
variant and the variants that include them. Changed sources and headers scan
every configured first-party variant using its actual compiler, defines, include
paths and working directory, both normally
and with `__clang_analyzer__`. Transitive, conditional and generated headers
are included. New headers are scanned too, so newly shadowing includes count.
Literal `configure_file`, `file(COPY_FILE)` and single-file `file(COPY)` outputs
are mapped back to their inputs, including chains of copies, only when every
inspected CMake script uses the supported literal assignment/copy syntax.
Control flow (`if`/`elseif`/`else`, `foreach`, `while`), functions, macros,
includes, other commands and unsupported syntax invalidate all mappings.
The reader does not interpret CMake or guess which branches execute. This
conservatively selects the full configured scope for header edits in the current
repository, including its engine-version generation script. Unresolved copy
relationships, generated dependencies with unknown inputs, and changed headers
without a proven consumer select the full configured scope, with the fallback
reason included in the report. Header edits never silently select no work.

Deleted sources/headers and build/flag/dependency or unknown native inputs
select the full configured scope. Scans which fail, omit the TU, name missing
dependencies, or cannot be parsed fail the check. Missing changed-TU database
entries fail even for optional backends, unless dependency scans prove that the
source is an included-only input consumed by configured translation units.
Unsupported wrappers, response files, plugins, modules and flags creating extra
outputs fail visibly. Compiler
options use an allowlist; unknown options are refused before execution. Exact
codegen flags include PIC, exception/RTTI controls, fast-math controls,
`-fno-stack-protector`, `-fno-fat-lto-objects`, `-fpch-instantiate-templates`,
`-flto`/`-fno-lto`, `-flto=auto`/`-flto=thin` and `-ffp-model=precise`.
The x86 ISA allowlist accepts enable/disable forms for avx, avx2, avx512dq,
avx512f, bmi, f16c, fma, lzcnt, popcnt, sse, sse2, sse3, ssse3, sse4.1 and
sse4.2; arbitrary `-m*` and `-f*` options remain refused. Bare `-W` is preserved.
Output options such as `-o`, `-MF` and `-MT` are consumed and removed;
include paths such as `-isystem` are consumed and preserved. Supported
compiler commands are GCC/Clang drivers, optionally wrapped by ccache/sccache;
commands are argument vectors, never evaluated by a shell. Option values are
consumed according to an explicit arity table and cannot count as source
operands. Every entry must have exactly one positional source matching its
normalized database `file`; mismatches, multiple
sources and missing sources fail before any compiler runs. CMake's paired
`-Xclang -include -Xclang HEADER` is normalized to a textual `-include` only
when the header exists and resolves inside the build tree. Binary
`-include-pch FILE` (including its paired `-Xclang` form) is dropped only when
FILE resolves inside the build tree and is the matching HEADER plus `.pch`.
This lets dependency scanning, compilation and tidy use the textual header
without requiring a prebuilt binary PCH; compile correctness must not depend
on that cache. GCC's `-include cmake_pch.h`/`cmake_pch.hxx` likewise requires
an existing header resolving inside the build tree. Other ordinary GCC/Clang
textual `-include` arguments are preserved and can supply the matching header.
Every forced include (`-include` or `-imacros`) must name an existing file
directly, relative to the command directory or by absolute path. Include-search
names must be replaced with absolute paths. An adjacent `.gch` or `.pch` file,
directory or link causes an actionable refusal; remove that cache before
replaying. Both the spelled header path and its resolved target are checked,
at database validation and again for dependency, compile and tidy replay.
PCH generation (`-x c++-header`, `-Xclang -emit-pch`) remains refused for
first-party sources; dependency-only generation entries are outside selection.
Other pass-through, unknown separate-value options and MSVC/clang-cl driver
syntax are refused, including plugins, specs, tool wrappers, profile-data paths
and response files.
The selector scans dependencies afresh. Each invocation reports selected files,
variant/scan counts, scope, selection time and check time. `included_sources`
lists first-party source inputs without their own database entries that the
ordinary or analyzer scans prove are consumed. No-native selections report
success.

Compile commands retain configuration/determinism options and replace object
and dependency outputs with isolated scratch objects; objects are removed on
completion. They always use `-c`, never link. `--ccache` uses the provisioned
cache; the resulting compiler arguments, including warnings, distinguish
ccache entries. The report's `command_fingerprint` covers the selected variants'
resolved source paths, working directories and complete ordered compiler inputs.
With a warning profile it also covers the appended layer, resolved diagnostic
baseline content and clean prefixes. It describes commands and calibration,
not a saved check result; checks always execute again.

By default warning flags come exclusively from each variant in
`compile_commands.json`; no warnings or fatal categories are added, removed or
reordered. A database
configured with the recipe above carries CMake's strict `-Wall -Wextra
-Wpedantic -Werror -Wno-error=unused-parameter` policy on targets routed through
`luminumbra_configure_first_party_target`. The client and QA libraries retain
their documented exclusion from that policy. A source compiled by several
targets keeps each target's own flags and exceptions. Tests derive the strict
policy from the CMake helper and check both a strict target and the excluded
client, as well as ordered warning overrides on duplicate source variants.

For an optional MSVC `/W4` approximation, add `--warning-profile msvc-approx`
to the **compile** invocation. `--warning-profile none` is the default. Each
variant's complete ordered database flags are replayed first, followed by the
deduplicated flags from the ordered `MSVC_APPROX` table in the helper:

| MSVC warning | GCC approximation | Clang approximation | Rationale |
| --- | --- | --- | --- |
| C4456 | `-Wshadow` | `-Wshadow-all` | A local declaration hides another local declaration. |
| C4457 | `-Wshadow` | `-Wshadow-all` | A local declaration hides a function parameter. |
| C4458 | `-Wshadow` | `-Wshadow-all` | A declaration hides a class member, including inherited members. |
| C4459 | `-Wshadow` | `-Wshadow-all` | A declaration hides a global declaration. |
| C4244 | `-Wconversion -Wnarrowing` | `-Wconversion -Wnarrowing` | Detect possible loss of value or precision, including C++ list initialization. |
| C4267 | `-Wconversion -Wsign-conversion` | `-Wconversion -Wsign-conversion` | Detect loss of width or changes of signedness when converting `size_t`. |

`-Wnarrowing` is omitted for C; explicit `-x c`/`-x c++` and C++ drivers are
respected. The profile adds no `-Wall`, `-Wextra` or `-Werror`. Its diagnostics
inherit each target's fatal/nonfatal policy, so excluded client/QA targets
remain nonfatal and `-Wno-error=unused-parameter` remains unchanged. If the
database explicitly configures any shadow or conversion/narrowing subgroup,
the profile conservatively leaves that entire family unchanged. This preserves
target disables, demotions and narrower exceptions such as
`-Wno-error=sign-conversion`, `-Wno-shadow` and `-Wshadow=local` across compiler
differences in group precedence. `-w` and `-Wno-everything` disable all warning
additions. Generic `cc`/`c++` aliases are identified with a local `--version`
probe; unidentified drivers fail visibly. The profile sets plain diagnostic
formatting so GCC and Clang baseline records can be parsed without source-caret
snippets or terminal colors.

These flags cover more cases than the corresponding MSVC warnings. Calibrate
on a known clean revision accepted by native MSVC CI before using the profile
as a blocking check. The following opt-in capture records diagnostics only
from selected variants; selection and base-ref rules are the same as above.
Capture every scope for which exemptions are needed, separately for each
compiler/configuration. Use a fresh local baseline destination under `scratch/`:

```bash
nice -n 10 python3 -I -B tools/ci/changed_tus.py compile \
  --build-dir scratch/local-gcc --base-ref "$base_ref" --jobs 2 \
  --warning-profile msvc-approx \
  --write-warning-baseline scratch/gcc-warning-baseline.json

nice -n 10 python3 -I -B tools/ci/changed_tus.py compile \
  --build-dir scratch/local-gcc --base-ref "$base_ref" --jobs 2 \
  --warning-profile msvc-approx \
  --warning-baseline scratch/gcc-warning-baseline.json
```

Capture first verifies the target's original database policy, then records only
diagnostics in families added by the profile. Ordinary compiler errors and
native policy failures cannot be calibrated away. Publication occurs only
after all selected variants pass these checks; existing files are never
overwritten and failures remove temporary objects and baseline files. Capture
is an explicit acceptance operation: never capture a new baseline just to make
a failing change pass. Keep baseline files local and review them against the
known clean native result.

Replay also verifies the original target policy. An exemption must match the
complete ordered command variant, diagnostic path, line, column, warning option,
message and offending source-line content. A new diagnostic, changed offending
line, changed flags, unrecognized error, or partial diagnostic stream still
fails. GCC/Clang diagnostic formats are recognized separately, and diagnostics
remain visible with an accepted-baseline count. Calibration refuses errors
with effective `-Wfatal-errors`, since early termination could hide a new error;
compiler error-limit failures also remain blocking. Baselines are versioned
JSON, read on every invocation, with no result cache. Changes to compiler
versions or dependencies require fresh calibration, as command identities do
not hash compiler binaries or dependency contents.

Repeat `--conversion-clean-prefix src/some/directory` to require a known clean
conversion scope: matching conversion diagnostics cannot be exempted, either
in that path or from headers included by a TU in that path. Prefixes must be
existing checkout-relative directories; escaped paths are refused. Outside
these scopes only exact baseline diagnostics receive exemptions; new conversion
warnings retain the target's normal fatal policy. Prefixes do not suppress
shadow or ordinary compiler diagnostics. Calibration options require the
profile; warning profiles on `tidy` are refused before selection.

This approximation cannot validate MSVC `/W4 /WX`; native MSVC validation
remains required. Changing the target's shipping warning policy still requires
updating CMake and regenerating the database using the CI configuration.

Tidy runs the repository `.clang-tidy`, whose `WarningsAsErrors` is empty.
`--also-ci-gate` additionally reproduces the curated blocking configuration
from `scripts/tidy.sh` used by `.github/workflows/ci.yml`, including its
thresholds and fatal diagnostics. All gated translation units share the same
global-state checks. The header filter covers checkout paths under `src/`,
`include/`, `test/` and `tools/` and excludes build and dependency trees.
The helper reads the literal configuration without executing the
script, and fails if that format is unsupported. The additional gate reads the
script's file filter too: only TUs under `src/`, `test/`, and `tools/`, excluding
the GL3 backend. Other selected TUs still receive the repository configuration.
Each command variant gets a
separate temporary database so all target-specific configurations are analyzed.
Failed compiler or tidy processes return nonzero with their diagnostics.

## Fast hosted validation

`Fast compile / GCC + clang-tidy` runs on a standard `ubuntu-24.04` runner,
including draft pull requests, with a separate 20-minute timeout. It starts
as a non-required check while warning baselines and duration are calibrated.
Existing native lanes, full-tree tidy and draft merge guards remain authoritative.
A successful fast result never substitutes for them. Ordinary small changes
target ten minutes; shared-header changes can select the full configured tree
and exceed the replay budget described below.

The job uses `tools/ci/changed_tus.py route` against the locally fetched merge
base (pull-request base SHA or push predecessor). Only paths already proven
non-native by `tools/ci/ci_paths.py` qualify for an explicit
`No native work: verified documentation/Python-only changes` success. Python
CI infrastructure, generators and unknown files take the native path. Missing
history and empty diffs require conservative full selection; manual runs use
that path too. Routing does not fetch or change the existing lane classifier.

Hosted Ubuntu builds use the [Linux CI image](@ref linux-ci-image) when its
digest is set and the pull succeeds. Otherwise `tools/ci/packages` installs
the selected lists using the layered cache and Ubuntu-only apt sources.

For native work the job uses Linux configuration dependencies plus GCC,
Clang 18, clang-tidy 18 and ccache. It configures separate
Release GCC and Clang compile databases with tests exposed and Diligent off.
The pilot reflection executable remains in both databases without `slangc`,
excluded from the default build. Shader generation and reflection-parity CTest
registration still require `slangc`; tool-present builds retain their existing
sources, flags, dependencies and tests. Offline contracts evaluate the target
declaration across Windows, Apple and Linux link branches and exercise its
compile and both tidy plans. Native database generation remains CI qualification.
Configuration generates engine/stb headers; the only build target is `glad`
for its generated headers. It does not link engine/test targets or run CTest.

The two configurations restore an exact `sources-v1-Linux-core` snapshot keyed by
the vendor declarations, dependency lock template, RmlUi manifest, verifier and
Jolt overlay inputs. A miss fetches the 16 core dependencies and both packs
once with `offline_deps.py snapshot`; the committed lock remains unchanged.
The resolved lock travels with the cache. Each `stage --build-local` verifies
declarations, resolved Git revisions, submodules and SHA-256 source digests,
then copies sources into separate GCC and Clang scratch directories. No build
tree, generated headers, Git administration for staged sources or compiler
objects are restored. FetchContent builds remain local to each build root.
`GLAD_REPRODUCIBLE=ON` uses the verified bundled registry and platform header
instead of downloading `gl.xml`. Each build root verifies both
owned sources against their manifests and patches using the staged packs.
Fully disconnected mode is not enabled by this stage.

Only main/devel pushes save the verified snapshot, before configure can modify
any sources. The uncompressed bundle, including Git metadata and resolved lock,
must fit a 500,000,000-byte save cap; an oversized bundle remains runner-local.
PRs and manual runs only restore. The existing cleanup policy retains the newest
source generation per branch within its unchanged 9.5 GB repository budget,
with its existing head and one-hour creation-recency protections. Misses still work, and invalid restored sources fail verification.

The fast job has no `needs` consumers. Required GCC, full tidy, ASan, preview
and performance jobs do not depend on it. ASan's separate `fast-lane` job runs
Python contracts before admitting ASan shards; that fail-fast dependency remains.
A Fast compile job timeout therefore cannot retroactively cancel those jobs via
the workflow graph. A newer PR run can cancel an older run through workflow
concurrency. Cross-workflow tier cancellation would require an external caller;
the campaign gate's cancellation behavior cannot be established from this repo.
The supplied log's roughly 12 minutes of dependency fetching before replay
matches the previously cold, duplicate FetchContent populations. It does not
distinguish ordinary transfer cost from runner network contention or retries.
The `ci` command shares the local dependency selector, scans ordinary and
analyzer contexts and unions both compiler selections. Within the replay budget
it replays all variants of every selected file. Each compiler's dependency scan
must prove consumption of changed sources, including included `.cpp` inputs
without their own database entries. A changed source with no configured consumer
fails with `missing compile database entry (possibly disabled configuration)`;
this includes standalone sources and sources included only by absent targets.
A cross-selected TU missing from either database also fails visibly.
The `gcc_unconfigured_sources` and `clang_unconfigured_sources` report fields
list tracked first-party sources with neither their own entry nor a proven
consumer in that compiler's scans. Included sources with proven consumers are
excluded. Unsupported platforms/backends retain their specialized full gates.

The default `CI_REPLAY_VARIANT_BUDGET` in `tools/ci/changed_tus.py` is 5 total
command variants across GCC and Clang, counted after union and target expansion.
When a source or build input changes, an oversized selection still defers as a
whole after admission and fingerprinting. Missing consumers, malformed inputs,
failed dependency scans, compiler or tidy errors and publication failures still
fail the job.

When headers are the only native changes, CI scans in worker-sized batches.
It tries literal includers first, favoring the header's own module and breaking
ties by repository path. Include text only affects priority. Compiler scans in
either context establish consumption. CI stops when confirmed consumers exceed
the replay budget or time runs short. It gives confirmed consumers first choice
of replay slots, keeping all variants of each file together. The time estimate
uses whole worker batches, the costs below, any extra recorded tidy time and a
15-second margin for setup and reporting.

The summary and evidence list successful GCC compiles in `header_coverage.compiled`
and the remaining candidate files in `header_coverage.left_for_full_build`.
A file counts as compiled only once every GCC variant succeeds. An incomplete
scan leaves every configured file in the candidate set because additional
consumers are unknown. In that case `scan_complete` is false and the
`*_unconfigured_sources` fields say they were not evaluated. A clean subset
reports `partial`, or `deferred` if no file fits. Both exit 0. The required
builds and tidy shards cover the rest. Only a complete scan and successful
replay of the entire selection can report `passed`.

A change outside the C and C++ suffixes selects every unit when it could change
how one is configured, compiled or linted. Python test suites under `tools/ci/`,
`tools/gates/` and `tools/qualify/` (except those a build step runs) and
workflows other than `ci.yml` cannot, so they select no unit by themselves.

Outside the bounded header case, dependency scans run for a selection that
is not already full, a deleted source or header, a changed source with no
command of its own, or a full selection that fits the replay budget. Otherwise
the full selection is certain to be deferred and the scans are skipped, even
when changed sources and headers accompany the input that forced it. The report
records `scan_skipped`, the `*_unconfigured_sources` field says it was not
evaluated, and `selection_explanation` names the paths that selected every unit
(or none). A deferred job says that it compiled and linted nothing. The strict
ratchet then scans its own scope itself.

The `route` step never selects translation units: its summary always shows
`selected: []` and carries a `selection_note` saying so. The `ci` step prints
why it selected (changed paths, or the full-selection reason), the selected
count and its first entries, and one progress line per finished scan, compile
and tidy unit on stderr.

The `ci` command also owns a wall-clock budget, `CI_TIME_BUDGET_SECONDS`
(1200, overridable with `--time-budget-seconds`, which must be finite and
positive), covering scans, compiles, tidy and the compiler header-search probes
that replay admission runs. The fast-compile job has `timeout-minutes: 35`
(`CI_JOB_TIMEOUT_SECONDS`, pinned to the workflow by a test) and spends an
unpredictable time on checkout, dependency restore and two configures first.
The job therefore records its start time in its first step and passes it as
`--job-started-epoch`; the command shortens its budget so it ends
`CI_JOB_RESERVE_SECONDS` (180) before the job timeout, and stops at once with
the named result when setup alone used that time. Units that have not started
when the budget ends are skipped, and any external tool still running is killed
at the deadline. The command then publishes evidence with
`status: budget_exceeded`, a `reason`, the `unfinished` units per phase and a
`progress` snapshot, and exits with status 3 instead of being cancelled by the
job timeout with no evidence.

Scans, compiles and tidy share a deadline. A tidy unit whose recorded
time is at least the budget left when the tidy phase starts therefore cannot be
judged, and running it would only end the whole job `budget_exceeded`. The
recorded seconds per source file live in `tools/ci/fast_tidy_timings.json`
(`version` 1 and a `tidy_seconds` map of repository path to positive finite
seconds; a missing file records nothing and a malformed one refuses). Such a
unit is named up front (`unjudged: <file> [variant N]` on stderr), is not
tidied, and is listed in `unjudged` in the evidence. The other units still run,
the result is `status: unjudged` (never `passed`) and the exit status is 0 like a
`deferred` selection: the full required clang-tidy shards still judge the unit.
A unit with no recorded time still runs, and if it overruns the result is
`budget_exceeded` as above. Every finished unit's seconds are in
`progress.unit_seconds`; refresh the file from there. The seed entry for
`test/rendering/render_smoke_test.cpp` is a lower bound, not a measurement: its
tidy did not finish in the 441 seconds left on one run, so it stays until a
finished run records the real time.

The sizing estimate is 60 CPU-seconds per GCC compile and 90 CPU-seconds per
tidy configuration, with two tidy configurations per Clang variant. Five total
variants allow at most 7 replay minutes on two vCPUs, including partially
occupied worker batches: a nonempty union requires at least one variant in each
compiler database. The 20-minute command budget also covers scans and
admission. Hosted duration qualification of these estimates is pending.
There is no recorded hosted percentile distribution in the workflow or these
docs. The reported observations are one similar-head success at 15.5 minutes
and three cap cancellations at 20 minutes during concurrent PR validation;
the cancellations are censored observations, not completed durations. Keep the
20-minute cap while collecting cold/warm source-cache hits, configure and replay
times, and completed job durations. Those measurements should determine whether
a different cap is justified; the current evidence supports no replacement value.

Campaign gate proposal (outside this repository): recognize a distinct
`Fast compile cap reached (20 minutes)` outcome only from the exact workflow/job
identity and an explicit timeout conclusion or runner timeout diagnostic.
Cancellation or elapsed time alone is insufficient. Record a durable retry claim
keyed by run ID and job ID, verify that the candidate SHA is still current and
the run has completed, then request one job-specific rerun with its dependents.
Fast compile has no dependents, so successful heavy jobs need no replay.
Do not cancel active heavy workflows for this advisory timeout. Follow the new
attempt in the same gate process, checking its workflow/SHA identity and latest
result. The retry request does not resolve the cap or satisfy required checks;
only verified rerun results can resolve the original outcome under the existing
audit policy. Preserve all failure/freeze audits, fail closed on ambiguous
identity or missing timeout evidence, and leave a second cap or ordinary failure
for explicit resolution. This proposal does not apply to superseded runs, manual
cancellation or qualification captures. No gate script changes are made here.

GCC compiles use isolated scratch object paths. The first-party CMake helper
adds the private `LUMINUMBRA_FIRST_PARTY_WARNING_POLICY=1` definition for every
configuration and compiler. CI reads that definition from each command variant:
helper targets use the shared `msvc-approx` profile and independently make
all/extra/pedantic, shadow=global, conversion, sign-conversion, narrowing, unused
and missing-field-initializers fatal, even when a target already configures a
warning family. Other targets remain selected and replay only their normal
compile-database flags, including their own fatal/nonfatal warning policy.
Source ownership does not imply helper membership; variants of the same file
can have different policies. Unsupported marker values or undefines refuse
before compilation. Reconfigure existing databases to include the marker.
CI accepts the first-party CMake helper's `-Wno-error=unused-parameter`, then
appends `-Werror=unused-parameter`: that helper's MSVC `/W4 /WX` policy enforces
C4100 without an exception. Local calibration preserves the original demotion.
For helper targets, CI conservatively refuses other per-diagnostic disables
and demotions because subgroup precedence can defeat group enforcement.
Entirely warning-disabled helper commands are also refused. The fast lane never
reads or writes warning-calibration baselines and adds no diagnostic suppressions.
MSVC remains necessary to validate C4456–C4459 and native conversion diagnostics.

Each selected Clang command variant gets an isolated temporary database.
clang-tidy-18 (falling back to clang-tidy) first runs the repository `.clang-tidy`
configuration, whose additional findings remain advisory; parsing/tool failures
still fail the lane. It also runs the curated fatal configuration through
`scripts/tidy.sh --files0-from FILE`. That option accepts a strict NUL-terminated
list of existing first-party sources present in the database, preserves unusual
filenames, rejects malformed/missing/outside-checkout entries, and cannot be
combined with `--changed-from`. An explicitly empty list succeeds. The CI
orchestrator allows at most four workers and uses two; each per-variant shell
gate uses one worker. Temporary databases, manifests and objects are removed
on success and failure. The existing full-scope tidy invocation is unchanged.

Runner-local ccache has a separate directory and a 250 MB maximum. Its namespace
includes compiler version/path identity, Release configuration, resolved ordered
arguments and working directories, the fatal warning profile, build/dependency
CMake content, the dependency lock and selector/tidy policy content. ccache's
own keys additionally cover compiler content and preprocessed dependencies.
No result cache can omit selection scans or tidy. Compiler objects remain local;
the separate source cache described above shares the existing Actions storage
budget and cleanup policy. Selected files, every command variant (working directory and
command digest; full arguments in the log), unsupported configurations,
scan/compile/tidy timings and local cache statistics appear in the job summary,
including failure diagnostics when validation fails. A combined command
fingerprint covers both compiler contexts, effective GCC warning flags and both
tidy policy files. The `--evidence-file` JSON records the same result, including
deferrals, and is uploaded under the native-route condition even after failure.
Evidence is published atomically from a temporary file closed before replacement;
failed serialization, writes or replacement preserve prior evidence. Summary or
evidence publication failure fails the lane, overriding any pending replay
exception or cancellation after restoring the caller's cache namespace.

Hosted validation is still needed for dependency provisioning, generated headers,
real GCC/Clang warning baselines, both tidy configurations, duration on small
and shared-header changes, and actual ccache resource usage. Mocked helper tests
do not establish native success.

## Strict diagnostics ratchet

`tools/ci/strict_ratchet.py` compiles the changed client translation units, and
every one that includes a changed header, with `-Wall -Wextra -Wpedantic -Wshadow
-Wconversion -Wsign-conversion` (plus `-Wshorten-64-to-32` under clang) and
compares the diagnostics with `tools/ci/strict_diagnostics_baseline.json`. The
baseline maps each translation unit, compiler, diagnostic file and warning option
to a count, with no line numbers, so unrelated edits do not churn it. Any
diagnostic above its allowed count fails; fix it, do not baseline it. A fixed
diagnostic leaves a stale entry that also fails until
`python3 tools/ci/strict_ratchet.py --shrink-only` removes it. The command never
adds an entry, and `--target REV` refuses a baseline that grew over `REV`. The
fast-compile job runs it after the selected replay. The 600-second step budget
also respects the time left in the job after its reserve. Exhausting that budget
during a scan or compile fails with exit 3.

A header edit is analyzed through the units whose dependency scan includes it,
even when `changed_tus.py` falls back to every unit because the configure
provenance is incomplete. Each compiler's own database is scanned and the
consumers are kept per compiler, so a unit that only clang (or only gcc) builds
is not lost. A changed header template such as
`src/luminumbra_common/core/EngineVersion.h.in` selects the units that include its
exact generated path in each compiler's build directory. The ratchet attributes
diagnostics at that path to the template. Before scanning, it checks the hashes
of both files against the adjacent `.sha256` file written by CMake. Reconfigure
each affected build directory after a template edit or if the hashes are missing.

For header changes, fast-checks passes complete raw, per-command dependencies
to the committed-only ratchet through a temporary file on the same runner.
Early stops publish no scan file or digest, so the ratchet scans its own scope.
Before reuse the ratchet checks the SHA-256 from the preceding step, both ordered compile
databases, the job and include environment, and the configured checkout's
content digest. The digest includes generated and untracked files, so even
a new header that shadows an existing include invalidates the scans. The
ratchet repeats selection using these dependencies. The merged fast-checks
file list cannot establish per-compiler consumers. Missing, incomplete or
mismatched scans trigger fresh scans of both databases. Local runs scan
afresh. Only the usual fast-checks evidence is uploaded.

In committed-only CI runs, a `release/vX.Y.Z(-rc.N)` pull request to `main`,
or a main push merging newly promoted devel ancestry, can reuse devel's ratchet.
The checker finds a common ancestor with `origin/devel` and requires identical
content and modes, except `VERSION` and `docs/release-gates/` metadata. It prints
`promotion: units already ratcheted on devel` in the log and step summary and
analyzes zero pairs. This also works when devel has advanced since the cut.
Missing history, release-only code changes, ordinary PRs/pushes and local runs
retain the normal selection and limit. Explicit `--all`/`--tu` runs still analyze
units. No per-release override is needed.

For pull requests and pushes, the fast job checks up to 40 compiler-unit pairs
directly. Above 40, `--shard-output` sends the entire selection to the
**Strict diagnostics** matrix. Each job rebuilds one compiler's database and
runs `--shard` with at most 40 compile commands and the same 600-second budget.
All target variants of a source stay together because they share a baseline
count. A missing source or changed command count fails the job. All shards
run even if one finds a violation. CI validates deferral records but always
analyzes the full selection, including reviewed pairs.

### Recording a strict diagnostics deferral

The following rules apply to local runs without `--shard-output`. A local diff
above `--max-pairs` (default 40) samples the first pairs in path then compiler
order, up to the same cap. It plans one pair per worker for each full 15
seconds left after selection. This allows 25% headroom over the estimated 12 seconds per pair.
For example, 200 seconds left with two jobs permits a sample of 26 pairs.
The summary records the full selection size, remaining time and sample size.

If even one sample pair cannot fit, the ratchet fails with exit 5
(`insufficient_sample_budget`) before compiling, even with a matching
schema 1 override. A violation in any analyzed pair exits 1. A clean sample
without an accepted override exits 4 with `strict ratchet deferred`.

For a local review, use one `tools/ci/strict_ratchet_deferrals/<slug>.json`
per PR. Choose an unused, descriptive slug such as `audio-header-rename` and keep it across merges
from devel. Use 1–64 lowercase ASCII letters, digits and single hyphens. Start
with a letter, end with a letter or digit and omit PR numbers. If another
change has a similar name, add a distinctive suffix. Update only your own file.

Local diff checks and CI validate every `*.json` directly in that directory and,
during the transition, the legacy `tools/ci/strict_ratchet_deferral.json` if
present. A malformed record fails the check with exit 2 and its filename,
even if the record is unchanged or a different record matches.

Both schemas and the legacy file apply only when the oversized diff under
review adds or modifies the record. Local runs include staged, unstaged and
untracked changes unless you pass `--committed-only`.
Once landed, unchanged records are inert and may be pruned at any time.
The log counts ignored records and names them when there are five or fewer.
To test one file in isolation, pass `--deferral-override PATH` with its
checkout-relative path. The same diff rule applies.

**Schema 2** records the compiler-unit pairs checked locally. Run the full diff
with both compile databases. This example checks the entire scope.

```bash
python3 -B tools/ci/strict_ratchet.py --gcc-build-dir build/fast-gcc \
  --clang-build-dir build/fast-clang --base-ref origin/devel --jobs 2 \
  --all \
  --write-reviewed-override tools/ci/strict_ratchet_deferrals/audio-header-rename.json \
  --reason "Reviewed both compilers after the shared header rename"
```

The writer requires a non-empty reason. After a clean full run it creates the
directory if needed and writes or replaces the named file. A partial run,
`--tu`, `--seed` or `--shrink-only` cannot produce it.
Commit the generated file for review. Its only keys are `schema`, `reviewed`
and `reason`. The `reviewed` array contains sorted, unique fingerprint lines,
each with `gcc` or `clang`, one space and a repository-relative POSIX path.

For an oversized diff without an exact schema 1 match, the local ratchet
combines the schema 2 lists added or modified in that diff. Each compiler and path pair counts once,
even if several records cover it.
It skips reviewed pairs still selected and logs the count outside the selection.
If the reviews cover everything, it analyzes zero pairs. Up to 40 remaining
pairs are checked within the same time budget. If four pairs join 78 reviewed
pairs, the gate reports
`strict ratchet (schema 2): accepted reviewed override: 78 reviewed, 4 analyzed`
on success. If more than 40 pairs remain, it applies the bounded sample to
those pairs and still defers. Extend the review by repeating the full local run
for the new total.

**Schema 1** accepts only the exact lowercase SHA-256 fingerprint printed on
deferral. Save the following object in your own slug file. An exact match takes
precedence over schema 2 so the entire original bounded sample must pass.

```json
{"schema": 1, "selection": "<sha256 from the deferred message>", "reason": "<why>"}
```

A `selection` fingerprint covers the sorted pair list and the paths and contents
of changed C++ sources, headers, header templates and configure inputs. Changing
an unsampled source invalidates the approval even when the same pairs remain
selected. Use `--refresh-deferral` to update older pair-only records for review.
For a **full-tree** selection with a changed header, template or configure input,
the deferred message suggests `full_tree_inputs`.

```json
{"schema": 1, "full_tree_inputs": "<sha256 from the deferred message>", "reason": "<why>"}
```

This fingerprint covers the diff's changed sources, headers, header templates
and configure inputs
(`CMakeLists.txt`, `CMakePresets.json`, `*.cmake` and `cmake/`). For each one it
records the path and a digest of the diff's own added and removed lines, without
line numbers or context. A devel landing that adds or renames a unit, or edits
another part of a shared file such as `test/CMakeLists.txt`, keeps the record
valid. Changing the PR's own edits to those inputs invalidates it. With
`--committed-only`, a selection still counts as full when it misses only units
devel added after the
branch tip. A full-tree selection without such an input (only source edits)
offers `selection` alone. A schema 1 record holds exactly one of the two keys.

A `selection` record can still go stale when devel adds or removes a unit.
In a committed-only local check of a single merge, the ratchet can verify the
selection at the branch tip by discounting the units devel added and restoring
up to four units devel removed. The changed input identities must still match.
On success the log prints `strict ratchet warning:` with the replacement record
and raises a GitHub warning annotation. Any other mismatch, including a change to
the PR's own selection, still defers. The message names the unmatched records.

To refresh or migrate a record, run the following from the branch, with no
compile. It keeps the reason and rewrites the fingerprint in place. A full-tree
selection with changed inputs gets `full_tree_inputs`; any other selection gets
the current `selection`. Commit the result.

```bash
python3 -B tools/ci/strict_ratchet.py --gcc-build-dir build/fast-gcc \
  --clang-build-dir build/fast-clang --base-ref origin/devel \
  --refresh-deferral tools/ci/strict_ratchet_deferrals/<slug>.json
```

Pass `--committed-only` to ignore uncommitted edits, as CI does. The command
refuses schema 2 records and leaves a record unchanged when the selection is
within `--max-pairs`.

The step summary identifies the matching schema. The log names the accepted
records and their reasons.

### Running the ratchet locally

Local runs also cover staged, unstaged and untracked changes, so the command
checks an edit before it is committed. CI passes `--committed-only`. Use the
same build directories locally.

```bash
python3 -B tools/ci/strict_ratchet.py --gcc-build-dir build/fast-gcc \
  --clang-build-dir build/fast-clang --base-ref origin/devel --jobs 2
```

If either Ninja compile database is stale, `strict_ratchet.py` and `changed_tus.py`
exit 2 before selection and print the CMake command to run for that directory.

Pass `--tu PATH` to check named translation units instead of the diff. Seeding
the whole scope (`--seed --all`) is a maintainer operation for a deliberate
baseline reset and takes about an hour at two jobs.

## Python helper checks

These checks use stdlib Python, local Git fixtures and mocked compiler/tidy/network execution. They
do not require configuration, native compilation, linking or a test runner.
Their fixtures live under `scratch/` and are removed on completion. Use a
fresh temporary directory and remove it after the suites:

```bash
mkdir -p scratch/helper-check-tmp
export TMPDIR="$PWD/scratch/helper-check-tmp"
nice -n 10 python3 -I -B tools/ci/test_changed_tus.py
nice -n 10 python3 -I -B tools/ci/test_offline_deps.py
nice -n 10 python3 -I -B tools/ci/test_tidy_shard.py
nice -n 10 python3 -I -B tools/ci/test_workflow_policy.py
rmdir scratch/helper-check-tmp
```

The selector and dependency suites share registrations in
`tools/ci/local_check_contracts.cmake`, included by `tools/CMakeLists.txt` and the
compiler-free CTest project, and remain in the standalone Python plan in
`tools/ci/ci_paths.py`. Their CI infrastructure paths retain native qualification
routing. The selector has six disjoint whole-case partitions:
`ChangedTranslationUnitsContract` and `ChangedTranslationUnitsContractPart1`
through `ChangedTranslationUnitsContractPart5`. They retain every assertion,
`ci;tools` labels and 30-second deadlines. CI replay, CMake fixtures, process-tree
checks, base-ref subprocesses and locale subprocesses run separately from the
selection cases. Windows retains the four-slot reservation for every partition;
hosted Windows deadline qualification remains pending. Direct invocation and
unittest discovery run the complete suite. Run one partition with
`python3 -I -B tools/ci/test_changed_tus.py --partition 0` (indices 0 through 5),
or append `--list-tests` to inspect its cases.

The selector regressions also run in the fast lane; shell-selection and
workflow-policy regressions run in the public-tree job. Shell tests isolate PATH and record every analyzer
invocation, including tool fallback and failure propagation.

## Acceptance inventory checks

Acceptance refresh and restart custody are specified in
[acceptance-refresh.md](acceptance-refresh.md). Its registered contract partitions include
recovery and custody tests, with eight separate public-tree partitions; all keep
the existing labels and 30-second deadlines. The headroom tooling contract pins
at least eight public-tree scans and bounds the active-region report fixtures
and C++ source-search scope without wall-clock assertions. Run the complete Python suite and
static inventories without a project build. For document generation, choose a
fresh receipt path in an existing caller metadata directory outside the checkout
and Git metadata (the `callerMetadata` variable below):

```bash
python3 -I -B tools/ci/test_check_acceptance_matrix.py
mkdir -p build
python3 -I -B tools/ci/check_acceptance_matrix.py --write-doc build/acceptance-matrix.md --check-doc build/acceptance-matrix.md --preparation-receipt-file "$callerMetadata/document.json"
python3 -I -B tools/ci/validate_public_tree.py --root .
python3 -I -B tools/ci/test_validate_public_tree.py
python3 -I -B tools/ci/validate_assets.py --check config/public-asset-inventory.json
```
