#pragma once

#include "../authoring/VariationSet.h"
#include "../mods/ModDependencySolver.h"
#include "../persistence/PropState.h"
#include "BiomeTable.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::World {

enum class EcotopePass : std::uint8_t {
    Authored,
    Infrastructure,
    Trees,
    Vignettes,
    Dependents,
    GroundCover
};

struct EcotopeSample {
    std::uint8_t biome = kNoBiome;
    std::array<std::uint8_t, 8> weights{};
    std::string culture; // External filter only when the biome table has no culture bindings.
};

// Sample the frozen biome, culture and ecotope weights at the centre of a 2 m square.
using EcotopeSampler = std::function<EcotopeSample(int x, int z)>;

struct EcotopeWindow {
    int cellX{}, cellZ{}, width{}, height{}; // Signed 32 m cells, half-open.
};

struct EcotopeSite {
    int x{}, z{}; // World metres. Support height is resolved by the receiving host.
    EcotopePass pass{};
    std::string part;
    std::uint64_t seed{};
    bool operator==(const EcotopeSite&) const = default;
};

struct EcotopeAuthoritySite {
    EcotopeSite placement;
    Props::Creation creation;
    bool operator==(const EcotopeAuthoritySite&) const = default;

    // Append a root to the host's next prop delta after support resolution. The
    // delta allocator supplies the persistent ID. Apply checks site uniqueness.
    [[nodiscard]] bool stage(Props::Delta& delta,
                             const Props::Defaults& defaults,
                             std::int64_t heightMm,
                             std::uint32_t feedback) const;
};

struct EcotopeResult {
    std::vector<EcotopeAuthoritySite> authority;
    std::vector<EcotopeSite> cosmetic;
    // An active cover pass may intentionally produce zero sites.
    bool replacesCover{};
    bool operator==(const EcotopeResult&) const = default;
};

class EcotopePlacement;

// Indexed in canonical file and declaration order, before pass scheduling.
struct EcotopeRuleInfo {
    std::string ecotope; // File ID / ecotope ID
    std::size_t index{}; // Within the ecotope, even when several rules share one pool.
    std::string pool;
    EcotopePass pass{};
    std::vector<std::string> fields; // Influence channels read or written.
};

struct EcotopePartBounds {
    double heightM{};          // Part height above support in metres (>= 0).
    double footprintRadiusM{}; // Conservative yaw-invariant prop-kit v2 exclusion radius in metres.

    static constexpr std::size_t maxFootprintVertices = 32;

    // Derive conservative yaw-invariant exclusion radius around the contact centroid
    // from a prop-kit v2 footprint polygon (metres).
    [[nodiscard]] static EcotopePartBounds
    FromPropFootprint(std::span<const std::array<double, 2>> footprint,
                      std::array<double, 2> contactCentroid,
                      double heightM);
};

class EcotopeRules {
public:
    // The pinned kit supplies the classification independently of the rule author.
    // Return SimData for any collision, interaction, loot or persistent part.
    using Classify = std::function<luminumbra::mods::ModTier(const std::string&)>;
    // Optional kit bounds for landmark protect volumes and prop-kit v2 exclusions.
    // When omitted, parts evaluated against a protect volume conservatively count as tall.
    using Measure = std::function<EcotopePartBounds(const std::string&)>;
    // Load lowers .luau sources once, then admits all documents together as JSON.
    // Empty paths opt out. Invalid files, joins or dependency ranges throw invalid_argument.
    static EcotopeRules Load(std::span<const std::filesystem::path> paths,
                             const BiomeTable& biomes,
                             const Authoring::VariationSets& pools,
                             const Classify& classify,
                             const WorldgenFileReader& read = ReadWorldgenFile,
                             const Measure& measure = {});
    static EcotopeRules Compile(std::span<const std::string> files,
                                const BiomeTable& biomes,
                                const Authoring::VariationSets& pools,
                                const Classify& classify,
                                const Measure& measure = {});

    // Admitted JSON in file ID order, ready for packaging or replay through Compile.
    [[nodiscard]] std::span<const std::string> canonicalFiles() const;

    // The existing solver still sees the host's packages in their original order.
    [[nodiscard]] luminumbra::mods::ModSetIdentity
    authorityIdentity(std::span<const luminumbra::mods::ModPackage> base = {}) const;

    // Only the server returns creation keys. The client imports frozen server sites
    // (including the requested halo) as field sources, never creating authority roots.
    [[nodiscard]] EcotopePlacement
    server(std::uint64_t seed, EcotopeWindow window, EcotopeSampler sample) const;
    [[nodiscard]] EcotopePlacement client(std::uint64_t seed,
                                          EcotopeWindow window,
                                          EcotopeSampler sample,
                                          std::span<const EcotopeAuthoritySite> sources = {}) const;
    [[nodiscard]] EcotopeWindow clientSourceWindow(EcotopeWindow window) const;
    [[nodiscard]] std::span<const EcotopeRuleInfo> descriptions() const;

private:
    friend class EcotopePlacement;
    friend struct EcotopeProgramAccess;
    static constexpr std::size_t maxFileBytes = 64 * 1024;
    static std::string LowerLuau(const std::string& source);
    struct Program;
    std::shared_ptr<const Program> program;
};

class EcotopePlacement {
public:
    static constexpr int cellMetres = 32;
    static constexpr int candidatesPerCell = 64;
    static constexpr int cellsPerStep = 8;
    static constexpr int candidatesPerStep = candidatesPerCell * cellsPerStep;

    EcotopePlacement(EcotopePlacement&&) noexcept;
    ~EcotopePlacement();
    [[nodiscard]] bool done() const;
    // Optional inspection hook for emitted sites. The index addresses descriptions().
    using Observer = std::function<void(const EcotopeSite&, std::size_t)>;
    void observe(Observer observer);
    // One bounded scheduling step, returning attempted candidates including rejections.
    int step();
    [[nodiscard]] const EcotopeResult& result() const;

private:
    friend class EcotopeRules;
    struct State;
    explicit EcotopePlacement(std::unique_ptr<State> state);
    std::unique_ptr<State> state;
};

} // namespace Luminumbra::World
