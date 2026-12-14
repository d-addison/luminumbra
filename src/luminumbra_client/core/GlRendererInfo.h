#pragma once

#include "luminumbra_common/core/GraphicsPresetClassifier.h"
#include <nlohmann/json.hpp>
#include <string>

namespace Luminumbra::Client {

// Own the startup strings independently of any later settings UI hardware probes.
struct GlRendererInfo {
    std::string vendor;
    std::string renderer;
    std::string version;
    bool software = luminumbra::core::IsSoftwareGlRenderer(vendor, renderer);

    [[nodiscard]] nlohmann::json report() const {
        return {{"vendor", vendor},
                {"renderer", renderer},
                {"version", version},
                {"software", software}};
    }
};

} // namespace Luminumbra::Client
