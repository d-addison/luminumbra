#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Kit {
using Json = nlohmann::json;
using Bytes = std::span<const std::uint8_t>;

// Offline importer. Locations inside a member are relative to that member.
// The caller owns delivery verification, semantic joins and publication.
struct Refusal {
    std::string rule;
    Json location;
};

inline void Require(bool ok, const char* rule, Json location = Json::object()) {
    if (!ok)
        throw Refusal{rule, std::move(location)};
}

Json Parse(Bytes input, const char* rule);
Json LoadManifest(Bytes input);
Json LoadRig(Bytes input);

// Mesh index and primitive index address immutable local streams. Nodes
// instance these meshes without transforming or welding their vertices.
struct Draw {
    std::vector<float> positions, normals, uv, weights, mask, growthOrder;
    std::vector<std::uint32_t> joints, indices;
};
struct Piece {
    Json document;
    Json targetBounds = Json::array();
    std::vector<std::vector<Draw>> meshes;
    std::vector<std::uint8_t> lmor;
    Json Readback() const;
};
Piece LoadPiece(Bytes input, bool morph);

} // namespace Luminumbra::Kit
