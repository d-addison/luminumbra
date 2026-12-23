# Scene radiance and the G-buffer v2 contract {#hdr-post}

## Display boundary {#hdr-display}

Lighting, foliage, sky, analytic haze and froxels must supply scene-linear RGB.
Both the lighting target and its opaque snapshot already use RGBA16F. Water and
glass can therefore filter and attenuate the snapshot directly. Keep the TAAU
history and geometric-mean luminance meter in these same units. Accumulate
particles and lightning before presentation. Diagnostics sample the original
linear contributions, and debug views still replace the presented frame.

Use the existing final stage for a mandatory post draw, including offscreen
output. Apply additive bloom, the selected manual or automatic exposure, the
existing fitted ACES curve, luminance contrast, saturation, split tone, warmth,
gamma and optional display LUT exactly once. Present the world as opaque. The studio also
needs a post draw because it reads lighting directly today. Use its neutral
grade and preserve its uncovered background and coverage mask. The dome keeps
its authored, luminance-preserving tint on the fitted curve. It then writes the
radiance that the neutral presentation maps back to that colour. Display white
encodes near 7.2 scene units, so the solar core feeds the bloom. The reduced
resolution dome keeps that display colour, so its bilinear upsample filters
stars as the full resolution dome shows them. The composite then writes the
radiance for the current exposure, which also keeps a reused dome correct.
Only uncovered dome texels at cleared reversed-Z depth skip the cinematic
grade and the display floor. Both dome paths write HDR alpha one. Water reduces
it by its coverage and surviving particles, including rain and additive sprites,
set it to zero. Atmospheric overlays preserve alpha. TAAU carries the nearest
current texel's alpha through the resolve. Post reads it at the depth texel so
upscaling cannot spread the mark. Uncovered sky gets exposure, the fitted curve,
gamma and the LUT, so the stars and moon keep their authored look. Sky light does
not consume surface exposure. The dome and the aerial in-scatter divide out the
presented exposure, so night stars keep their level and distant terrain still
fades into the horizon. The display transform belongs outside the history
feedback loop.

Use a bounded dual-Kawase pyramid of separate half-float targets. Extract bright
samples before averaging, with a threshold of one scene unit and a continuous
quadratic knee above it. Downsample to half size successively, stopping at one
texel. On the way back, combine the wider blur with each finer level without
sampling the draw attachment. Off skips the pyramid and releases its storage.
The immutable graphics preset tables require a new presentation revision.
Revision 5 selects off on Low, three levels on Medium and five on High and
Ultra. Saved revisions 1 through 4 keep bloom off unless explicitly overridden.
The numeric override `bloom_quality` accepts 0, 1 and 2 respectively.

## Specular stability {#hdr-specular}

Filter glossy mapped normals at G-buffer write time. Widen the squared GGX
slope with bounded local normal variance. The derivative footprint of the
normal is weighted by 0.3, and the Toksvig estimate 2(1 - L)/L uses the length
L of the mip-filtered tangent normal. Shortening within 8-bit quantization adds
nothing. The total is capped at 0.2, following Filament's defaults. Preserve
flat maps and unmapped surfaces. Apply view- and roughness-dependent occlusion to indirect
specular only. Diffuse retains its original AO, and direct lights, emission and
sky visibility retain their separate controls. The diagnostic specular sum must
use the same attenuated reflection as the beauty image.

## G-buffer migration {#hdr-gbuffer}

The current GL layout in `src/luminumbra_client/rendering/rhi/gl/GBufferDraw.cpp`
has the following consumers. All color data is linear.

| Location | Storage | Contents |
| --- | --- | --- |
| 0 | RGB16F or authored RGB32F | View position |
| 1 | RGBA8 | Octahedral normal, marker emission, physical material ID |
| 2 | RGBA8 | Albedo and perceptual roughness |
| 3 | RG16F | Metallic and AO including the signed far-surface tag |
| 4 | RG16F | Screen motion |
| 5 | Optional RGBA16F | Independent RGB emission and authored flag |
| 6 | Capture only | Diagnostic IDs |
| Depth | D32F | Reversed Z |

The static draw multiplies the emissive factor by strength, glow intensity and
pulse. The emission mask scales this RGB value. World geometry writes zero to
alpha. Ordinary static surfaces add one to the field response, giving an alpha
tag in [1, 2]. Packed kit finishes replace that tag with a code starting at 256
and keep the RGB emission.

Bloom uses the peak channel of the lit scene before exposure. With a full mask,
unit red emission and no other lighting or field gain, intensities of 0.5 and 1
extract zero. At 1.25, 1.5 and 2 the quadratic knee extracts 0.03125, 0.125 and
0.5 respectively. With bloom enabled, post adds 0.08 times the filtered result
before exposure and tone mapping. A small contribution can still fall below
the display floor.

Reserve a four-bit shading model separate from the physical material ID and
one 32-bit payload of four normalized bytes in RGBA order. Round to nearest
on packing. Payload interpretation is exclusive per surface. Zero model with
zero payload keeps the existing BRDF. Unknown IDs fall back to that model.
An authored flag of zero means legacy. During migration, encode an authored
model as the exact half-float integer `1 + ID` in location 5 alpha, retaining
one for today's materials. Keep the optional payload at location 7 in an
opt-in shader variant until the writers, clear, target registry and sampler
bindings can change together. The default path allocates no extra attachment.
Never encode arbitrary payload bits by reinterpreting a half float.

| ID | Model | RGBA payload, unused bytes zero |
| --- | --- | --- |
| 0 | Standard, polished metal or glossy dielectric | Dielectric specular override (zero uses default), 0, 0, 0 |
| 1 | Clearcoat or eye | Coat amount, coat roughness, specular override, 0 |
| 2 | Sheen | Sheen tint RGB, sheen roughness |
| 3 | Pearlescent | Film amount, normalized thickness, normalized IOR, specular override |
| 4 | Brushed metal | Strength, tangent angle in turns, specular override, 0 |
| 5 | Thin transmission | Transmission tint RGB, amount |
| 6 | Subsurface | Profile index, normalized thickness, wrap, amount |
| 7–15 | Reserved | Zero |

Coordinate physical ranges and tangent conventions with finish producers
before enabling these interpretations. Emission remains independent of every
model. Combining two exclusive lobes requires an explicit new model or a
separate forward path. No import, saved-world or material schema changes are
part of this transition.

Retain position for now. Legacy reads it directly and the far-world ladder
uses it within 2000 m. Authored views use float positions beyond half range.
Migrate lighting, AO, water, haze, debug inspection and readback together to
texel-centred inverse projection with the actual jitter, reversed zero-to-one
depth, orthographic support, biased depth and a defined empty-depth result.
Compare both paths at the near plane, the ladder crossover and distant studio
limits before reclaiming location 0 for the payload. A later repack can use
RGBA8 for metallic, AO, model and flags only after preserving signed ownership
and authored coverage. With four-byte normal, albedo, material, motion,
emission and payload targets plus D32F this is six color targets and 28 bytes
per pixel before diagnostics. An sRGB albedo conversion needs separate
framebuffer encoding and readback parity tests.
