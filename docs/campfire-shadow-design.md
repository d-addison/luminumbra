# Campfire shadows: design

Status: implemented for OpenGL and Vulkan. The look and the cost on a real card are not
proven yet.

The nearest eligible campfire casts shadows on OpenGL and Vulkan. Players, animals, held
items, trees, authored rocks and plants and terrain within the fire's light block it, and
the shadows move when they move. The player's own body casts too, for the sun and for the
fire, with the head that the first person view hides. It is always the first of the 32
moving casters. All other point lights stay unshadowed.

## Limits

- Only what stands within 40 m of the camera is prepared as a caster. A fire is eligible
  only if its whole reach lies inside that distance, so a full fire farther away than
  about 33 m casts no shadows.
- The fire shares the sun's list of moving casters. After the local body, the nearest
  players and animals fill the remaining slots in order of camera distance, then entity
  id. Distance includes the visual offset. Turning off tree casters also turns off
  shadows from props, players and animals.
- The filter is about two shadow texels wide. In an inside corner, such as the foot of a
  wall, it leaves a soft dim line up to 5 cm high at 6 m from the fire.

## What existed before

- A hearth submits a point light 0.7 m above its base. Its radius is at most 7 m
  (`FireLightRadius`). Only its brightness flickers; the light does not move.
- `LightAndEffectRequest::casts_shadow` is public and budgeted, but
  `AppendSubmittedLights` drops it.
- `ShadowAtlasSelector` ranks shadowed lights with hysteresis. Only its tests use it.
- `ShadowDraw` is fixed to the four sun cascades: layer count, image names and tint.
- Terrain submission, the body and the animals already accept any matrix. Props and
  held items choose their casters by cascade number.
- `ResolveRuntimeLighting` always refused `local_shadows`.

## Choosing the light

1. `HearthLooks::OfferLights` sets `casts_shadow`. Wildfire, cave and mod lights do not
   gain shadows in this work, even if a mod sets the flag.
2. `PointLight` gains a source id and a flag at the end of the struct, so existing
   initializers keep their meaning.
3. After `GatherFramePointLights`, a `ShadowAtlasSelector` limited to one light picks
   from the flagged lights that kept a slot. It ranks fires by distance so turning the
   camera or flickering flames cannot change the choice. Hysteresis keeps the current
   fire when distances are close. The lighting pass gets its index, or -1 for none.

With no lit fire in range the pass records no draws.

## The images

A depth array with six layers of 512 x 512, `Depth32F`, about 6 MB. It is allocated
when a fire is first chosen, not at startup. A layered 2D array is used and not a cube
map because both backends already draw to and sample one.

Each layer is a 90 degree view along one axis. Near is 0.25 m, so the fire's own flames
and nearest logs do not black out the ground. Far is the light's radius. The matrices
use the same clip convention as the sun cascades; `light_space()` converts for Vulkan.

## Drawing

A new `LocalShadowPass` runs after `ShadowPass`. It uses a new device call,
`draw_local_shadow`, with the image, six matrices and the same terrain and caster
callbacks. The sun's `ShadowDraw` is not changed. Each backend moves its clear, bind and
draw loop for one layer into a helper that both calls use.

| Caster | Change needed |
|---|---|
| Terrain | None; culled by the face's planes |
| Animals and other players | Use the visible model, morph weights and joint palette |
| Local body | Use the presented frame and include the head even in first person |
| Trees, props, hearth stones | Filter the prepared groups by sphere against radius and face |
| Held items | Draw by plane test, not by cascade number |

The renderer checks membership each frame because poses and transforms can change in
place. It reuses the order and unchanged palettes across frames. Each shadow view draws
the camera's target mesh once per surviving actor, even during a camera LOD crossfade.
Changes to the moving casters refresh the two near sun cascades. Each of the six fire
faces filters the same selection by sphere and frustum each frame as the light sways.

## Shading

In the point-light loop of `lighting_pass.frag`, for the chosen index only:

1. Lift the position along the normal by two shadow texels at that distance for each axis
   the normal leans on, so that no sample reaches the surface's own depth, plus a thousandth
   of the distance to the camera for the precision of the position.
2. Pick the face from the largest axis of the light-to-surface vector.
3. Project with that face's matrix and take four by four filtered samples. Clamp the
   samples to the face, so an edge does not read past it.
4. Multiply `radiance` by the result, before the diagnostic outputs read it.

New uniforms: the image, six matrices and the index, which is -1 by default. At -1 the
branch is skipped and the picture must be bit-identical to today's. The image takes
texture unit 14, to be checked against every variant of the program.

The shader change updates the four fingerprint tests and the Vulkan module file.

## Settings

`local_shadows` stops being refused when the pass is available, and
`RuntimeLighting` carries the value. The existing tier plan stays in charge: off on Low,
and refused with a reason where the card's memory is too small. The tier is still
refused above Low while opaque screen-space reflections are missing, so the effective
tier and `local_shadows` must be resolved separately.

## Slices

1. Light choice, settings and tests. No visible change.
2. Shared per-layer helper and `draw_local_shadow` on OpenGL and Vulkan, with pass tests.
3. Caster filtering and `LocalShadowPass`.
4. Shader lookup, fingerprints and parity scenes.

The setting stayed refused until the shader lookup was in place.

## Tests

- Six faces cover every direction once, and each matrix agrees with the shader's face.
- Two fires at similar range keep their choice; a fire that goes out is dropped.
- A post beside a fire darkens the ground behind it and nothing in front of it, in
  each of the six directions and across a face edge.
- Moving the post moves the shadow in the next frame.
- No chosen light: identical pixels and no draws.
- OpenGL and Vulkan match for that scene within the existing limit, with no
  validation messages.
- A hidden client capture beside a lit hearth at night on both backends.

The look and the cost still need a run on a real card. Timing belongs to v1.0.0.

## Not included

Water, glass and particles stay unshadowed by the fire. So do coloured glass tints,
spot lights and a second fire.

## Decisions

1. The light sways by at most 4 cm in slow waves, under 1.5 mm from one tick to the next.
   In the steady (reduced flicker) mode it does not move.
2. The existing tier plan decides the quality levels: High and above have the shadows, Low
   has none.
