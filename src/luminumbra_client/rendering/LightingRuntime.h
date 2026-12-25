#pragma once

#include "LightingSettings.h"
#include "LookModel.h"
#include "RuntimeLighting.h"

namespace Luminumbra::Rendering {

// What the running renderer draws before anyone asks for a different look.
struct RendererLightingState {
    bool bloom = false;
    bool volumetric_lighting = false;
    float bloom_intensity = 0.08f;
    bool local_shadows = false; // the passes can draw them

    bool operator==(const RendererLightingState&) const = default;
};

struct ResolvedRuntimeLighting {
    RuntimeLighting values;
    // Each effective field describes what the passes draw, not just the plan.
    ResolvedLightingSettings report;
};

// The look is the base layer. Settings multiply its contrast, tint and fill and
// add their exposure stops. The user's graphics settings keep the last word on
// bloom and volumetrics: a request can hold them back but never switch them on.
[[nodiscard]] ResolvedRuntimeLighting ResolveRuntimeLighting(const LightingCapabilities& caps,
                                                             const LightingSettings& settings,
                                                             const LightingOverrides& scene,
                                                             const LookParameters& look,
                                                             const RendererLightingState& renderer);

// Admit only the kinds this renderer draws, so nothing accepted is dropped.
[[nodiscard]] LightAndEffectLimits RendererSubmissionLimits(LightAndEffectLimits host = {});

} // namespace Luminumbra::Rendering
