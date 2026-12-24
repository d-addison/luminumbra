# Vulkan hardware run {#vulkan-hardware-run}

`rhi/diligent/VendorRuns.inc` lists each GPU vendor and the evidence of its recorded
run. The capability report calls every vendor without evidence `untested`. That is
the state of AMD and Intel, and it stays that way until someone runs these steps on
such a card. A software driver never counts.

These steps are for Windows with an NVIDIA card, in the MSYS2 UCRT64 shell. Install
the Vulkan SDK first and set `VULKAN_SDK`, because it supplies the validation layer.
The tests open only a hidden window. Run the test programs directly and do not start
the client.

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
in the vendor's row of `VendorRuns.inc`. This records the passes that the tests cover,
not a composed frame.
