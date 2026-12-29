# Reviewed dependency sources

RmlUi 6.1 uses the upstream source pin
`58c751531f4c1a1eb2dc56f409b8e8a323a0c9ad`
and the tracked patch in `cmake/patches/rmlui-6.1-shadow.patch`. The complete
upstream identity manifest is tracked metadata in
`vendor/rmlui/rmlui-6.1-source.json`. Both inputs use LF checkout bytes on every
platform, and changes to either select the Python and native CI lanes. The patch
renames constructor parameters and their bound uses and moves the unchanged
Top, Right, Bottom and Left aliases after OriginY. Public names, types, enum
values, layouts, defaults and executable operations are preserved.

Basis Universal v1_60 uses the upstream source pin
`323239a6a5ffa57d6570cfc403be99156e33a8b0`.
The manifest in `vendor/basisu/basisu-v1_60-source.json` covers the complete
Git tree, including executable modes. The patch in `cmake/patches/basisu-v1_60.patch`
forwards the BC5 channel selectors for glTF normals and disambiguates two LP64
assertions. The kit builds only the encoder, transcoder and bundled Zstandard
sources selected in `vendor/basisu/CMakeLists.txt`.

Before the first configure, enroll a **fresh build root** once for both sources.

```sh
python3 -I -B tools/ci/rmlui_source.py init --root build/release
cmake --preset release "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
```

The existing `rmlui_source.py` command calls `tools/ci/dependency_source.py`.
Both entry points enroll all pins on `init`. Other operations default to RmlUi.
Pass `--dependency basisu` to select Basis Universal. CMake uses the bootstrap
interpreter for both, with the same exact build root spelling. Each dependency
has its own admission, staging directory and readiness receipt. The shared owner
record binds both manifests and patches, the helper and its compatibility wrapper.

For offline configuration, stage a verified snapshot with
`offline_deps.py stage --build-local` and pass its initial cache to CMake with
`-C`. The cache supplies `LUMINUMBRA_RMLUI_PACK` and `LUMINUMBRA_BASISU_PACK`.
Each pack replaces only the network fetch. Without a pack, the helper fetches
the pinned revision on first use. An invalid pack fails delivery. For fully
disconnected mode, provision both sources first using the
[local recipe](ci/local-checks.md).

For another preset or `cmake -B` directory, pass that exact directory to `init`.
Initialization refuses an existing file or directory. Use a new directory when
the delivery changes or an earlier delivery was interrupted. Existing dependency
caches and source overrides cannot be adopted or patched. Do not remove an
unknown ownership, admission or readiness record to make it eligible.

The build root is an exclusive private developer or CI workspace. Non-cooperating
namespace writers are outside this contract. There is no claim of conditional
unlink by file identity or durable namespace publication across power loss.

CMake populates RmlUi separately. Its empty population directory is distinct
from the identity-specific source destination because FetchContent creates its
source directory before running the download command. The helper downloads only
the fixed upstream URL and full revision, verifies ordinary local Git metadata,
HEAD, index, modes and the complete 1,118-file manifest, applies the exact patch,
and verifies every patched and unchanged file. It publishes the source before
writing readiness. The receipt binds the helper, manifest, patch and provisioning
policy. CMake verifies the completed source before evaluating upstream CMake.

A completed source with matching ownership and receipt can be verified repeatedly
without writes. Partial, mixed, unexpected or ambiguous inputs refuse and require
a new root. The global update-disconnected policy remains in force. Fully
disconnected configuration requires both completed sources and never
fetches a replacement. Source overrides, shared Git administration, symlinks,
reparse paths, path escapes and Windows short-name aliases are ineligible.

`RmlUiSourceScriptContract` exercises publication and read-only repetition against
the full vendor input. The separately registered `RmlUiSourceFixture_*` cases
check file and Git refusals; `RmlUiSourceCommandContract` and its eleven numbered
partitions check workspace and command refusals with exhaustive, disjoint coverage.
Offline authors may
provide an immutable pristine archive extraction directly under their private
`TMPDIR` through `LUMINUMBRA_RMLUI_TEST_SOURCE`; this is a test input only. The
tests temporarily move that input and restore it afterward. Otherwise the suite
fetches the exact revision into its own temporary workspace. No alternate
revision or cache fallback exists.

The Python controls and source checks do not qualify generated compile commands,
native builds, Windows, or minimum-supported CMake 3.20. Those require execution
on their supported lanes. Separate dependency and SDK failures retain their own
qualification requirements.

## Windows gamepads with GameInput {#gameinput-dependency}

The default build uses GLFW. `LUMINUMBRA_ENABLE_GAMEINPUT=ON` requires a
Windows host and target. Extract the public
[Microsoft.GameInput 4.1.327 NuGet package](https://www.nuget.org/packages/Microsoft.GameInput/4.1.327)
outside the checkout. Pass both options to the normal CMake configure step,
using the package directory that contains `native` as the root.

```text
-DLUMINUMBRA_ENABLE_GAMEINPUT=ON -DLUMINUMBRA_GAMEINPUT_ROOT="<package-root>"
```

`cmake/gameinput.cmake` verifies the SHA-256 pins for `native/include/v4/GameInput.h`
and `native/src/GameInput.cpp`. CMake builds the static loader with the client's
toolchain to avoid a dependency on the prebuilt library's MSVC runtime. The
loader resolves GameInput at startup. The build needs no GDK installation
and performs no NuGet restore, runtime download or staging. With the option
off CMake skips the package entirely.

**Runtime.** To use this backend, install a GameInput v4-compatible runtime
on the PC. Microsoft supplies `redist/GameInputRedist.msi` in the package
and documents `winget install Microsoft.GameInput` for development machines.
A newer compatible installation also works. If startup or callback registration
fails, the client logs the operation and HRESULT once and uses GLFW. No
controller has to be present at startup. See
[Microsoft's PC deployment instructions](https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/input/overviews/input-nuget)
and [gamepad input](@ref gamepad-input).

**Licence and redistribution.** The package README records the MIT grant for
the public header and static loader from version 3.5 onward. The v4 header
and loader source carry the notice reproduced in `THIRD_PARTY_LICENSES.md`.
The MIT grant permits copying and linking these files with the notice retained.
This integration vendors no package files and ships only the linked loader
with that notice.

The NuGet manifest points to `LICENSE.txt`, the
[Microsoft GameInput Redistributable terms](https://www.nuget.org/packages/Microsoft.GameInput/4.1.327/License).
Sections 1–3 permit development and testing and allow designated object code
to accompany a substantial application under conditions. These include
protective terms for distributors and end users, indemnity, preserving
notices, and restrictions on endorsement and relicensing. There is no general
right to republish the package or offer the runtime on its own. The repository's
MIT licence alone does not meet those distribution conditions.

Microsoft directs PC game installers to install the redistributable and also
documents [v4 app-local deployment](https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/input/overviews/input-agility-redistributable).
This build leaves the runtime to the user. It never packages the MSI,
`GameInputRedist.dll` or `GameInputRawInputProxy.exe`. Before distributing
any of them with a game, review the applicable distributable list, notices
(including `NOTICE.txt`), installer and agreement obligations for that release.

**Windows verification.** Use separate Release builds for MSVC x64 and MSYS2
UCRT64 with the options above and `BUILD_TESTING=ON`. In each build root run

```text
cmake --build . --target luminumbra_client_app luminumbra_client_qa_app gamepad_input_test gamepad_player_controller_test --parallel 2
bin/gamepad_input_test.exe --gtest_output=xml:gamepad.xml
bin/gamepad_player_controller_test.exe
```

Check the startup test's XML properties with no pad attached. Expect
`backend=gameinput` and an empty `fallback_reason` with a compatible runtime.
On a machine without one, expect `backend=glfw` and a failing operation
and HRESULT. Neither executable should import a GameInput DLL directly.
For a hardware check, attach two mapped pads, confirm the second cannot
steal control, then unplug the first. Verify that held buttons and sticks
on the replacement or a reconnected pad stay quiet until released or centred.

**Hosted compile and test job.** The opt-in `GameInput Windows` workflow
(`.github/workflows/gameinput-windows.yml`) runs the MSVC build and the two
gamepad tests with `LUMINUMBRA_ENABLE_GAMEINPUT=ON` on a hosted `windows-2025`
runner. It starts manually or for pull requests that touch the GameInput and
gamepad input sources, `cmake/gameinput.cmake` or the workflow. It is not a
required check, and no ruleset or aggregate result depends on it. The job
downloads the 4.1.327 package from nuget.org, checks the SHA-256 of the
`.nupkg` against a pinned value in the workflow before extracting it, and
passes the extracted directory as `LUMINUMBRA_GAMEINPUT_ROOT`. CMake then
verifies the header and loader pins as usual. The hosted runner has no pad and
may have no GameInput runtime, so the job's step summary lists the recorded
`backend` and `fallback_reason` and either result passes. The hardware check
above is still needed.

## PIX timing markers {#pix-dependency}

`LUMINUMBRA_ENABLE_PIX_MARKERS=ON` requires a Windows MSVC build. Extract the
public [WinPixEventRuntime 1.0.240308001 NuGet package](https://www.nuget.org/packages/WinPixEventRuntime/1.0.240308001)
outside the checkout. Pass the directory that contains `Include` and `bin`:

```text
-DLUMINUMBRA_ENABLE_PIX_MARKERS=ON -DLUMINUMBRA_PIX_ROOT="<package-root>"
```

CMake checks that the header, x64 import library and DLL exist, then copies the
DLL beside the executables. It never downloads the package. It does not check
hashes: compare the package with the version above. The package is MIT licensed.
With the option off, no PIX source is compiled.
