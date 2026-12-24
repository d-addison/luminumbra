# Third-Party Licenses

Luminumbra is distributed under the MIT License (see `LICENSE`). It builds on the
third-party projects below, each under its own license.

Each entry identifies how the build obtains the dependency:

- **external** — supplied by the developer outside the repository
- **vendored** — source is committed in this repository, usually under `vendor/`
- **fetched** — provisioned at configure time from upstream or a local cache
- **staged offline** — build-only host tools built from hash-pinned source archives
  supplied in a local directory (see [Host shader tools](#host-shader-tools-build-only))

---

## Vendored

| Project | Use | License |
| --- | --- | --- |
| [FastNoise2](https://github.com/Auburn/FastNoise2) | Coherent noise for terrain generation | MIT |
| [cgltf](https://github.com/jkuhlmann/cgltf) | Single-header glTF 2.0 / GLB parser | MIT |
| [Monocypher](vendor/monocypher/README.md) | Ed25519 mod package signatures | BSD-2-Clause OR CC0-1.0 |
| [RenderDoc](https://github.com/baldurk/renderdoc) (`renderdoc_app.h` only) | In-application graphics capture API | MIT |
| [Steam Audio](vendor/steam-audio/README.md) | Modified reverb core | Apache-2.0 |
| [Steam Audio SDK](https://github.com/ValveSoftware/steam-audio) | Headphone direction and traced reverb; pinned release binary, optional ([notices](vendor/steam-audio-sdk/NOTICE.txt)) | Apache-2.0 |
| [SADIE II](https://zenodo.org/records/12092466) | Measured head-related filters, subject D1; pinned download, optional ([notices](vendor/steam-audio-sdk/NOTICE.txt)) | Apache-2.0 |
| fdlibm | Binary64 script trigonometric kernels and constants | Sun permissive notice (below) |

The FastNoise2 copy in `vendor/fastnoise` includes a local correction to AVX
reciprocal and reciprocal-square-root evaluation. A separate translation unit
uses precise operations so CPU-specific estimates cannot change cave occupancy.
The upstream generator expressions and explicit fused operations are retained.

### fdlibm

The binary64 extension in `src/luminumbra_common/core/DeterministicScriptMath.cpp`
uses fdlibm trigonometric kernels, coefficients and the `2/pi` table. Its fixed
integer argument reducer and double-double logarithm, exponential and power
composition use only IEEE basic operations. Square root uses the IEEE operation.
The existing binary32 helper retains its original results. Retain the Sun notice
below when redistributing this implementation.

```text
Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.

Developed at SunPro, a Sun Microsystems, Inc. business.
Permission to use, copy, modify, and distribute this
software is freely granted, provided that this notice
is preserved.
```

The audio libraries' versions, commits, licences and vendored file hashes are in
[`vendor/audio-dependencies.json`](vendor/audio-dependencies.json), checked by
`tools/audio/check_audio_dependencies.py`. Audio data must be CC0 or US National
Park Service work; SADIE II (Apache-2.0) is the only exception.

## Fetched at configure time

| Project | Use | License |
| --- | --- | --- |
| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry | MIT |
| [GLM](https://github.com/g-truc/glm) | Vector and matrix math | MIT |
| [GLFW](https://github.com/glfw/glfw) | Window creation and input | Zlib |
| [glad](https://github.com/Dav1dde/glad) | OpenGL loader (generated) | MIT |
| [nlohmann/json](https://github.com/nlohmann/json) | JSON parsing and serialization | MIT |
| [Jolt Physics](https://github.com/jrouwe/JoltPhysics) | Rigid-body physics and collision | MIT |
| [FreeType](https://github.com/freetype/freetype) | Font rasterization for RmlUi | FreeType License or GPL-2.0-or-later |
| [RmlUi](https://github.com/mikke89/RmlUi) | Runtime user interface | MIT |
| [Basis Universal v1_60](https://github.com/BinomialLLC/basis_universal/tree/v1_60) | Kit KTX2 encoder and transcoder | Apache-2.0. See `vendor/basisu/LICENSE` and bundled component notices in `vendor/basisu/LICENSES/` and the sources. |
| [Zstandard](https://github.com/facebook/zstd) | UASTC supercompression in Basis Universal | BSD-3-Clause, reproduced in `vendor/basisu/LICENSES/Zstandard.txt` |
| [SOIL2](https://github.com/SpartanJ/SOIL2) | Image loading and OpenGL textures | Public domain |
| [miniaudio](https://github.com/mackron/miniaudio) | Audio playback and mixing | MIT or public domain |
| [meshoptimizer](https://github.com/zeux/meshoptimizer) | Mesh optimization | MIT |
| [GameNetworkingSockets](https://github.com/ValveSoftware/GameNetworkingSockets) | UDP networking transport (optional, `LUMINUMBRA_ENABLE_GNS`) | BSD-3-Clause |
| [Luau](https://github.com/luau-lang/luau) | Runtime scripting interpreter and compiler | MIT |
| [spdlog](https://github.com/gabime/spdlog) | Logging | MIT |
| [Dear ImGui](https://github.com/ocornut/imgui) | Immediate-mode debug UI | MIT |
| [stb](https://github.com/nothings/stb) | Image loading and utility headers | MIT or public domain |
| [GoogleTest](https://github.com/google/googletest) | Unit and integration test framework | BSD-3-Clause |
| [LZ4](https://github.com/lz4/lz4) | Fast compression | BSD-2-Clause |
| [Tracy](https://github.com/wolfpld/tracy) | On-demand profiling (optional, `LUMINUMBRA_ENABLE_TRACY`) | BSD-3-Clause |
| [WinPixEventRuntime](https://www.nuget.org/packages/WinPixEventRuntime/1.0.240308001) | PIX timing-capture markers (optional, `LUMINUMBRA_ENABLE_PIX_MARKERS`, Windows only) | MIT |
| [DiligentCore](https://github.com/DiligentGraphics/DiligentCore) | Optional RHI device bring-up pilot (`LUMINUMBRA_ENABLE_DILIGENT`, test-only) | Apache-2.0 |

The [Basis Universal manifest](vendor/basisu/basisu-v1_60-source.json) records
the Git pin and file hashes. The [local patch](cmake/patches/basisu-v1_60.patch)
forwards BC5 channel selectors and uses `uint64_t` for two LP64 debug assertions.

The stb resize header receives a local coefficient-copy correction in a private
generated build header. `cmake/stb_resize.cmake` checks the pinned upstream header
and replaces two unaligned integer-copy macros with overlap-safe byte copies.
It also applies the SIMD lookup-table offset to each index instead of forming a
pointer before the table.
The fetched source, filtering arithmetic and SIMD paths are retained.

### Tracy v0.13.1

The optional profile variant uses the official upstream tag `v0.13.1`, pinned to
commit `05cceee0df3b8d7c6fa87e9638af311dbabc63cb` in `cmake/tracy.cmake`. Its
upstream `LICENSE` is reproduced verbatim below; retain this notice when
redistributing Tracy-enabled binaries.

```text
Tracy Profiler (https://github.com/wolfpld/tracy) is licensed under the
3-clause BSD license.

Copyright (c) 2017-2025, Bartosz Taudul <wolf@nereid.pl>
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the <organization> nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL <COPYRIGHT HOLDER> BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Optional PIX event runtime

WinPixEventRuntime 1.0.240308001 marks frame phases in PIX timing captures.
Microsoft publishes the package under the MIT license, copyright Microsoft
Corporation. It is used only when `LUMINUMBRA_ENABLE_PIX_MARKERS=ON`, and this
repository neither includes nor downloads it. Marker builds are for local
profiling. Anyone who passes one on must include the package's `license.txt`
with the DLL.

## External Windows gamepad dependency

[Microsoft.GameInput 4.1.327](https://www.nuget.org/packages/Microsoft.GameInput/4.1.327)
provides the optional GameInput v4 header and static loader. Both use the MIT
license. Keep the following notice with GameInput-enabled binaries.

```text
Copyright (c) Microsoft Corporation.

This file is licensed under the MIT License.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

The [Microsoft GameInput Redistributable terms](https://www.nuget.org/packages/Microsoft.GameInput/4.1.327/License)
apply separately to the runtime. Luminumbra neither vendors the package nor
bundles the installer, runtime DLL or proxy. See `docs/dependency-source.md`
for the deployment conditions and installation instructions.

## Host shader tools (build-only)

The optional `luminumbra_shader_tools` build target (`LUMINUMBRA_SHADER_TOOLS=ON`) builds shader
validation and reflection tools for development hosts. Their sources are the four archives pinned
by commit and SHA-256 in `vendor/shader-tools.lock.json`; `tools/ci/stage_shader_tools.py` verifies
them from an explicit local directory and never fetches. The tools run on the build host only. They
are not linked into the client or the server, and neither the tools nor their sources are installed
or packaged in engine exports.

| Project | Pinned version | Use | License |
| --- | --- | --- | --- |
| [glslang](https://github.com/KhronosGroup/glslang) | 15.1.0 | GLSL front end and `glslangValidator` | BSD-3-Clause, with BSD-2-Clause, MIT and Apache-2.0 parts (`LICENSE.txt`) |
| [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) | commit pinned in the lock | SPIR-V validator (`spirv-val`) and optimizer | Apache-2.0 |
| [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) | commit pinned in the lock | SPIR-V machine-readable headers for the tools above | MIT-style Khronos license |
| [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) | vulkan-sdk-1.4.304.0 | SPIR-V reflection and cross-compilation CLI | Apache-2.0 (with MIT and CC-BY-4.0 parts under `LICENSES/`) |

The staging step copies each project's retained license files (`LICENSE.txt` for glslang, `LICENSE`
for the others, and the `LICENSES/` directory for SPIRV-Cross) into
`<build>/shader-tools/licenses/<project>/`. Retain those files with any redistribution of a built
tool. The glslang license file also reproduces GPL-3.0 with the special bison exception, for
bison-generated files that upstream no longer ships; the pinned build does not use them.

---

## Redistributed assets

| Asset | Repository path | License |
| --- | --- | --- |
| [Ground 048](https://ambientcg.com/view?id=Ground048) | `data/textures/terrain/soil/` | CC0 1.0 |
| [Grass 003](https://ambientcg.com/view?id=Grass003) | `data/textures/terrain/grass/` | CC0 1.0 |
| [Rock 028](https://ambientcg.com/view?id=Rock028) | `data/textures/terrain/rock/` | CC0 1.0 |
| [Ground 087](https://ambientcg.com/view?id=Ground087) | `data/textures/terrain/sand/` | CC0 1.0 |
| [Gravel 040](https://ambientcg.com/view?id=Gravel040) | `data/textures/terrain/deepslate/` | CC0 1.0 |
| [Lora](https://github.com/cyrealtype/Lora-Cyrillic) | `data/fonts/Lora/` | SIL Open Font License 1.1 |

Processed `.ltex` files in those terrain directories are derived from the named
CC0 sources. The Lora license text is retained at `data/fonts/Lora/OFL.txt`.
Other published runtime data, models, textures, worlds, fixtures, and documentation
images are first-party files covered by this repository's MIT license, except for
the public-domain DEM fixture provenance documented alongside those fixtures.

---

## Notes

**MinGW static-preview SDK runtimes.** The UCRT64 SDK installation also copies
`libstdc++-6.dll` and `libgcc_s_seh-1.dll` from its configured GCC toolchain, with
the GCC Runtime Library Exception and accompanying license texts. It copies
`libwinpthread-1.dll` with its upstream notice. These toolchain notices are
installed under `share/luminumbra-static/licenses/`; the DLLs retain their own
licenses and are not covered by this repository's MIT license.

**Fetched dependencies are not redistributed by this repository.** CMake downloads
them into the build tree at configure time; their source is not committed here and
is not covered by this repository's license.

**The Steamworks SDK is not included.** It is Valve proprietary and may not be
redistributed. Any local `vendor/steamworks` directory is untracked by design and
must never be committed. Building the Steam integration requires obtaining the SDK
directly from Valve under their own agreement.

Full license texts ship with each dependency in its own source tree. Where a
project's license requires that its copyright notice accompany redistribution,
that notice is preserved in the dependency's source tree. Tracy's notice is also
reproduced above.
