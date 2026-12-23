#pragma once

#include "app/EcotopePreviewPanel.h"
#include "app/KitBrowser.h"
#include "app/RegisterDeveloperWidgets.h"
#include "rendering/ClusterLod.h"

#include <utility>

namespace Luminumbra::Rendering {
class Camera;
class RenderPipeline;
} // namespace Luminumbra::Rendering

namespace Luminumbra::Client::App {

class KitBrowserPanel {
public:
    KitBrowserPanel(std::filesystem::path root, KitBrowser::Placement place);
    DeveloperWidgetService Widget(Debug::AvailabilityFn available);
    void BeginFrame(Rendering::RenderPipeline& renderer,
                    bool visible,
                    bool sceneCapture,
                    const std::shared_ptr<const Rendering::StaticDrawSnapshot>& placed);
    // Already fitted and swept. A ground proxy would lose the per-site emission binding.
    void SetCaveDraws(std::shared_ptr<const Rendering::StaticDrawSnapshot> draws) {
        caves = std::move(draws);
    }
    bool HasCaveDraws() const {
        return caves != nullptr;
    }
    void Submit(Rendering::RenderPipeline& renderer,
                const Rendering::Camera& camera,
                std::shared_ptr<const Rendering::StaticDrawSnapshot> current);

private:
    void Load();
    void Draw(const Debug::Availability& world);
    void Stop();
    void Restore(Rendering::RenderPipeline& renderer);

    std::filesystem::path root;
    KitBrowser browser;
    EcotopePreviewPanel region;
    bool worldPreview = false;
    Rendering::ClusterLod ground;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> caves;
    std::string kit, part, message;
    std::size_t level = 0;
    float yaw = 0;
    bool loaded = false, finish = false, overlay = false, capture = false;
    bool attached = false, previousTaau = false;
    float previousScale = 1;
};

} // namespace Luminumbra::Client::App
