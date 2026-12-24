#pragma once

#include "luminumbra_client/rendering/FarWorldSelection.h"

#include <string>

namespace Luminumbra::Client {

// What the far terrain distance row tells the player when the detailed far view was asked
// for but the renderer fell back to the shorter one. Empty when nothing was refused: a
// menu preview or an offscreen image never draws the detailed view.
[[nodiscard]] inline std::string
FarWorldSettingMessage(const Rendering::FarWorldSelection& selection) {
    using enum Rendering::FarWorldRefusal;
    if (selection.requested != Rendering::FarWorldMode::Ladder ||
        selection.effective == Rendering::FarWorldMode::Ladder)
        return {};
    const auto message = [](const char* reason) {
        return std::string("Detailed far view is off: ") + reason +
               " Showing the shorter, simpler view.";
    };
    switch (selection.refusal) {
        case None:
        case PreviewOverride:
        case OffscreenSuppressed:
            return {};
        case ImmutableAuthorityUnavailable:
        case HostAttachFailed:
            return message("this world has not made its distant terrain available.");
        case BackendUnavailable:
        case ShaderProgramUnavailable:
            return message("this graphics driver could not start it.");
        case AdmissionFailed:
            return message("it did not get the graphics memory it needs.");
        case InvalidCavePolicy:
        case CavePolicyMismatch:
            return message("its cave settings do not match this world.");
        case WaterUnavailable:
        case WaterSpanRefused:
            return message("distant water could not be prepared.");
        case MissingLimits:
        case InvalidRequests:
        case SpanRejected:
        case SpanHistoryExhausted:
            break;
    }
    return message("distant terrain could not be prepared.");
}

} // namespace Luminumbra::Client
