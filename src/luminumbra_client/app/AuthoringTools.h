#pragma once
#include "app/RegisterDeveloperWidgets.h"
#include "debug/AuthoringParameters.h"
#include <memory>
#include <optional>

namespace luminumbra::core {
class SystemConfig;
}
namespace Luminumbra::Client::App {
class AuthoringTools {
public:
    struct EnvironmentPreview {
        std::optional<float> time_of_day;
        int weather_index = 0;
        float intensity = 0.0f;
    };

    AuthoringTools(const std::filesystem::path& root, const luminumbra::core::SystemConfig& config);
    ~AuthoringTools();
    DeveloperWidgetService Systems();
    DeveloperWidgetService Environment(Debug::AvailabilityFn available);
    EnvironmentPreview Preview() const;
    void Models();
    void Materials();
    void Animations();

private:
    struct Assets;
    std::unique_ptr<Assets> assets;
    Debug::ParameterDraft systems, environment;
    std::string status;
};
} // namespace Luminumbra::Client::App
