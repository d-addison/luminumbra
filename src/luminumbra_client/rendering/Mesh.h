#pragma once
#include "luminumbra_common/animation/SkinnedMorph.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "rhi/SceneDraw.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

struct Vertex {
    glm::vec3 pos;
    glm::vec3 norm;
    glm::vec2 uv;
};

static_assert(sizeof(Vertex) == 32, "LMSH vertex layout is 32 bytes");

//.lmesh v2 (LMS2) vertex layout for skinned meshes. Guarded as a separate
// struct so the v1 (LMSH) load path above stays untouched: v1 files keep the
// 32-byte Vertex layout, LMS2 files carry u8x4 joints + u8x4 weights.
struct SkinnedVertex {
    glm::vec3 pos;
    glm::vec3 norm;
    glm::vec2 uv;
    uint8_t joints[4];
    uint8_t weights[4];
};
static_assert(sizeof(SkinnedVertex) == 40, "LMS2 vertex layout is 40 bytes");

struct Mesh {
private:
    Rhi::SceneGeometry geometry_;

public:
    Mesh() = default;
    explicit Mesh(Rhi::SceneGeometry geometry);
    ~Mesh() = default;
    Rhi::GeometryHandle geometry() const {
        return geometry_.handle();
    }

    uint32_t indexCount = 0;
    bool hasWind = false;
    // Non-zero only for skinned (LMS2) meshes: the joint palette uploaded to
    // the skinning SSBO must carry exactly this many mat4s.
    uint32_t jointCount = 0;
    luminumbra::animation::MorphBinding morph{};
    std::vector<uint32_t> jointSlots;
    std::vector<std::unique_ptr<Mesh>> skinLods;
    Authoring::LMeshMaterial material;
    Authoring::LMeshGlass glass; // Zero transmission for legacy mesh records.
    glm::vec4 boundingSphere;    // x, y, z, radius
};

struct MeshMaps {
    StaticTextureBinding base, emission;
};

// CPU-only ownership: safe to prepare and destroy on a JobSystem worker.
// Payload storage is bounded by the validated file's exact vertex/index counts.
struct MeshPayload {
    std::vector<Vertex> vertices;
    std::vector<Authoring::WindWeights> wind;
    std::vector<float> growthOrder; // CPU only, in the same order as vertices.
    std::vector<SkinnedVertex> skinnedVertices;
    std::vector<luminumbra::animation::MorphDelta> morphDeltas;
    std::vector<uint32_t> indices;
    glm::vec4 boundingSphere{0.0f};
    uint32_t jointCount = 0;
    luminumbra::animation::MorphBinding morph{};
    Authoring::LMeshMaterial material;
    Authoring::LMeshGlass glass; // Zero transmission for legacy mesh records.
    MeshMaps maps;
    std::filesystem::path resolvedPath;
    std::vector<uint32_t> jointSlots;
    std::vector<MeshPayload> skinLods;

    std::size_t upload_bytes() const;
};

// Decode a UTF-8 mesh key against `root_path` without converting through the native narrow
// Windows code page. Absolute keys (including Windows UNC roots) stay intact.
std::filesystem::path ResolveMeshKeyPath(std::string_view key,
                                         const std::filesystem::path& root_path);

class MeshLoader {
public:
    // These functions do no GL work. Optional static candidates retain the
    // draw pass's quiet missing-LOD behavior; malformed present files still log.
    static std::unique_ptr<MeshPayload> Read(const std::filesystem::path& path,
                                             bool optional = false);
    static std::unique_ptr<MeshPayload> Read(const std::string& path, bool optional = false);
    static std::unique_ptr<MeshPayload> Read(const char* path, bool optional = false);
    static std::unique_ptr<MeshPayload> ReadSkinned(const std::filesystem::path& path);
    static std::unique_ptr<MeshPayload> ReadSkinned(const std::string& path);
    static std::unique_ptr<MeshPayload> ReadSkinned(const char* path);
    // Owner-thread only; consumes an already validated CPU payload, with no I/O.
    static std::unique_ptr<Mesh> Adopt(const MeshPayload& payload);
    // Monotonic diagnostic: attempted mesh file opens, including failed opens.
    static std::uint64_t file_read_count();
    static std::unique_ptr<Mesh> Load(const std::filesystem::path& path);
    static std::unique_ptr<Mesh> Load(const std::string& path);
    static std::unique_ptr<Mesh> Load(const char* path);
    // Build a Mesh from IN-MEMORY arrays (no disk I/O) — used to register runtime-generated
    // PROCEDURAL tree meshes into the instanced static-mesh cache (vast-forest palette). Same
    // VAO layout as Load (attrib 0=pos,1=norm,2=uv); the instanced path adds the matrix at 3-6.
    static std::unique_ptr<Mesh> CreateFromArrays(const std::vector<Vertex>& vertices,
                                                  const std::vector<uint32_t>& indices);
    // Loads an.lmesh v2 (LMS2) skinned mesh: VAO layout 0=pos, 1=norm,
    // 2=uv, 3=joints (u8x4 integer), 4=weights (u8x4 normalized)..
    static std::unique_ptr<Mesh> LoadSkinned(const std::filesystem::path& path);
    static std::unique_ptr<Mesh> LoadSkinned(const std::string& path);
    static std::unique_ptr<Mesh> LoadSkinned(const char* path);
};

} // namespace Luminumbra::Rendering
