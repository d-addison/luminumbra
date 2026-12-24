#pragma once

#include "luminumbra_client/rendering/LightingSettings.h"
#include "luminumbra_client/rendering/LookModel.h"
#include "luminumbra_common/core/GraphicsPresets.h"

#include <string>

namespace Luminumbra::Client {

[[nodiscard]] inline Rendering::LightingTierPreset
LightingTierFor(luminumbra::core::LightingPreset preset) {
    using luminumbra::core::LightingPreset;
    switch (preset) {
        case LightingPreset::Low:
            return Rendering::LightingTierPreset::Low;
        case LightingPreset::High:
            break;
        case LightingPreset::UltraRt:
            return Rendering::LightingTierPreset::UltraRt;
    }
    return Rendering::LightingTierPreset::High;
}

[[nodiscard]] inline Rendering::LookPreset LookFor(luminumbra::core::LookStyle style) {
    using luminumbra::core::LookStyle;
    switch (style) {
        case LookStyle::Natural:
            break;
        case LookStyle::Film:
            return Rendering::LookPreset::AtmosphericFilm;
        case LookStyle::Painterly:
            return Rendering::LookPreset::StylisedPainterly;
    }
    return Rendering::LookPreset::PhotorealDefault;
}

// What the lighting row tells the player when the renderer draws a lower tier than
// the one chosen. Empty when the choice is drawn as asked.
[[nodiscard]] inline std::string
LightingSettingMessage(const Rendering::LightingSetting<Rendering::LightingTierPreset>& tier) {
    if (tier.effective == tier.requested)
        return {};
    const char* drawn = tier.effective == Rendering::LightingTierPreset::Low    ? "Low"
                        : tier.effective == Rendering::LightingTierPreset::High ? "High"
                                                                                : "Ultra RT";
    return std::string("Showing ") + drawn + ": " + std::string(tier.refusal_reason);
}

} // namespace Luminumbra::Client
