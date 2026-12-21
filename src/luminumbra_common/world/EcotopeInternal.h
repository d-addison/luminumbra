#pragma once

#include "Ecotope.h"

#include <optional>

namespace Luminumbra::World {

struct EcotopeRules::Program {
    using Tier = luminumbra::mods::ModTier;
    static constexpr std::size_t fields = 5;
    static constexpr std::size_t passes = 6;
    enum class Mode {
        Require,
        Exclude,
        Falloff
    };
    struct Condition {
        Mode mode{};
        int radius{};
        std::size_t field{};
        std::string pool; // Nonempty for a direct halo test.
        std::size_t mask{};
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
        int attempts{}, ordinal{};
        std::uint32_t density{};
        std::uint64_t revision{};
        std::optional<std::array<int, 2>> anchor;
        std::vector<Condition> conditions;
        std::vector<std::size_t> writes;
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
    std::array<int, fields> reach{};
    int serverHalo{}, clientHalo{};
    void link();
};

} // namespace Luminumbra::World
