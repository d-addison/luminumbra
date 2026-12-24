#pragma once

#include "app/EcotopePreviewPanel.h"
#include "app/HeldDraws.h"
#include "app/JoinedDraws.h"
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
    // True when the world draws reached the renderer. `held` adds what is in the hands.
    bool Submit(Rendering::RenderPipeline& renderer,
                const Rendering::Camera& camera,
                std::shared_ptr<const Rendering::StaticDrawSnapshot> current,
                std::shared_ptr<const Rendering::StaticDrawSnapshot> world = {},
                HeldDraws* held = nullptr);
    // KitBrowser::Part, for the host. Reads the installed kits on first use.
    std::optional<KitPlacement>
    Part(const std::string& key, const std::string& id, const std::string& pin);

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
    JoinedDraws previewed, combined;
    std::string kit, part, message;
    std::size_t level = 0;
    float yaw = 0;
    bool loaded = false, finish = false, overlay = false, capture = false;
    bool attached = false, previousTaau = false, oversized = false;
    float previousScale = 1;
};

} // namespace Luminumbra::Client::App
