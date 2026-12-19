# Runtime surface wetness and weathering {#surface-weather}

A kit supplies a clean surface. A dry ceramic tile, a leaf and a copper hinge
keep their authored colour, grain, cutouts and finish. Exposure to the weather
changes their appearance at draw time. Moisture used for foliage placement,
combustion, contact audio and hydrology stays independent.

## Water history {#surface-weather-history}

WeatherSystem keeps a presentation history at the weather anchor and on a
4 by 4 lattice of world-aligned regions around it. At 30 Hz, liquid precipitation
fills two bounded stores per sample. A surface film drains quickly. Pore water
escapes more slowly. Evaporation increases with normalized temperature,
wind speed and daylight through the cloud cover. Snow stays on the snow path.
Dry exposure builds dust and rain washes it away. Sustained damp builds a
slower age signal for moss and lichen. All four signals saturate in [0, 1].

The renderer interpolates the regional values in world XZ and fades to the
global history outside the window. Moving the window preserves overlapping
regions by world coordinate. New regions inherit the global history. The
simulation tick owns advancement, so extra draws cannot add water. Replicate
the existing weather and clock only. Replaying those inputs from the same
start reproduces the history. A fresh load starts a new cosmetic history,
so recently deposited water or weathering can differ until the stores fill
or dry out again. No new save fields, network messages, world hash inputs
or gameplay authority are needed.

## How a surface responds {#surface-weather-response}

The physical material supplies retention, darkening, roughness delta and
drying rate. A missing physical binding uses the finish default. Higher
retention weights pore water more heavily. A faster drying rate reduces the
residual response. A linear mask can scale retention locally, with white as
the identity. Use the spare alpha of an explicitly opted-in surface map.
Keep opacity, occlusion and metallic channels independent.

Use the world normal before detail mapping for slope. A horizontal top
catches full rain, a wall catches a fraction and an underside stays dry.
Compare surface height to the overhead column to attenuate shelter, then
use local occlusion for fine shade. This is an approximation of sky access.
Small overhangs and openings below the sampling resolution may be missed.

Apply the shared response once to linear material values after terrain
layer blending or texture sampling and before deferred lighting. Forward
ground-cover cards use the same function before shading. Preserve depth,
coverage, identity, ambient occlusion and emission. With all weather weights
zero, return before changing any channel.

- Limit rain darkening to 45 percent and the ordinary roughness drop to 0.30.
  Never make a smoother finish rougher through wetting.
- Only nearly level, saturated terrain collects pools. Use a low dielectric
  roughness for a water-like highlight. Keep waves and ripples for later.
- Blend warm dust up to 12 percent on dry, upward, exposed areas. Wash it
  out with rain. Blend green moss up to 18 percent in aged, shaded damp
  areas, including walls. Keep it off downward faces.

Check the response on fixed software GL tiles with the same camera,
geometry, illumination and dry materials. Read linear colour and roughness
directly, then replay dry reference scenes without replacing any images.

## Runtime bindings {#surface-weather-bindings}

The 16 history samples are spaced 48 metres apart. A separate 4 by 4 grid
with 3 metre spacing near the camera estimates the overhead column from
terrain and authored draw bounds. The column effect fades out at the edge.
Outside it, the material's ambient occlusion supplies the shade estimate.
Bounding boxes can overestimate shelter under open structures.

Stone and deepslate use `stone`, soil and sand use `soil`, and grass and
leaves use `fibre`. Terrain weights blend these responses. An instanced mesh
texture row can name a `physical_material` or a `finish`. Tree rows without
either use `wood_dry` for bark and `fibre` for cutout leaves. Set
`retention_mask` to true on a row to use the linear surface texture's alpha
as a multiplier. Black seals the surface and white preserves the material
response. Existing maps ignore alpha. The glTF opacity channel stays reserved
for coverage.

Authored static draws resolve a physical ID or finish name when available
in the draw's material ID. Opaque IDs fall back to painted metal above 0.5
metallic and matte dielectric otherwise. The separate transparent glass path
has no G-buffer surface. The [kit contract](@ref prop-kit-surface-weather)
lists the current finish defaults.

## Reproducing the captures {#surface-weather-captures}

With `LUMINUMBRA_SHADER_SCENES=ON`, build `shader_scene_render_test` and run
the `ShaderSceneSoftwareGl` CTest. The material case renders the same tile
at three points and writes linear RGB captures to the scene output directory.

| Capture | History |
| --- | --- |
| `surface-dry.pfm` | Initial clean tile |
| `surface-rain.pfm` | 360 ticks of full rain |
| `surface-drying.pfm` | 600 subsequent ticks of hot, sunny, windy weather |

The test reads roughness directly from the fourth component of the G-buffer.
It also checks sealed and porous tiles, overhead shelter, regional coverage,
dust, moss, masked retention, terrain slope and foliage cutouts. WeatherVisual
and WorldVisualSweep can still pin a uniform wetness when no tick history
is supplied. The game disables the old overlay's wetness term when the
geometry passes supply the response.
