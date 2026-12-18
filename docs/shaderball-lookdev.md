# Shader-ball look-dev suite {#shaderball-lookdev}

The shader-ball suite shows every finish class under five pinned lighting rigs and
fails when a finish leaves its class bands. It has three parts that share one table of
class parameters, so a look that passes in Blender is the look the engine renders.

| Part | Where | Role |
| --- | --- | --- |
| Class table | `tools/blender/kit_finish.json` | Limits per class, owned by the finish validator. |
| Preset library | `tools/blender/kit_finish_presets.py` and the generated `tools/blender/kit_finish_presets.json` | One reference sample and one Blender node group per class. |
| Capture and band check | `test/rendering/shaderball_render_test.cpp`, `tools/shaderball/band_check.py`, `tools/shaderball/rigs.json` | Software GL capture, then the pass or fail decision. |

The sample for a class is a ball with factor values and a cloth plane. The cloth is a
2x2-texel weave whose two cells use the low and high ends of the class roughness,
metallic and base colour ranges, so one image exercises the whole band. The capture
renders through the production static geometry pass and deferred `LightingPass`
(see [the static preview](@ref static-preview)).

## Look-dev workflow {#shaderball-lookdev-workflow}

1. In Blender, run `kit_finish_presets.install(bpy)` once. It creates one node group
   `LUM_Finish_<class>` and one material `LUM_<class>` per class. Each material
   carries the `luminumbra_material_class` property that the GLB export writes into
   `materials[i].extras`. Start from the material of the class you need and change
   only the base colour.
2. Judge the result on the ball and cloth rather than on the model alone. The
   preset values are the in-band reference, so a big departure from them is the first
   suspect when the validator refuses the part.
3. Run the finish validator on the exported GLB. It refuses a part whose finish leaves
   the class bands.
4. To see a finish in the engine, run the capture. It writes one lit frame per rig
   and sample, the material planes, a `manifest.json`, and the heatmaps.

Run the capture and the check with the software GL runner:

```sh
python3 -B tools/static_preview/run_software_gl.py --profile shaderball \
    --binary <build>/shaderball_render_test --output <new empty directory>
```

CTest registers the same command as `ShaderBallSoftwareGL`. The band check alone
runs on any capture directory with
`python3 -B tools/shaderball/band_check.py <capture> --overlays <directory>`. It
exits 0 when green, 1 when a band or the capture itself is wrong, and 2 when the
capture cannot be read.

## Pinned rigs {#shaderball-lookdev-rigs}

`tools/shaderball/rigs.json` pins the five rigs. Every rig is a value of
`StaticLightRig`, so a capture never depends on time of day or weather state.

| Rig | Purpose |
| --- | --- |
| `noon` | High sun, neutral colour. The reference for albedo and roughness. |
| `overcast` | No direct sun and a bright sky. Shows ambient response and flat shading. |
| `golden_hour` | Low warm sun. Shows colour shifts and grazing specular. |
| `night_emissive` | Moon only, with the exposure raised. The emissive marker must glow. |
| `rain` | Pending. It needs the runtime wetness input, which does not exist yet. |

A rig that waits on an engine input is declared pending with the input it needs. The
capture lists it in the manifest and the band check requires that exact declaration,
so a rig cannot go missing without a red result.

## What the band check decides {#shaderball-lookdev-bands}

The check reads the per-pixel values the geometry pass wrote (base colour,
roughness, metallic and emissive), not the lit frames. It then applies the same
statistics the finish validator applies to textures: the roughness median and fifth
percentile, the metallic ninety-ninth percentile, and the luminance range, gated by
the metallic threshold where the class says so.

It fails when:

- a captured finish falls outside its class bands;
- the manifest material differs from the Blender preset, or the captured planes
  differ from the preset recipe, which catches an engine and Blender mismatch;
- a class in the table has no capture, or a rig is missing or wrongly pending;
- two renders of the same inputs differ;
- the deliberate out-of-band fixture is not flagged on every axis, which means the
  detector went blind;
- the emissive marker is not visible under the night rig.

The overlays are PNG files per sample: albedo, roughness and luminance heatmaps
with out-of-band pixels tinted red above the band and blue below it, and a per-rig
exposure image with crushed pixels in blue and blown pixels in red.

## Adding a finish class {#shaderball-lookdev-new-class}

Add the class and its limits to `tools/blender/kit_finish.json`, then add a recipe
for it to `RECIPES` in `tools/blender/kit_finish_presets.py` and regenerate with
`python3 -B tools/blender/kit_finish_presets.py --write`. A class without a recipe
makes the generator fail, and a class without a capture makes the band check fail, so
neither half can be forgotten. Mark a class `capture: pending` with a reason only when
the engine cannot render it yet. Glass is pending today because the static profile
refuses blended surfaces.

Limit keys that the band check does not know are listed as unchecked in the report
instead of being ignored, so a new kind of limit shows up immediately.

## Showing new finishes as they land {#shaderball-lookdev-hooks}

- Library materials: add samples to the manifest with `kind: "class"` and a
  `finish_class`. The band check evaluates any sample against its class limits.
- Wetness and rain: when the engine gains a wetness input, add it to
  `StaticLightRig`, give the `rain` rig its value and remove its `pending` block.
  The check then requires the captures.
- Extra rigs or edge wear and decal samples follow the same two steps: one entry
  in `rigs.json`, one recipe or sample.
