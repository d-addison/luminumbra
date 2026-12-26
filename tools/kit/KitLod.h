#pragma once

#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "luminumbra_common/authoring/StaticPropLod.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Kit {

struct LodVertex {
    float pos[3];
    float norm[3];
    float uv[2];
    // Include both channels in the weld key and every fetch remap.
    std::array<std::uint8_t, 4> wind;
    float growthOrder = 0;
};

// Appending a primitive gives it its own indices, including along material boundaries.
// Keep these ranges until simplification, before the static writer welds identical vertices.
struct LodPrimitive {
    std::size_t vertexEnd;
    std::size_t indexEnd;
    int material;
};

struct LodMeasurement {
    std::size_t triangles = 0;
    double maxDeviationM = 0;
    std::uint32_t errorPpm = 0;
    std::vector<LodPrimitive> draws;
};

struct LodSurface {
    Authoring::LMeshMaterial material;
    Authoring::LMeshGlass glass;
    Authoring::LMeshMaps maps;
};

struct VertexStreams {
    bool wind = false;
    bool growth = false;
};

struct LodBuild {
    LodSurface surface;
    // Manifest mode compiles the very bytes checked by LoadAssetKit.
    std::span<const std::uint8_t> source;
    bool authoredWind = false;
    VertexStreams streams;
    // A prefab owns the instance transforms and samples the original UV set.
    int prefabUv = -1;
    std::size_t firstGenerated = 1;
    unsigned pixelLimit = 2;
    double authoredDeviationM = 0;
    std::array<LodMeasurement, Authoring::kStaticPropLodCount> levels{};
};

std::array<float, 4> StaticMeshSphere(std::span<const LodVertex> vertices,
                                      std::span<const std::uint32_t> indices = {});

double MeasureDeviation(std::span<const LodVertex> vertices,
                        std::span<const std::uint32_t> previous,
                        std::span<const std::uint32_t> simplified);

bool SimplifyGrowth(std::span<const LodVertex> vertices,
                    std::span<const std::uint32_t> indices,
                    std::size_t target,
                    std::vector<std::uint32_t>& result,
                    float& error);

bool WriteStaticMesh(const std::string& path,
                     std::span<const LodVertex> vertices,
                     std::span<const std::uint32_t> indices,
                     VertexStreams streams,
                     const LodSurface& surface);

bool GenerateLods(const std::string& basePath,
                  std::span<const LodVertex> vertices,
                  std::span<const std::uint32_t> indices,
                  std::span<const LodPrimitive> primitives,
                  LodBuild& build);

using MeshCompiler = std::function<bool(const std::string&, const std::string&, bool, LodBuild*)>;
bool LoadPlantMember(const std::string& input,
                     const std::string& manifest,
                     std::vector<std::uint8_t>& storage,
                     LodBuild& build);

bool CompileKit(const std::string& source,
                const std::string& destination,
                const std::string& pin,
                const std::string& registry,
                bool withLibrary,
                const MeshCompiler& compile);

} // namespace Luminumbra::Kit
