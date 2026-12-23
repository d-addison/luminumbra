#pragma once

#include "luminumbra_common/world/EcotopePreview.h"

#include <luminumbra/rendering/StaticRenderer.h>
#include <map>
#include <optional>

namespace Luminumbra::Client::App {

class EcotopePreviewPanel {
public:
    void Draw(const std::filesystem::path& root);

private:
    std::array<char, 512> path{};
    std::optional<World::EcotopePreview> preview;
    World::PreviewCamera camera;
    std::map<std::string, Rendering::StaticLightRig> rigs;
    std::string lighting = "Studio";
    std::string message;
    bool opening = true;
    double nextPoll = 0;
};

} // namespace Luminumbra::Client::App
