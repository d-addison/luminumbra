#pragma once

#include <algorithm>

namespace Luminumbra::Client::Input {

// Content scale describes the monitor. RmlUi uses logical window coordinates,
// so applying that scale again to the document would double-scale HiDPI windows.
struct UiInputSettings {
    float sensitivity = 0.025f;
    bool invert_y = false;
    float ui_scale = 1.0f;
    float text_scale = 1.0f;
    float dpi_x = 1.0f;
    float dpi_y = 1.0f;

    float FontScale() const {
        return std::clamp(ui_scale * text_scale, 0.75f, 2.5f);
    }
    // The layout is designed for 1040 by 720. Windows up to 1080 lines keep that size,
    // and larger ones grow from there. Matching the window would double it at 1440 lines.
    float Density(int width, int height) const {
        const float fit =
            std::min(static_cast<float>(width) / 1040.0f, static_cast<float>(height) / 720.0f);
        return std::max({0.875f, std::min(fit, 1.0f), fit / 1.5f}) * ui_scale;
    }
};

} // namespace Luminumbra::Client::Input
