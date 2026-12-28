#pragma once

#include <cstddef>

// Pure decisions of KitBrowserPanel::BeginFrame and Submit, so tests drive them directly.
// Resting ground items never appear as an input: they must not hold the preview state.
namespace Luminumbra::Client::App::KitPreviewPlan {

struct BeginState {
    bool browserActive, capture, sceneCapture, visible, groundItems;
};

struct BeginSteps {
    bool clearGround;     // no ground list this frame
    bool endCapture;      // the scene capture is over: stop the browser
    bool stopHidden;      // the panel closed outside a capture: stop the browser
    bool restoreRenderer; // no browser: give back TAAU, render scale and the preview draws
    bool beginCapture;    // a scene capture may start now
};

// Mirrors the order of the steps: end the capture, hide, restore, then begin a capture.
constexpr BeginSteps Begin(const BeginState& in) {
    BeginSteps out{};
    bool active = in.browserActive;
    bool capture = in.capture;
    out.clearGround = !in.groundItems;
    if (capture && !in.sceneCapture) {
        out.endCapture = true;
        active = false;
        capture = false;
    }
    if (!in.visible && !capture && active) {
        out.stopHidden = true;
        active = false;
    }
    out.restoreRenderer = !active;
    out.beginCapture = in.sceneCapture && !capture;
    return out;
}

// Only an active browser with something to draw takes native resolution.
constexpr bool EntersPreview(bool browserActive, std::size_t previewDraws) {
    return browserActive && previewDraws != 0;
}

struct Failure {
    bool stopBrowser, restoreRenderer, rethrow, showMessage;
};

// A refused preview always ends in gameplay composition. Only a capture reports it.
constexpr Failure OnPreviewFailure(bool capture) {
    return {true, true, capture, !capture};
}

} // namespace Luminumbra::Client::App::KitPreviewPlan
