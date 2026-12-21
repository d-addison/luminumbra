#pragma once

#include "Ecotope.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::World {

enum class EcotopeGraphNodeKind : std::uint8_t {
    Pool,
    Density,
    Requires,
    Excludes,
    Falloff,
    CultureFilter,
    PassOrder,
    FieldWrite,
    RuleOutput
};

struct EcotopeGraphEcotope {
    std::string id;
    std::string biome;
    int channel{};
    bool operator==(const EcotopeGraphEcotope&) const = default;
};

struct EcotopeGraphNode {
    std::string id;
    EcotopeGraphNodeKind kind{};
    // Used by Pool, and by Requires/Excludes/Falloff when targeting a direct halo pool.
    std::string pool;
    // Used by Density.
    double density = 1.0;
    int attempts = 1;
    // Used by Requires/Excludes/Falloff when targeting an influence field.
    std::string field;
    int radiusM = 1;
    // Used by CultureFilter.
    std::vector<std::string> cultures;
    // Used by PassOrder.
    int pass{};
    std::optional<std::array<int, 2>> at;
    // Used by FieldWrite.
    std::vector<std::string> fields;
    // Used by RuleOutput.
    std::string ecotope;
    int index{};
    bool operator==(const EcotopeGraphNode&) const = default;
};

struct EcotopeGraphEdge {
    std::string from;
    std::string fromPort;
    std::string to;
    std::string toPort;
    bool operator==(const EcotopeGraphEdge&) const = default;
};

// Editor-only sidecar metadata. Strictly ignored when compiling to ecotope.v1 IR.
struct EcotopeNodeLayout {
    double x{};
    double y{};
    bool collapsed{};
    bool operator==(const EcotopeNodeLayout&) const = default;
};

struct EcotopeGraphComment {
    std::string id;
    std::string text;
    double x{};
    double y{};
    double width{};
    double height{};
    bool operator==(const EcotopeGraphComment&) const = default;
};

struct EcotopeGraphLayout {
    std::map<std::string, EcotopeNodeLayout> nodes;
    std::vector<EcotopeGraphComment> comments;
    [[nodiscard]] bool empty() const {
        return nodes.empty() && comments.empty();
    }
    bool operator==(const EcotopeGraphLayout&) const = default;
};

// Fast non-allocating check used to detect ecotope graph documents before parsing.
[[nodiscard]] bool IsEcotopeGraphJson(std::string_view json);

class EcotopeGraph {
public:
    static constexpr std::size_t maxGraphBytes = 256 * 1024;
    static constexpr std::size_t maxNodes = 1024;
    static constexpr std::size_t maxEdges = 4096;
    static constexpr std::size_t maxComments = 256;

    std::string id;
    std::string kitId;
    std::string tier; // "sim_data" or "client_cosmetic"
    std::vector<EcotopeGraphEcotope> ecotopes;
    std::vector<EcotopeGraphNode> nodes;
    std::vector<EcotopeGraphEdge> edges;
    EcotopeGraphLayout layout;

    // Parse a luminumbra.ecotope_graph.v1 JSON document (with optional embedded layout).
    static EcotopeGraph FromJson(std::string_view json);
    // Lift a luminumbra.ecotope.v1 IR document into an equivalent lossless DAG.
    static EcotopeGraph FromEcotopeJson(std::string_view irJson);

    // Serialize back to luminumbra.ecotope_graph.v1 JSON.
    [[nodiscard]] std::string toJson(bool includeLayout = true) const;

    // Standalone editor layout sidecar serialization.
    [[nodiscard]] std::string layoutToJson() const;
    void applyLayoutJson(std::string_view layoutJson);

    // Compile graph topology and nodes to canonical luminumbra.ecotope.v1 IR JSON.
    // Validates node references, acyclicity, port compatibility, and required inputs.
    // Never reads layout sidecar state.
    [[nodiscard]] std::string compileToIr() const;

    // SHA-256 hex digest of a canonical luminumbra.ecotope.v1 IR payload.
    [[nodiscard]] static std::string HashIr(std::string_view canonicalIrJson);
    [[nodiscard]] std::string irHash() const;

    // Compile to luminumbra.ecotope.v1 IR and feed directly through EcotopeRules::Compile.
    [[nodiscard]] EcotopeRules compile(const BiomeTable& biomes,
                                       const Authoring::VariationSets& pools,
                                       const EcotopeRules::Classify& classify) const;
    static EcotopeRules Compile(std::span<const EcotopeGraph> graphs,
                                const BiomeTable& biomes,
                                const Authoring::VariationSets& pools,
                                const EcotopeRules::Classify& classify);

    bool operator==(const EcotopeGraph&) const = default;
};

} // namespace Luminumbra::World
