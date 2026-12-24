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

These three runs use the client itself. Build it, then set the common arguments. Each
run makes a new world in its own save folder and writes one image. The game files come
from the checkout, so start the client there.

```sh
cmake --build --preset release --target luminumbra_client_app -j 4
CLIENT=$(find build/release -name luminumbra_client_app.exe)
run() { # run NAME BACKEND EXTRA...
  name=$1; backend=$2; shift 2
  mkdir -p "evidence/$name/save"
  LUMIN_RHI=$backend LUMIN_GL_DEBUG=1 "$CLIENT" --runtime-root "$PWD" \
    --save-root "$PWD/evidence/$name/save" --runtime-artifact-dir "$PWD/evidence/$name" \
    --auto-create-world --auto-enter-world --world-preset default --no-audio \
    --no-menu-backdrop --window-mode windowed --resolution 1280x720 \
    --timelapse-frames 1 --timelapse-settle 60 --timelapse-ticks 1 \
    --timelapse-dir "$PWD/evidence/$name/frames" "$@" > "evidence/$name/log.txt" 2>&1
  echo "$name exit=$?"
}
```

`LUMIN_GL_DEBUG=1` turns on the Vulkan validation layer. Move `settings.json` out of
`%APPDATA%\Luminumbra` first if it exists, because saved settings change the picture.

**Distant land (Ladder).** The shipped configuration asks for it. The software driver
cannot finish loading it in time, so only a real card shows this frame.

```sh
run ladder-vulkan vulkan --hidden-window
run ladder-opengl gl --hidden-window
```

**Daylight.** Time 0 is noon. The zero step holds it there.

```sh
run day-vulkan vulkan --hidden-window --timelapse-tod 0 --timelapse-daystep 0
run day-opengl gl --hidden-window --timelapse-tod 0 --timelapse-daystep 0
```

Check these four runs:

- Each exits with 0 and leaves one image in `frames`.
- The log of a Vulkan run says `Graphics backend requested=vulkan effective=vulkan` and
  has no validation message.
- The log says `Far world: requested=ladder effective=ladder`.
- The Vulkan image matches the OpenGL image of the same name.

**Ground detail.** `StaysAsSharpWithExplicitGradients` in `rhi_vulkan_pass_test` checks
grazing angles only on a graphics card. Mesa's software Vulkan driver ignores anisotropic filtering when a shader
gives its own gradients, as the ground shader does, so the ground and grass there are
slightly softer than with OpenGL. The images from a graphics card must not differ this way.

**Lost device.** This run opens a visible window, because a hidden client does not start
itself again. After 2000 frames the client treats its Vulkan device as lost.

```sh
LUMIN_RHI_LOSE_AFTER=2000 LUMIN_RHI=vulkan "$CLIENT" --runtime-root "$PWD" \
  --save-root "$PWD/evidence/lost-save" --runtime-artifact-dir "$PWD/evidence/lost" \
  --auto-create-world --auto-enter-world --world-preset default --no-audio \
  --window-mode windowed --resolution 1280x720 2>&1 | tee evidence/lost.txt
```

The log has to say `The Vulkan device is lost: LUMIN_RHI_LOSE_AFTER asked for it` and
then `Starting again with OpenGL`. A second window opens and its log says
`effective=gl`. Close that window by hand. The arguments are passed on, so the second
client makes another world. The first one has to be in `evidence/lost-save`.
