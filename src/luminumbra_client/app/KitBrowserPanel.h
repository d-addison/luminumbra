#pragma once

#include "app/KitBrowser.h"
#include "app/RegisterDeveloperWidgets.h"
#include "rendering/ClusterLod.h"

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
    void Submit(Rendering::RenderPipeline& renderer,
                const Rendering::Camera& camera,
                std::shared_ptr<const Rendering::StaticDrawSnapshot> current);

private:
    void Load();
    void Draw();
    void Stop();
    void Restore(Rendering::RenderPipeline& renderer);

    std::filesystem::path root;
    KitBrowser browser;
    Rendering::ClusterLod ground;
    std::string kit, part, message;
    std::size_t level = 0;
    float yaw = 0;
    bool loaded = false, finish = false, overlay = false, capture = false;
    bool attached = false, previousTaau = false;
    float previousScale = 1;
};

} // namespace Luminumbra::Client::App
