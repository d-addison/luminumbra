#pragma once

#include "app/WorldContentKit.h"

#include <filesystem>
#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>

namespace Luminumbra::Client::App {

struct BrowserLod {
    std::string source, generation, digest, unsupported;
    std::string libraryPin, bindings;
    std::map<std::string, std::string> finishes;
    // Linked LODs retain the exact meshes and shared arrays checked at admission.
    std::shared_ptr<const Rendering::StaticDrawSnapshot> libraryDraws;
};

struct BrowserKit {
    WorldContentKit manifest;
    std::string pin; // SHA-256 of the pinned manifest.json member.
    std::map<std::string, BrowserLod> lods;
    // Part id to fragment id to the compiled piece of its fracture GLB.
    std::map<std::string, std::map<std::string, BrowserLod>> fragments;
    std::uint64_t glbBytes = 0;
    std::uint64_t textureBytes = 0;
};

struct KitTotals {
    std::size_t kits = 0;
    std::uint64_t bytes = 0;
};

// One complete scan in bundle key order. Only peak carries across refreshes.
struct KitResidency {
    static constexpr std::size_t maxKits = 16;
    static constexpr std::uint64_t maxKitBytes = 512ull << 20;
    static constexpr std::uint64_t maxBytes = 1ull << 30;

    KitTotals attempted, loaded, refused, peak;
    std::map<std::string, std::string> diagnostics;

    [[nodiscard]] bool Admit(const std::string& key, const BrowserKit& kit);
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
    // World-space part at the requested pivot, without inspection rotation or debug colours.
    std::shared_ptr<const Rendering::StaticDrawSnapshot> draws{};
    std::string material{}; // The prop's physical material ID. Empty for parts that are not props.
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
    const KitResidency& Residency() const {
        return residency;
    }
    // One placeable LOD in part space, tagged with its level. Throws when the kit was
    // refused, or when the compiled generation does not match the pinned GLB.
    [[nodiscard]] std::shared_ptr<const Rendering::StaticDrawSnapshot>
    LoadLod(const std::string& key, const std::string& part, std::size_t level) const;
    // A prop part as Place would hand it over at its own pivot, without a preview. Empty when
    // no such prop is installed under `pin`. Throws when the kit was refused.
    [[nodiscard]] std::optional<KitPlacement>
    Part(const std::string& key, const std::string& part, const std::string& pin) const;
    // One piece of a broken prop, in the frame of its fragment. Null when the cache holds no
    // piece that can be drawn. Throws like LoadLod.
    [[nodiscard]] std::shared_ptr<const Rendering::StaticDrawSnapshot> LoadFragment(
        const std::string& key, const std::string& part, const std::string& fragment) const;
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
        return local != nullptr;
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
    KitResidency residency;
    std::string selectedKit, selectedPart;
    std::size_t selectedLevel = 0;
    std::shared_ptr<const Rendering::StaticDrawSnapshot> local;
    std::uint64_t revision = 0;
    Rendering::PropAppearance appearance{};
    KitPreview current;
    Rendering::StaticMatrix4 lastPlacement{};
    bool lastFinish = false, placeable = false;
    glm::dvec3 center{}, pivot{};
    double distance = 0;
};

} // namespace Luminumbra::Client::App
