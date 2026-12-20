#pragma once

#include "app/WorldContentKit.h"

#include <filesystem>
#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>

namespace Luminumbra::Client::App {

struct BrowserLod {
    std::string source, generation, digest, unsupported;
    std::map<std::string, std::string> finishes;
};

struct BrowserKit {
    WorldContentKit manifest;
    std::string pin; // SHA-256 of the pinned manifest.json member.
    std::map<std::string, BrowserLod> lods;
};

struct KitViewControls {
    float yaw = 0;
    bool finish = false;
};

// An engine-neutral request to place the previewed prop part. The kit browser
// never names game items; the host that supplies the handler owns that join.
struct KitPlacement {
    std::string bundle, kit, part;
    std::string pin; // The bundle's manifest pin, so the host joins against the same review.
    glm::dvec3 position{};
};

struct KitPreview {
    std::shared_ptr<const Rendering::StaticDrawSnapshot> draws;
    Rendering::StaticBounds bounds;
    glm::dvec3 pivot{};
};

// The same model serves the console and capture hosts. No world, UI or GPU
// ownership. Only Place can cross the supplied host boundary.
class KitBrowser {
public:
    using Placement = std::function<bool(const KitPlacement& request)>;
    explicit KitBrowser(Placement place = {});
    void Load(const std::filesystem::path& library,
              const std::filesystem::path& installed,
              const std::filesystem::path& cache,
              const std::filesystem::path& data);
    const auto& Kits() const {
        return kits;
    }
    void Select(const std::string& key,
                const std::string& part,
                std::size_t level = 0,
                std::uint64_t seed = 0);
    KitViewControls SelectCapture(std::string_view request);
    void ForceLod(std::size_t level);
    KitPreview Frame(const glm::dmat4& cameraToWorld, double yawDegrees, bool showFinish);
    bool Place();
    void Clear();
    bool Active() const {
        return prefab != nullptr;
    }
    // A prop part is selected and a host placement handler exists.
    bool CanPlace() const {
        return Active() && placeable && static_cast<bool>(place);
    }
    bool Placeable() const {
        return Active() && placeable;
    }
    static glm::vec3 FinishColor(std::string_view finish);

private:
    Placement place;
    std::filesystem::path project;
    std::map<std::string, BrowserKit> kits;
    std::string selectedKit, selectedPart;
    std::size_t selectedLevel = 0;
    Rendering::PropAppearance appearance{};
    std::shared_ptr<const Rendering::StaticPrefab> prefab;
    KitPreview current;
    Rendering::StaticMatrix4 lastPlacement{};
    bool lastFinish = false, placeable = false;
    glm::dvec3 center{}, pivot{};
    double distance = 0;
    Rendering::StaticScene scene;
};

} // namespace Luminumbra::Client::App
