#pragma once

#include <array>

namespace Luminumbra::Rendering {

// Neutral values leave every pass byte-identical to a frame with no request.
struct RuntimeLighting {
    using Rgb = std::array<float, 3>;
    static constexpr Rgb kUnit{1.0f, 1.0f, 1.0f};

    float exposure_scale = 1.0f; // applied once, by the display transform
    float contrast = 1.0f;       // multiplies the shipped grade
    Rgb shadow_tint = kUnit;     // multiplies the shipped shadow tint
    Rgb ambient = kUnit;         // multiplies ambient light on opaque surfaces
    float scatter_scale = 1.0f;  // multiplies light scattered into distance haze
    float bloom_intensity = 0.08f;
    bool volumetric_lighting = true; // false holds back the user's volumetrics
    bool cascaded_shadows = true;    // false leaves every shadow layer fully lit
    bool screen_space_ao = true;     // false leaves the occlusion image white
    float tone_curve = 1.0f;
    Rgb ramp_low = kUnit;
    Rgb ramp_high = kUnit;
    float quantization = 0.0f;
    float banding = 0.0f;
    bool local_shadows = false; // one campfire near the camera casts shadows

    // True when the display transform has look work beyond the shipped grade.
    [[nodiscard]] bool has_display_look() const noexcept {
        return tone_curve != 1.0f || ramp_low != kUnit || ramp_high != kUnit ||
               quantization != 0.0f || banding != 0.0f;
    }

    bool operator==(const RuntimeLighting&) const = default;
};

} // namespace Luminumbra::Rendering
