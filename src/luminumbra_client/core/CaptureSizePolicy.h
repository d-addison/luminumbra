#pragma once

#include <string>

namespace Luminumbra::Client::ScenarioHarness {

// Keep window admission independent of GLFW and the CLI parser.
constexpr bool
IsCapturePinned(bool scenario, bool render_benchmark, bool timelapse_verdict, bool survey_verdict) {
    return scenario || render_benchmark || timelapse_verdict || survey_verdict;
}

struct CaptureSize {
    int width;
    int height;
    constexpr bool operator==(const CaptureSize&) const = default;
};

struct CaptureSizeVerdict {
    bool accepted;
    std::string detail;
};

// Judge the dimensions of the rendered frame before any readback or analysis.
// Output pixels alone are insufficient: an upscaled internal image is uncalibrated too.
inline CaptureSizeVerdict JudgeCaptureSize(CaptureSize requested,
                                           CaptureSize framebuffer,
                                           CaptureSize internal,
                                           CaptureSize output) {
    if (requested.width > 0 && requested.height > 0 && framebuffer == requested &&
        internal == requested && output == requested) {
        return {true, {}};
    }
    const auto size_text = [](CaptureSize size) {
        return std::to_string(size.width) + "x" + std::to_string(size.height);
    };
    return {false,
            "verdict capture size requires " + size_text(requested) + "; got framebuffer " +
                size_text(framebuffer) + ", internal " + size_text(internal) + ", output " +
                size_text(output)};
}

} // namespace Luminumbra::Client::ScenarioHarness
