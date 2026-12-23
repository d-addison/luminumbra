#pragma once

#include "Ecotope.h"

#include <optional>

namespace Luminumbra::World {

struct EcotopeRules::Program {
    using Tier = luminumbra::mods::ModTier;
    static constexpr std::size_t fields = 5;
    static constexpr std::size_t attractField = 5;
    static constexpr std::size_t passes = 6;
    static constexpr std::size_t maxLandmarks = 64;
    static constexpr std::size_t maxVolumesPerList = 64;
    static constexpr std::size_t maxSplinePoints = 64;
    enum class Mode {
        Require,
        Exclude,
        Falloff
    };
    struct Condition {
        Mode mode{};
        int radius{};
        std::size_t field{};
        std::string pool;     // Nonempty for a direct halo test.
        std::string landmark; // Optional landmark ID filter for attract:landmark.
        std::size_t mask{};
        std::optional<std::size_t> landmarkIndex;
    };
    struct VistaCone {
        std::array<double, 2> eye{};
        std::array<double, 2> axis{};
        std::array<double, 2> normal{};
        double lengthSq{};
        double length{};
        double slope{};
        double sideScale{};
    };
    struct ProtectDisc {
        Tier tier{};
        std::array<double, 2> center{};
        double radius{};
        double maxHeight{};
    };
    struct ProtectCone {
        Tier tier{};
        VistaCone cone{};
        double maxHeight{};
    };
    struct FrameCone {
        Tier tier{};
        VistaCone cone{};
    };
    struct AttractSpline {
        Tier tier{};
        std::size_t landmarkIndex{};
        std::vector<std::array<double, 2>> points;
        double distance{};
    };
    struct LandmarkInfo {
        std::string id;
        Tier tier{};
        bool hasAttract{};
    };
    struct Rule {
        std::size_t description{};
        Tier tier{};
        EcotopePass pass{};
        std::uint8_t biome{};
        std::size_t channel{};
        std::vector<std::string> cultures;
        std::string pool;
        std::shared_ptr<const Authoring::VariationSet> variations;
        std::vector<EcotopePartBounds> partBounds;
        int attempts{}, ordinal{};
        std::uint32_t density{};
        std::uint64_t revision{};
        std::optional<std::array<int, 2>> anchor;
        std::vector<Condition> conditions;
        std::vector<std::size_t> writes;
        bool attracted{};
    };
    struct Mask {
        std::string pool;
        int radius{};
    };
    std::string kit;
    std::vector<std::string> canonicalFiles;
    std::vector<luminumbra::mods::ModPackage> packages;
    std::vector<Rule> rules;
    std::vector<EcotopeRuleInfo> descriptions;
    std::vector<Mask> masks;
    std::vector<LandmarkInfo> landmarks;
    std::vector<ProtectDisc> protectDiscs;
    std::vector<ProtectCone> protectCones;
    std::vector<FrameCone> frameCones;
    std::vector<AttractSpline> attractSplines;
    std::array<int, fields> reach{};
    int serverHalo{}, clientHalo{};
    void link();
};

} // namespace Luminumbra::World
