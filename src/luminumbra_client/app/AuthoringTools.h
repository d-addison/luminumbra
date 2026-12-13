#pragma once
#include "app/PhotoEnvironment.h"
#include "app/RegisterDeveloperWidgets.h"
#include "debug/AuthoringParameters.h"
#include <memory>

namespace luminumbra::core {
class SystemConfig;
}
namespace Luminumbra::Rendering {
class RenderPipeline;
}
namespace Luminumbra::Client::App {
class AuthoringTools {
public:
    AuthoringTools(const std::filesystem::path& root, const luminumbra::core::SystemConfig& config);
    ~AuthoringTools();
    DeveloperWidgetService Systems();
    DeveloperWidgetService Environment(Debug::AvailabilityFn available);
    void Restore(Rendering::RenderPipeline& pipeline);
    void Preview(Rendering::RenderPipeline& pipeline);
    void Models();
    void Materials();
    void Animations();

private:
    struct Assets;
    std::unique_ptr<Assets> assets;
    Debug::ParameterDraft systems, environment;
    PhotoWeatherOverride weather;
    std::optional<float> time;
    std::string status;
};
} // namespace Luminumbra::Client::App
