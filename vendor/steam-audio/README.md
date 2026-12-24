# Steam Audio reverb subset

This is a modified source subset of [Steam Audio v4.8.1](https://github.com/ValveSoftware/steam-audio/tree/0da18255cca520771f363ee01f100572b39a308e/core/src/core)
under [Apache-2.0](LICENSE.md). Retain the license, source notices and modification
notices when redistributing this subset.

The two files combine the reverb path from `reverb_effect`, `delay`, `iir` and
`bands` in the upstream core. The code retains Valve's prime-power delay
selection, absorptive gain law, feedback matrix, biquads and allpass cascade.
The local changes are as follows.

- Use the scalar arithmetic path with standard containers and fixed blocks of
  128 samples. Omit the SDK context, dispatch, simulator, tone correction and
  separate tail API. Processing zeros advances the same effect.
- Make offsets deterministic without touching the process random generator.
  Use separate delay scales for the stereo channels. The ring length matches
  the delay used in the gain calculation, with a one-block minimum.
- Keep the allpass gains on reset and clear filter history. Use double filter
  state and flush tiny values in place of adding a continuous noise floor.
- Express band losses as midband gain and relative low and high shelves at
  800 Hz and 8 kHz. This avoids overlapping attenuation for a flat decay target.
  Interpolate new coefficients over the block and reuse unchanged ones.

Each channel allocates the sixteen delay rings and four allpass rings during
construction. The engine allocates the enclosing state and two pre-delay rings
before graph attachment. No ring resizing, background workers or SDK loading
are required during processing.

The device-free `diffuse_reverb_test` measures this specific subset. Results
do not qualify the full SDK or its other effects.
