# Optional DLSS Ray Reconstruction {#dlss-ray-reconstruction}

The [lighting architecture](@ref lighting-adr) selects one reconstruction path
per traced signal. The default build ships the GL-free adapter contract only.
It downloads, links and redistributes no NVIDIA SDK. Constructing
`DlssRrSelector` without an adapter selects NRD, including on RTX hardware.

## SDK review record

**Status** — Pending review. No package or version has been approved for
distribution. Leave `license_reviewed` false until the review covers the exact
runtime and intended use. Reopen the review when either changes.

Before enabling an adapter, record the following in the release review.

- Identify the vendor source, version, platforms, binary checksums and applicable
  SDK agreement. Review the terms for headers, samples, libraries, models and
  update components separately.
- Check development, testing and end-user rights. Record which files may be
  redistributed, any restrictions on modification or bundling, and the required
  notices, license text, branding and end-user disclosures.
- Review network, telemetry and update behavior. Confirm the approved package
  and driver requirements for each device and platform.
- Record the reviewer, approval date and scope. List approved shipped files
  in the distribution inventory with their reviewed SPDX license expressions.
  Keep unapproved files out of packages and build caches.

## Device and runtime selection

Use one selector per signal and history set. The adapter owns the loaded module
and initialized feature for the active device and must outlive the selector.
Its `Runtime()` reports live handles only after loading the reviewed library,
resolving its entry points and creating the feature. Clear the corresponding
handle on failure, device loss or unload. Keep both alive during evaluation.
A device report, installed header or file name cannot establish runtime presence.

`Select` reports eligibility. `Evaluate` repeats the checks each frame.
The result carries a `SelectionReason` for telemetry and
`SelectionReasonText` supplies the diagnostic.

| Condition | Reason |
| --- | --- |
| RT forced off or no active Ultra-RT plan | `DisabledByTier` |
| Another GPU vendor | `NonNvidiaAdapter` |
| Missing RTX, RT eligibility, compute or device feature support | `UnsupportedDevice` |
| Blocklisted, unknown or insufficient driver, or unknown minimum | `DriverUnsupported` |
| Eligible hardware with no adapter, loaded library or initialized feature | `SdkNotLinked` |
| Runtime lacks review clearance | `LicenseNotCleared` |
| Both gates passed, evaluation still pending | `Ready` |

The device probe and adapter must use the same ordered driver version encoding.
The adapter supplies the minimum for its reviewed package. Zero means unknown.
The unit test uses synthetic versions and a mock module and feature.

Only `Evaluated` yields `DenoiserBackend::DlssRr`. Every refusal, invalid input,
failed dispatch, incomplete output or failed quality check yields
`DenoiserBackend::Nrd` and an empty output. Route the original noisy signal to
NRD in that case. If NRD cannot resolve it, use the effect's raster fallback.
The selector makes this routing decision without executing NRD or publishing
render history.

## Evaluation and quality

Pass a render-sized, top-down plane following the
[motion and history contract](@ref motion-history). Each pixel carries linear
noisy radiance, a world-space unit normal, roughness, linear albedo, reversed
device depth and the reactive, composition and disocclusion masks. Supply the
near and far distances and positive exposure. Apply exposure once.

Motion is unjittered previous minus current in render pixels, positive right
and down. Multiply by `motion_to_uv` and add to the current unjittered UV.
Reject out-of-bounds and disoccluded history. Current and previous jitter
travel separately in pixels. The first frame, a change of feature or extent,
a fallback, or a missing or mismatched color, depth or motion key forces a
reset and zero previous jitter. The renderer applies resets before evaluation
and publishes the completed planes through `RenderHistory` afterward.

Return finite linear RGB for every render pixel. Pass the same renderer-owned
`DenoiserQualityGate` used for NRD, including its measurement function and
numeric limits. It compares noise RMSE, peak error and trail length inclusively.
Unavailable measurements fail closed. The adapter cannot supply its own score.

The GL-free `dlss_ray_reconstruction_test` target registers the
`DlssRayReconstruction` suite. It measures a noisy moving shadow against the
committed motion fixture using `MeasureGhosting`. The fixture allows zero
trail pixels and eight levels of peak error. A synthetic six-level RMS limit
allows opposite six-level errors to isolate the temporal rejection. This
checkout has no production NRD noise calibration. Supply that limit from the
NRD integration when qualifying a device.
