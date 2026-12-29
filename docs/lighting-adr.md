# Lighting architecture decision record {#lighting-adr}

**Accepted on 14 December 2026 for v0.9.0.** This record sets the target for
lighting work. The shipping renderer still uses OpenGL. The
[rendering backend proposal](@ref rendering-backend-proposal) covers migration
and device qualification separately.

## One look across three tiers

Use stylised, painterly lighting with high contrast. A figure in a cave mouth
should read against the sky, and the path under its feet should remain visible.
Give artists control over the light-to-shadow transition, shadow tint, indirect
fill, rim strength and emissive intensity. Tune the look against the same day,
night and interior views on every tier. Keep the palette and silhouette cues
when reducing lighting cost. Choose the final values through visual review.

Apply these controls to scene-linear lighting. Keep exposure, tone mapping and
grading at the [display boundary](@ref hdr-display) so a change of tier cannot
apply the grade twice.

## Raster lighting

Use clustered forward-plus for local lights. A single list of 32 lights for
the whole view forces distant lights to compete with nearby ones. Instead,
divide the view into screen tiles and depth slices, then build a bounded list
of intersecting lights for each cluster. A surface evaluates only its cluster.
Keep directional sunlight and its cascaded shadow maps separate.

Clustering reduces shading work, but each shadow map still needs a caster
pass. On High, reserve a bounded atlas for a few shadowed local lights. Rank
lights by visible contribution, break ties by stable ID and favour existing
allocations to avoid flicker. Lights that miss an atlas slot still illuminate
the scene. Low keeps local lights unshadowed and spends its shadow budget on
the sun. Set list and atlas limits from measurements on the target hardware.

## Quality tier table

Low targets the GTX 1060 / RX 580 class at 1080p. The [roadmap](roadmap.md)
sets a 60 fps goal for the whole frame on that hardware. High is the full
raster experience. Ultra-RT is an optional hybrid ray tracing bonus tier.

Start at the requested tier and check every required capability against the
active rendering hardware interface (RHI), device, shaders and available
resource budgets. GPU names describe the performance floor. Use the capability
check for selection. Follow `fallback` on failure and report the requested
tier, effective tier and reason. At `unsupported`, report the missing baseline
capability and stop renderer startup. Each row lists its full requirements.

```json
{
  "tiers": [
    {
      "tier": "Low",
      "required_capabilities": ["raster", "compute", "storage_buffers", "depth_textures"],
      "enabled_effects": [
        "clustered_local_lights", "sun_shadows", "ambient_irradiance", "reflection_probes"
      ],
      "fallback": "unsupported"
    },
    {
      "tier": "High",
      "required_capabilities": [
        "raster", "compute", "storage_buffers", "depth_textures", "local_shadow_atlas_budget",
        "screen_space_reflection_budget"
      ],
      "enabled_effects": [
        "clustered_local_lights", "sun_shadows", "ambient_irradiance", "reflection_probes",
        "local_shadow_maps", "screen_space_reflections"
      ],
      "fallback": "Low"
    },
    {
      "tier": "Ultra-RT",
      "required_capabilities": [
        "raster", "compute", "storage_buffers", "depth_textures", "local_shadow_atlas_budget",
        "screen_space_reflection_budget", "acceleration_structures", "hardware_ray_tracing",
        "denoiser_inputs"
      ],
      "enabled_effects": [
        "clustered_local_lights", "sun_shadows", "ambient_irradiance", "reflection_probes",
        "local_shadow_maps", "screen_space_reflections", "rt_shadows", "rt_reflections", "rt_gi"
      ],
      "fallback": "High"
    }
  ],
  "denoiser_order": ["NRD", "DLSS Ray Reconstruction"]
}
```

## Hybrid effects and denoising

Keep primary visibility rasterised. Only Ultra-RT may build acceleration
structures or dispatch rays. Keep the High paths available so each traced
effect can replace its raster contribution independently, without adding
the same light twice. For disabled effects or missing scene coverage, use
the corresponding fallback.

| Traced contribution | Raster fallback |
| --- | --- |
| Shadows | Sun cascades and budgeted local shadow maps |
| Reflections | Screen-space reflections with probes for off-screen or missing hits |
| Global illumination (GI) | Sky irradiance and stable ambient fill in caves and interiors |

Integrate **NRD first** once traced shadows supply a noisy signal. Validate
depth, normals, motion vectors and [history resets](@ref motion-history) before
extending denoising to reflections and GI. Add
[DLSS Ray Reconstruction](@ref dlss-ray-reconstruction) later as an
optional alternative on supported NVIDIA devices. The table gives
integration order. Run one reconstruction path per signal. If Ray Reconstruction
is unavailable, use NRD. If neither can resolve a signal, use its raster fallback.

## Field effects and ownership

Following the [engine and game boundary](engine-game-boundary.md), the engine
provides a generic field-to-effect API. It samples read-only field snapshots
and accepts bounded light and particle requests with stable identities. Apply
per-source quotas and tier budgets in the renderer. Demonstrate the interface
with a non-aether sample that maps a heat field to warm light and sparks.

The game owns aether visuals, including channel meanings, colours, pulse curves
and material responses. It submits those effects through the same API. Dropping
a visual request must leave the field, gameplay and replay state unchanged.

## Non-goals

Path tracing stays research-only. No tier requires a vendor reconstruction SDK.
Gameplay cues must remain readable on Low without ray tracing.

The `LightingAdrContract` unittest in `test/rendering/test_lighting_adr.py` reads
the JSON block above as the source of truth for the tier table.
