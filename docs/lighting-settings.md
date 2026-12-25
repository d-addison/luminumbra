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

## What the client draws

`RenderPipeline` applies these requests each frame. Defaults leave the picture
unchanged. Set the host layer with `set_lighting_settings`, the current scene
with `set_scene_lighting` and the authored look with `set_look`. Call
`resolve_lighting()` to read what the passes draw. It starts from the plan and
corrects every value the renderer cannot honour:

- Opaque screen-space reflections and all ray effects report
  `renderer_feature_missing`, so the effective tier is Low.
- Local shadows are drawn on High and above for one campfire near the camera, also while
  the effective tier is Low for want of reflections. See
  [Campfire shadows](campfire-shadow-design.md).
- Cascaded shadows and ambient occlusion are drawn on every tier unless a
  request turns them off. Then every surface within the cascades is fully lit,
  and the occlusion image is white. The long-range terrain shadow and cave
  darkening are separate and stay.
- The user's graphics settings have the last word on bloom and volumetrics. A
  request can hold them back. Asking for one the user switched off reports
  `disabled_by_graphics_settings`.
- Bloom without a request keeps the shipped strength of 0.08.

| Control | Where it acts |
| --- | --- |
| Exposure bias | The display transform, once, for the whole picture and sky |
| Contrast, shadow tint | The display grade on everything except the bare sky |
| Shadow fill, ambient tint and intensity | Ambient light on opaque surfaces. A fill of 1 doubles it. |
| Scatter scale | Light scattered into distance haze, not the volumetric shafts |
| Tone curve | Midtones after the filmic curve. Above 1 deepens them. |
| Colour ramp | Multipliers from dark to bright after the tone curve |
| Banding | Eight soft light bands. The darkest stays smooth. |
| Quantization | Flattens colour to 16 display steps per channel |

The look is the base layer. Exposure stops add to it. Contrast, shadow tint and
fill multiply it. The static studio stays neutral whatever is set.

Try a look in the client with `--look-model FILE`, a document in the
schema `docs/schemas/look-model.v1.schema.json`. `--look-biome NAME` and
`--look-scene NAME` hold one layer for the whole run. Without them the look
follows the player. It mixes both biomes near a border, then eases to the new
look with a 1.5 second time constant. The scene layer is `underwater` or
`underground` when the camera is there. A move of more than 64 metres in one
frame, or entering a world, changes the look at once. A scenario capture that
places its own camera does not follow, so name its layers.

The graphics settings screen saves the lighting preset (`graphics.features.lighting`)
and one of the three built-in looks (`graphics.features.look`: `natural`, `film`
or `painterly`). Both apply without a restart. When a preset falls back, its row
says which preset is drawn and why. `--lighting-preset` and `--look-model` win
over the saved choice and lock the row. `--lighting-preset` accepts `low`,
`high` or `ultra-rt`. Startup logs each refused setting. Capture manifests
record `lighting_values`, `look_values` and `lighting_refused`.

`RenderPipeline::light_submissions()` returns the queue the client draws from.
Submit before the frame is prepared. That frame draws the accepted point lights
and clears the queue, so submit again each frame. Other kinds report
`Disallowed` and shadow casters report `FrameShadows`. Submitted lights share
the frame's fixed light slots with the world, nearest first.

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
`host_shadow_casters` gives the host's own lights, with mod ID 0, a separate
allowance of shadow casters. At its default of zero they count like any mod's.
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
