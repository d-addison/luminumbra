# Vulkan hardware run {#vulkan-hardware-run}

`rhi/diligent/VendorRuns.inc` lists each GPU vendor and the evidence of its recorded
run. The capability report calls every vendor without evidence `untested`. That is
the state of AMD and Intel, and it stays that way until someone runs these steps on
such a card. A software driver never counts.

These steps are for Windows with an NVIDIA card, in the MSYS2 UCRT64 shell. Install
the Vulkan SDK first and set `VULKAN_SDK`, because it supplies the validation layer.
The tests open only a hidden window and do not need the client. The
[client runs](#client-runs) come after them.

```sh
cmake --preset release -DLUMINUMBRA_ENABLE_DILIGENT=ON
cmake --build --preset release --target rhi_vulkan_rewrite_test rhi_vulkan_pass_test -j 4
mkdir -p evidence
nvidia-smi --query-gpu=name,driver_version,memory.used --format=csv > evidence/gpu.csv
export LUMINUMBRA_VULKAN_VENDOR=0x10DE
export LUMINUMBRA_SHADER_CACHE=0   # the tests read program sources, which cached ones lack
find build/release -name 'rhi_vulkan_*_test.exe'
R=$(find build/release -name rhi_vulkan_rewrite_test.exe)
P=$(find build/release -name rhi_vulkan_pass_test.exe)
"$R" --gtest_output=xml:evidence/rules.xml
"$P" --gtest_output=xml:evidence/passes.xml
grep -E 'capability_report|gl_renderer|worst_level' evidence/passes.xml
```

`LUMINUMBRA_VULKAN_VENDOR` makes every rendering test fail unless the live Vulkan
adapter has that PCI vendor id and is not a software driver. Use `0x1002` for AMD and
`0x8086` for Intel. Without the variable the tests accept any adapter.

Expected results:

- Both programs exit with 0 and skip nothing.
- `capability_report` names the NVIDIA card with `vendor: NVIDIA (0x10DE)`,
  `kind: discrete` and `effective: vulkan`. It says `hardware status: untested`
  until the run is recorded.
- `gl_renderer` names the same card, so the two backends were compared on it.
- Every rendering test loads the validation layer and fails on any message from it. If
  the layer is missing, the tests fail and say so.
- The `worst_level` values are the largest differences from OpenGL in 8-bit steps. The
  tests hold the limits.

The images are 16 by 8 pixels. Most of the memory is what the two drivers reserve for
one OpenGL context and one Vulkan device. Expect a few hundred MB at most. That is an
estimate, so note the real figure from `nvidia-smi` during the run.

To record a passing run, put the date, card, driver version and place of the evidence
in the vendor's row of `VendorRuns.inc`. The tests cover single passes. The client runs
below cover the composed frame, so record both.

## Client runs {#client-runs}

One command runs the client itself through every scene with both backends. It compares
the images, checks the logs and writes one row of the hardware matrix. Start it from a
clean checkout of the commit that you built.

```sh
cmake --build --preset release --target luminumbra_client_app -j 4
CLIENT=$(find build/release -name luminumbra_client_app.exe)
python -B tools/qualify/native_backend.py --client "$CLIENT" --passes "$P" \
  --vendor 0x10DE --out ../backend-nvidia --visible-restart
```

`--out` must be a new folder outside the checkout. Each client has its own settings and
save folders in there, so your own settings and worlds are neither used nor changed. All
windows stay hidden except those of `--visible-restart`. Leave that option out if no
window may open. The row then lists the restart as not run.

| Part | What it shows |
| --- | --- |
| `first-light`, `noon`, `night`, `rain`, `snow` | The composed frame with distant land (Ladder) |
| `noon-hud` | The interface drawn over the world |
| `noon-low`, `noon-ultra` | The lowest and the highest quality |
| `noon-large` | 1920 by 1080 instead of 1280 by 720 |
| `noon-legacy` | The older distant land |
| `screens` | Menus, settings and the empty HUD |
| Lost device | A hidden client stops with an error |
| No driver | The client says why Vulkan failed and draws with OpenGL |
| `--visible-restart` | After a lost device a second client starts on OpenGL |
| `--passes` | Single passes, resizing and recovery |

`--scenes noon night` runs only those scenes, and the row lists the others.

The command exits with 0 only if all of this holds:

- Every Vulkan run was really on Vulkan, on a card of that vendor, with the validation
  layer loaded and without one message.
- Distant land ran in the mode that the scene asked for.
- Each scene gave its images in the right size, and none is blank.
- Vulkan and OpenGL agree within the limits, and so do two runs of OpenGL.
- No flipped or shifted copy of an image fits better than the image itself.

`row.json` has the adapter, driver, feature bits, memory, host, scenes, differences and
failures. `views` has both images of each scene and their difference, eight times
brighter. Look at them, because the limits are **proposed**. They come from software
drivers and need approval after the first run on a card.

On Windows, close the second window of `--visible-restart` by hand.

**Ground detail.** `StaysAsSharpWithExplicitGradients` in `rhi_vulkan_pass_test` checks
grazing angles only on a graphics card. Mesa's software Vulkan driver ignores anisotropic filtering when a shader
gives its own gradients, as the ground shader does, so the ground and grass there are
slightly softer than with OpenGL. The images from a graphics card must not differ this way.

**Other hosts.** A row counts for one adapter, driver and host. Windows, Linux and Proton
each need their own. Under Proton add `--host proton`. The row calls a run on a software
or translated driver by that name and fails it, because such a run says nothing about a
card. To rehearse the command without a card, use `--software`. It takes smaller images
and the older distant land, which a software driver can finish.
