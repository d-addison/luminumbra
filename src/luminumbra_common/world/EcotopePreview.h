#pragma once

#include "Ecotope.h"
#include "PreviewCamera.h"

namespace Luminumbra::World {

struct EcotopePreviewInput {
    std::vector<std::filesystem::path> files;
    BiomeTable biomes;
    Authoring::VariationSets pools;
    EcotopeRules::Classify classify;
    EcotopeSampler sample;
    EcotopeRules::Measure measure{};
};

struct PreviewSite {
    EcotopeSite placement;
    std::size_t rule{};
    bool authority{};
    bool operator==(const PreviewSite&) const = default;
};

struct PreviewLayer {
    enum class Kind {
        Rule,
        Pass,
        Field,
        Ecotope
    };
    Kind kind{};
    std::string name;
    std::uint64_t rules{};
    bool enabled = true;
};

struct PreviewMarker {
    std::size_t site{};
    // Normalized screen coordinates of the ground contact and pixels per metre
    // expressed as a fraction of the viewport height.
    double x{}, y{}, scale{}, depth{};
    bool operator==(const PreviewMarker&) const = default;
};

// The host owns the frozen sampling inputs. A failed file edit or region change
// throws without replacing the last successful footprint.
class EcotopePreview {
public:
    EcotopePreview(EcotopePreviewInput source, EcotopeWindow bounds, std::uint64_t initialSeed);
    static EcotopePreview Open(const std::filesystem::path& scene,
                               EcotopeWindow bounds = {-2, -2, 4, 4},
                               std::uint64_t initialSeed = 0);
    bool reload();
    void scrub(std::uint64_t value);
    void setRegion(EcotopeWindow bounds);
    [[nodiscard]] std::uint64_t seed() const {
        return currentSeed;
    }
    [[nodiscard]] EcotopeWindow region() const {
        return window;
    }
    [[nodiscard]] const auto& sites() const {
        return footprint;
    }
    [[nodiscard]] auto descriptions() const {
        return rules.descriptions();
    }
    [[nodiscard]] const auto& layers() const {
        return filters;
    }
    void enable(std::size_t layer, bool enabled);
    void isolate(std::size_t layer);
    void showAll();
    [[nodiscard]] std::uint64_t visibleRules() const;
    [[nodiscard]] std::vector<PreviewMarker> project(PreviewCamera camera, double aspect) const;

private:
    EcotopePreviewInput input;
    EcotopeWindow window;
    std::uint64_t currentSeed;
    std::vector<std::string> bytes;
    EcotopeRules rules;
    std::vector<PreviewLayer> filters;
    std::vector<PreviewSite> footprint;
};

} // namespace Luminumbra::World
