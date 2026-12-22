# Lighting settings and mod submissions {#lighting-settings}

## Choose a lighting plan

The client API in `rendering/LightingSettings.h` resolves a plan from a device
snapshot. The plan keeps primary visibility and physically based material
shading on the raster path. Hybrid effects replace individual contributions.
Keep the [raster fallbacks](@ref lighting-adr) available when a ray misses.

| Preset | Requested lighting | Fallback |
| --- | --- | --- |
| Low | Cascaded sun shadows and screen-space ambient occlusion | Raster baseline |
| High | Low plus local shadows, screen-space reflections and volumetric lighting | Low below 6144 MiB of VRAM. Volumetrics require compute. |
| Ultra-RT | High plus traced shadows, reflections and global illumination with ray reconstruction | High or Low when rays are unavailable |

`LightingTierPreset::UltraRt` requires at least 8192 MiB of VRAM, acceleration
structures and either ray queries or ray pipelines. Software renderers,
blocked drivers and `force_rt_off` rule out RT. Advertise `nrd` or `dlss_rr`
only when the implementation and signal inputs are ready. Denoising requires
compute. The default Ultra-RT request uses DLSS Ray Reconstruction on
supported NVIDIA hardware and falls back to NRD. An explicit NRD selection
requires NRD. Disabling denoising, losing both paths or disabling all traced
effects leaves a raster plan.

Pass the preset and persistent caller preferences in `LightingSettings`.
The last argument applies only to this resolution. An explicit scene value
wins over a caller override, which wins over the preset. A scene can turn
off individual features. Enabling a feature above the chosen tier returns
a refusal. Use a new preset to raise the tier.

```cpp
using namespace Luminumbra::Rendering;
const LightingSettings settings{.preset = LightingTierPreset::UltraRt};
const auto plan = ResolveLightingSettings(
    caps, settings, {.rt_reflections = false, .exposure_bias = -0.5f, .shadow_fill = 0.15f});
```

Read each setting's `effective` value when configuring a pass. The
`requested` field preserves the input, including invalid values.
`applied` means the plan accepted the exact request, including an explicit
off. Success has `LightingRefusalCode::None` and an empty `refusal_reason`.
On fallback, `applied` is false. Use `LightingRefusalCodeName(refusal_code)`
for diagnostics and `refusal_reason` for a human explanation. For example,
a device with only NRD can keep all three ray effects while reporting
`DlssRr` requested, `Nrd` effective and `missing_dlss_rr` for the denoiser.

The resolver makes no GPU calls. Its results describe the selected plan.
Frame capture remains the evidence for what reached the display. These
presentation values stay outside simulation identity and saved world state.
The API leaves the existing graphics settings file unchanged.

## Direct the look

All tiers share the same defaults. Finite values outside the supported
range clamp to the nearest boundary. Non-finite values revert to the default
for that setting, including the full tint if a channel is invalid. Both
cases report a refusal. Apply exposure and contrast once at the display
boundary.

| Control | Default | Range |
| --- | --- | --- |
| Exposure bias in stops | 0 | -8 to 8 |
| Contrast multiplier | 1 | 0 to 2 |
| Shadow tint in linear RGB | White | 0 to 1 per channel |
| Shadow fill | 0 | 0 to 1 |
| Atmospheric scatter scale | 1 | 0 to 4 |
| Bloom intensity | 0.1 | 0 to 4 |

## Submit a light or effect

C++20 hosts link `Luminumbra::ModuleContracts` and include
`<luminumbra/rendering/LightAndEffectSubmissionQueue.h>`. Use one queue
on the presentation thread. Give each mod or script adapter only the
callback bound to its host-assigned identity. Keep the queue at a stable
address while callbacks are live. The callback is a host integration point.
The [Lua host](scripting.md) has no built-in visual binding.

```cpp
using namespace Luminumbra::Rendering;
LightAndEffectLimits host;
host.per_mod.count = 8;
LightAndEffectSubmissionQueue queue(LightingSubmissionLimits(plan, host));
const auto submit = queue.for_mod(17);
const auto reason = submit({.kind = LightAndEffectKind::Point,
                            .source_id = 42,
                            .position = {2.0f, 3.0f, 4.0f},
                            .color = {1.0f, 0.6f, 0.25f},
                            .radius_m = 6.0f});
```

The client helper `LightingSubmissionLimits` preserves host limits, disables
fog when volumetrics are off and sets the frame shadow budget to zero when
local shadows are off. Standalone SDK hosts can supply `host` directly to
the queue. Disable unavailable kinds with `disabled` and reserve downstream
memory per kind with `extra_bytes`. Both arrays use the numeric
`LightAndEffectKind` as the index.

Each request carries a stable source ID and an optional host asset ID.
Point, spot and disc area lights can cast shadows. Spot and area directions
must be nonzero. Spot half-angles must be positive and at most 90 degrees.
The disc radius must be positive and fit within the influence radius.
Volumetric fog, decals, particles and screen effects cannot cast shadows.
Every kind needs a positive influence radius in metres, including a budget
charge for screen effects. Supply finite values, nonnegative intensity and
nonnegative linear RGB channels.

| Inclusive default total | Frame | Each mod per frame |
| --- | --- | --- |
| Requests | 256 | 32 |
| Sum of influence radii in metres | 2048 | 256 |
| Shadow casters | 8 | 2 |
| Charged bytes | 65536 | 8192 |

The queue has fixed storage for 512 records. Each admission costs
`sizeof(AcceptedLightAndEffect)` plus the host reservation. The byte limits
account for admitted work. The queue itself allocates no dynamic storage.

`RejectionReason::None` means accepted. The first failure wins in this
order — kind and host permission, input validation, frame limits, then
mod limits. Each budget checks count, radius, shadow casters and bytes in
that order. Refusals increment `rejected()` and `rejections(reason)` without
spending quota or replacing accepted records. Read `accepted()` in submission
order and collect diagnostics before calling `reset_frame()`. Reset clears
usage and counters and invalidates the frame's record views. Admission
reserves work for the renderer and has no gameplay or replay side effects.
