#include "Mesh.h"
#include "UploadBudget.h"
#include "core/Log.h"
#include "kit/KitTexture.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <system_error>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

std::atomic<std::uint64_t>& MeshFileReads() {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

constexpr std::string_view kDataPrefix = "data/";

bool HasDataPrefix(const std::filesystem::path& path) {
    return Filesystem::GenericUtf8PathString(path).starts_with(kDataPrefix);
}

std::filesystem::path DataRelativePath(const std::filesystem::path& path) {
    const std::string genericPath = Filesystem::GenericUtf8PathString(path);

    if (genericPath.starts_with(kDataPrefix)) {
        return Filesystem::PathFromUtf8(std::string_view(genericPath).substr(kDataPrefix.size()));
    }

    return path;
}

void AddCandidate(std::vector<std::filesystem::path>& candidates,
                  const std::filesystem::path& candidate) {
    for (const auto& existing : candidates) {
        if (existing == candidate) {
            return;
        }
    }

    candidates.push_back(candidate);
}

std::vector<std::filesystem::path>
BuildMeshPathCandidates(const std::filesystem::path& requestedPath) {
    std::vector<std::filesystem::path> candidates;

    if (Filesystem::IsAbsolutePath(requestedPath)) {
        AddCandidate(candidates, requestedPath);
        return candidates;
    }

    const bool hasDataPrefix = HasDataPrefix(requestedPath);
    const std::filesystem::path dataRelativePath = DataRelativePath(requestedPath);

    if (!hasDataPrefix) {
        AddCandidate(candidates, requestedPath);
    }

#ifdef LUMINUMBRA_BUILD_DATA_DIR
    AddCandidate(candidates, std::filesystem::path(LUMINUMBRA_BUILD_DATA_DIR) / dataRelativePath);
#endif

#ifdef LUMINUMBRA_SOURCE_DATA_DIR
    AddCandidate(candidates, std::filesystem::path(LUMINUMBRA_SOURCE_DATA_DIR) / dataRelativePath);
#endif

    if (hasDataPrefix) {
        AddCandidate(candidates, requestedPath);
    }

    return candidates;
}

Filesystem::ContentInput OpenMeshFile(const std::filesystem::path& requested,
                                      std::filesystem::path& resolvedPath) {
    // Capture resolution never falls back to a different build/source data tree.
    if (Filesystem::capture_content_paths().active()) {
        bool rooted_content = false;
        if (!requested.empty())
            for (const auto* tree : Filesystem::kCaptureContentTrees) {
                const std::filesystem::path content_tree(tree);
                rooted_content = rooted_content || *requested.begin() == *content_tree.begin();
            }
        resolvedPath =
            Filesystem::IsAbsolutePath(requested)
                ? requested
                : Filesystem::capture_content_paths().root() /
                      (rooted_content ? requested : std::filesystem::path("data") / requested);
        MeshFileReads().fetch_add(1, std::memory_order_relaxed);
        return Filesystem::ContentInput(resolvedPath, std::ios::binary);
    }
    for (const auto& candidate : BuildMeshPathCandidates(requested)) {
        MeshFileReads().fetch_add(1, std::memory_order_relaxed);
        Filesystem::ContentInput file(candidate, std::ios::binary);
        if (file) {
            resolvedPath = candidate;
            return file;
        }
    }

    return {};
}

bool ReadMaps(std::istream& file, std::filesystem::path path, MeshMaps& maps) {
    Authoring::LMeshMaps record;
    if (!file.read(reinterpret_cast<char*>(&record), sizeof(record)) || !record.valid())
        return false;
    if (record.generated_level) {
        const auto suffix = ".lod" + std::to_string(record.generated_level);
        if (path.extension() != ".lmesh" || path.stem().extension() != suffix)
            return false;
        auto base = path.stem().stem();
        base += ".lmesh";
        path.replace_filename(base);
    }
    StaticMaterial material;
    material.identity = Filesystem::GenericUtf8PathString(path);
    const auto open = [](const std::filesystem::path& sidecar) -> std::unique_ptr<std::istream> {
        return std::make_unique<Filesystem::ContentInput>(sidecar, std::ios::binary);
    };
    try {
        Kit::LoadTextures(material, path, record.material, {}, open, true);
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Failed to load kit maps for {}: {}",
                              Filesystem::GenericUtf8PathString(path),
                              error.what());
        return false;
    }
    maps.base = material.textures[static_cast<std::size_t>(StaticTextureRole::BaseColor)];
    maps.emission = material.textures[static_cast<std::size_t>(StaticTextureRole::Emissive)];
    const auto roles = (maps.base.texture ? Authoring::LMeshMaps::kBase : 0u) |
                       (maps.emission.texture ? Authoring::LMeshMaps::kEmissive : 0u);
    return roles == record.roles && (!maps.base.texture || !maps.emission.texture ||
                                     maps.base.source_uv_set == maps.emission.source_uv_set);
}

} // namespace

std::filesystem::path ResolveMeshKeyPath(std::string_view key,
                                         const std::filesystem::path& root_path) {
    const auto decoded = Filesystem::PathFromUtf8(key);
    return Filesystem::IsAbsolutePath(decoded) ? decoded : (root_path / decoded);
}

std::uint64_t MeshLoader::file_read_count() {
    return MeshFileReads().load(std::memory_order_relaxed);
}

std::size_t MeshPayload::upload_bytes() const {
    size_t bytes = vertices.size() * sizeof(Vertex) +
                   skinnedVertices.size() * sizeof(SkinnedVertex) +
                   morphDeltas.size() * sizeof(luminumbra::animation::MorphDelta) +
                   wind.size() * sizeof(Authoring::WindWeights) + indices.size() * sizeof(uint32_t);
    for (const auto* binding : {&maps.base, &maps.emission}) {
        if (binding->texture)
            for (const auto& mip : binding->texture->mips)
                bytes += mip.rgba8.size();
    }
    for (const auto& lod : skinLods) {
        bytes += lod.skinnedVertices.size() * sizeof(SkinnedVertex) +
                 lod.morphDeltas.size() * sizeof(luminumbra::animation::MorphDelta) +
                 lod.indices.size() * sizeof(uint32_t);
    }
    return bytes;
}

std::unique_ptr<MeshPayload> MeshLoader::Read(const std::filesystem::path& path, bool optional) {
    std::filesystem::path resolvedPath;
    Filesystem::ContentInput inFile = OpenMeshFile(path, resolvedPath);
    if (!inFile) {
        // Only absence is quiet. Probe after the failed open solely to retain
        // the previous unreadable-asset log; no subsequent read uses this path.
        std::error_code lookupError;
        const bool report = !optional || std::filesystem::exists(path, lookupError) || lookupError;
        if (report)
            LUMINUMBRA_CORE_ERROR("Failed to open mesh file: {}",
                                  Filesystem::GenericUtf8PathString(path));
        return nullptr;
    }
    const auto displayPath = Filesystem::GenericUtf8PathString(resolvedPath);

    using Authoring::LMeshHeader;
    LMeshHeader header;
    inFile.read(reinterpret_cast<char*>(&header), sizeof(LMeshHeader));
    if (!inFile) {
        LUMINUMBRA_CORE_ERROR("Failed to read mesh header: {}", displayPath);
        return nullptr;
    }
    const bool hasWind = Authoring::HasLMeshWind(header.magic);
    const bool hasGrowth = header.magic == Authoring::kLMeshGrowthMagic;
    if (!hasWind && header.magic != Authoring::kLMeshLegacyMagic &&
        header.magic != Authoring::kLMeshMagic) {
        LUMINUMBRA_CORE_ERROR("Invalid mesh file format for: {}", displayPath);
        return nullptr;
    }
    if (header.vertexCount == 0 || header.indexCount == 0) {
        LUMINUMBRA_CORE_ERROR("Mesh file has no geometry: {}", displayPath);
        return nullptr;
    }

    const auto vertexBytes = static_cast<std::uintmax_t>(header.vertexCount) * sizeof(Vertex);
    const auto indexBytes = static_cast<std::uintmax_t>(header.indexCount) * sizeof(uint32_t);
    const auto windStride = hasWind ? sizeof(Authoring::WindWeights) : 0;
    const auto windBytes = static_cast<std::uintmax_t>(header.vertexCount) * windStride;
    const auto growthBytes =
        hasGrowth ? static_cast<std::uintmax_t>(header.vertexCount) * sizeof(float) : 0;
    const auto expectedSize =
        static_cast<std::uintmax_t>(sizeof(LMeshHeader)) + vertexBytes + indexBytes + windBytes +
        growthBytes +
        (header.magic == Authoring::kLMeshMagic ? sizeof(Authoring::LMeshMaterial) : 0);

    // Measure and consume the same stream; never stat/reopen the pathname.
    const auto payloadStart = inFile.tellg();
    inFile.seekg(0, std::ios::end);
    const auto actualSize = inFile.tellg();
    inFile.seekg(payloadStart);
    std::size_t uploadBytes = 0;
    const auto maximumRead =
        static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max());
    const auto size = static_cast<std::uintmax_t>(actualSize);
    const bool has_maps =
        header.magic == Authoring::kLMeshMagic &&
        (size == expectedSize + sizeof(Authoring::LMeshMaps) ||
         size == expectedSize + sizeof(Authoring::LMeshMaps) + sizeof(Authoring::LMeshGlass));
    const auto mappedSize = expectedSize + (has_maps ? sizeof(Authoring::LMeshMaps) : 0);
    const bool has_glass = header.magic == Authoring::kLMeshMagic &&
                           size == mappedSize + sizeof(Authoring::LMeshGlass);
    if (!inFile || actualSize < 0 || (!has_glass && size != mappedSize) ||
        vertexBytes > maximumRead || indexBytes > maximumRead ||
        !mesh_upload_bytes(
            header.vertexCount, sizeof(Vertex) + windStride, header.indexCount, uploadBytes)) {
        LUMINUMBRA_CORE_ERROR("Mesh file size mismatch for: {}", displayPath);
        return nullptr;
    }

    std::vector<Vertex> vertices(header.vertexCount);
    std::vector<uint32_t> indices(header.indexCount);
    inFile.read(reinterpret_cast<char*>(vertices.data()),
                static_cast<std::streamsize>(vertexBytes));
    if (!inFile) {
        LUMINUMBRA_CORE_ERROR("Failed to read mesh vertices: {}", displayPath);
        return nullptr;
    }
    inFile.read(reinterpret_cast<char*>(indices.data()), static_cast<std::streamsize>(indexBytes));
    if (!inFile) {
        LUMINUMBRA_CORE_ERROR("Failed to read mesh indices: {}", displayPath);
        return nullptr;
    }

    auto payload = std::make_unique<MeshPayload>();
    if (hasWind) {
        payload->wind.resize(header.vertexCount);
        if (!inFile.read(reinterpret_cast<char*>(payload->wind.data()),
                         static_cast<std::streamsize>(windBytes))) {
            LUMINUMBRA_CORE_ERROR("Failed to read mesh wind: {}", displayPath);
            return nullptr;
        }
    }
    if (hasGrowth) {
        payload->growthOrder.resize(header.vertexCount);
        if (!inFile.read(reinterpret_cast<char*>(payload->growthOrder.data()),
                         static_cast<std::streamsize>(growthBytes)) ||
            !std::ranges::all_of(payload->growthOrder, Authoring::ValidGrowthOrder)) {
            LUMINUMBRA_CORE_ERROR("Invalid mesh growth order: {}", resolvedPath.string());
            return nullptr;
        }
    }
    if (!Authoring::ReadLMeshMaterial(inFile, header.magic, payload->material) ||
        (has_maps && !ReadMaps(inFile, resolvedPath, payload->maps)) ||
        (has_glass && !Authoring::ReadLMeshGlass(inFile, payload->material, payload->glass))) {
        LUMINUMBRA_CORE_ERROR("Invalid compiled mesh material: {}", displayPath);
        return nullptr;
    }
    payload->vertices = std::move(vertices);
    payload->indices = std::move(indices);
    payload->boundingSphere = {header.boundingSphere[0],
                               header.boundingSphere[1],
                               header.boundingSphere[2],
                               header.boundingSphere[3]};
    payload->resolvedPath = std::move(resolvedPath);
    return payload;
}

std::unique_ptr<MeshPayload> MeshLoader::Read(const std::string& path, bool optional) {
    return Read(Filesystem::PathFromUtf8(path), optional);
}

std::unique_ptr<MeshPayload> MeshLoader::Read(const char* path, bool optional) {
    return Read(Filesystem::PathFromUtf8(path ? path : ""), optional);
}

std::unique_ptr<Mesh> MeshLoader::Load(const std::filesystem::path& path) {
    auto payload = Read(path);
    return payload ? Adopt(*payload) : nullptr;
}

std::unique_ptr<Mesh> MeshLoader::Load(const std::string& path) {
    return Load(Filesystem::PathFromUtf8(path));
}

std::unique_ptr<Mesh> MeshLoader::Load(const char* path) {
    return Load(Filesystem::PathFromUtf8(path ? path : ""));
}

Mesh::Mesh(Rhi::SceneGeometry geometry)
    : geometry_(std::move(geometry)) {}

std::unique_ptr<Mesh> MeshLoader::CreateFromArrays(const std::vector<Vertex>& vertices,
                                                   const std::vector<uint32_t>& indices) {
    if (vertices.empty() || indices.empty())
        return std::make_unique<Mesh>(); // empty mesh (caller checks indexCount)
    std::size_t uploadBytes = 0;
    if (!mesh_upload_bytes(vertices.size(), sizeof(Vertex), indices.size(), uploadBytes))
        return nullptr;
    auto geometry = Rhi::SceneGeometry::upload(vertices, indices);
    if (!geometry.handle())
        return nullptr;
    auto mesh = std::make_unique<Mesh>(std::move(geometry));
    mesh->indexCount = static_cast<uint32_t>(indices.size());

    // Bounding sphere from the AABB centre + farthest vertex (the instanced renderer frustum-
    // culls per instance against this).
    glm::vec3 lo = vertices[0].pos, hi = vertices[0].pos;
    for (const Vertex& v : vertices) {
        lo = glm::min(lo, v.pos);
        hi = glm::max(hi, v.pos);
    }
    const glm::vec3 c = (lo + hi) * 0.5f;
    float r2 = 0.0f;
    for (const Vertex& v : vertices)
        r2 = glm::max(r2, glm::dot(v.pos - c, v.pos - c));
    mesh->boundingSphere = glm::vec4(c, std::sqrt(r2));

    return mesh;
}

std::unique_ptr<MeshPayload> MeshLoader::ReadSkinned(const std::filesystem::path& path) {
    namespace anim = luminumbra::animation;
    std::filesystem::path resolvedPath;
    {
        // Preserve the shared path-based LMS2 reader and candidate resolution.
        Filesystem::ContentInput input = OpenMeshFile(path, resolvedPath);
        if (!input) {
            LUMINUMBRA_CORE_ERROR("Failed to open skinned mesh file: {}",
                                  Filesystem::GenericUtf8PathString(path));
            return nullptr;
        }
    }
    const auto displayPath = Filesystem::GenericUtf8PathString(resolvedPath);
    anim::SkinnedMeshAsset asset;
    MeshFileReads().fetch_add(1, std::memory_order_relaxed);
    if (!anim::LoadSkinnedMeshAsset(resolvedPath, asset)) {
        LUMINUMBRA_CORE_ERROR("Invalid LMS2 skinned mesh file: {}", displayPath);
        return nullptr;
    }
    if (asset.header.vertexCount == 0 || asset.header.indexCount == 0 ||
        asset.header.jointCount == 0) {
        LUMINUMBRA_CORE_ERROR("Skinned mesh file has no geometry or skeleton: {}", displayPath);
        return nullptr;
    }

    std::size_t uploadBytes = 0;
    if (!mesh_upload_bytes(asset.vertices.size(),
                           sizeof(SkinnedVertex) +
                               asset.morphTargets.size() * sizeof(anim::MorphDelta),
                           asset.indices.size(),
                           uploadBytes)) {
        LUMINUMBRA_CORE_ERROR("Invalid LMS2 skinned mesh file: {}", displayPath);
        return nullptr;
    }
    auto payload = std::make_unique<MeshPayload>();
    payload->skinnedVertices.resize(asset.vertices.size());
    static_assert(sizeof(SkinnedVertex) == sizeof(anim::SkinnedVertexData));
    std::memcpy(payload->skinnedVertices.data(),
                asset.vertices.data(),
                asset.vertices.size() * sizeof(SkinnedVertex));
    payload->indices = std::move(asset.indices);
    payload->jointCount = asset.header.jointCount;
    payload->morph = anim::BindMorphTargets(asset.morphTargets);
    payload->morphDeltas = std::move(asset.morphDeltas);
    payload->boundingSphere = {asset.header.boundingSphere[0],
                               asset.header.boundingSphere[1],
                               asset.header.boundingSphere[2],
                               asset.header.boundingSphere[3]};
    for (auto& lod : asset.lods) {
        auto& coarse = payload->skinLods.emplace_back();
        coarse.skinnedVertices.resize(lod.vertices.size());
        std::memcpy(coarse.skinnedVertices.data(),
                    lod.vertices.data(),
                    lod.vertices.size() * sizeof(SkinnedVertex));
        coarse.indices = std::move(lod.indices);
        coarse.jointCount = static_cast<uint32_t>(lod.slots.size());
        coarse.morph = payload->morph;
        coarse.morphDeltas = std::move(lod.morphDeltas);
        coarse.jointSlots = std::move(lod.slots);
        coarse.boundingSphere = payload->boundingSphere;
        coarse.resolvedPath = resolvedPath;
    }
    payload->resolvedPath = std::move(resolvedPath);
    return payload;
}

std::unique_ptr<MeshPayload> MeshLoader::ReadSkinned(const std::string& path) {
    return ReadSkinned(Filesystem::PathFromUtf8(path));
}

std::unique_ptr<MeshPayload> MeshLoader::ReadSkinned(const char* path) {
    return ReadSkinned(Filesystem::PathFromUtf8(path ? path : ""));
}

std::unique_ptr<Mesh> MeshLoader::LoadSkinned(const std::filesystem::path& path) {
    auto payload = ReadSkinned(path);
    return payload ? Adopt(*payload) : nullptr;
}

std::unique_ptr<Mesh> MeshLoader::LoadSkinned(const std::string& path) {
    return LoadSkinned(Filesystem::PathFromUtf8(path));
}

std::unique_ptr<Mesh> MeshLoader::LoadSkinned(const char* path) {
    return LoadSkinned(Filesystem::PathFromUtf8(path ? path : ""));
}

namespace {

std::unique_ptr<Mesh> AdoptLevel(const MeshPayload& payload) {
    const bool skinned = payload.jointCount != 0;
    const auto count = skinned ? payload.skinnedVertices.size() : payload.vertices.size();
    std::size_t uploadBytes = 0;
    const bool hasWind = !payload.wind.empty();
    const auto windStride = hasWind ? sizeof(Authoring::WindWeights) : 0;
    namespace anim = luminumbra::animation;
    if (payload.morph.count > anim::kMaxSkinMorphs || (!skinned && payload.morph.count) ||
        payload.morphDeltas.size() != count * payload.morph.count) {
        return nullptr;
    }
    const auto skinStride = sizeof(SkinnedVertex) + payload.morph.count * sizeof(anim::MorphDelta);
    if (count == 0 || payload.indices.empty() ||
        (hasWind && (skinned || payload.wind.size() != count)) ||
        !mesh_upload_bytes(count,
                           skinned ? skinStride : sizeof(Vertex) + windStride,
                           payload.indices.size(),
                           uploadBytes)) {
        return nullptr;
    }
    if ((skinned && !payload.vertices.empty()) || (!skinned && !payload.skinnedVertices.empty()) ||
        payload.jointCount > luminumbra::animation::kMaxJointsPerSkeleton) {
        return nullptr;
    }
    auto geometry =
        skinned
            ? Rhi::SceneGeometry::upload(
                  payload.skinnedVertices, payload.jointCount, payload.indices, payload.morphDeltas)
            : Rhi::SceneGeometry::upload(
                  payload.vertices, payload.indices, payload.wind, &payload.maps);
    if (!geometry.handle()) {
        return nullptr;
    }
    auto mesh = std::make_unique<Mesh>(std::move(geometry));
    mesh->indexCount = static_cast<uint32_t>(payload.indices.size());
    mesh->jointCount = payload.jointCount;
    mesh->morph = payload.morph;
    mesh->jointSlots = payload.jointSlots;
    mesh->hasWind = hasWind;
    mesh->material = payload.material;
    mesh->glass = payload.glass;
    mesh->boundingSphere = payload.boundingSphere;
    const auto displayPath = Filesystem::GenericUtf8PathString(payload.resolvedPath);
    if (skinned) {
        LUMINUMBRA_CORE_INFO("Loaded skinned mesh '{}' ({} verts, {} indices, {} joints)",
                             displayPath,
                             count,
                             mesh->indexCount,
                             mesh->jointCount);
    } else {
        LUMINUMBRA_CORE_INFO(
            "Loaded mesh '{}' ({} verts, {} indices)", displayPath, count, mesh->indexCount);
    }
    return mesh;
}

} // namespace

std::unique_ptr<Mesh> MeshLoader::Adopt(const MeshPayload& payload) {
    auto mesh = AdoptLevel(payload);
    if (!mesh) {
        return nullptr;
    }
    for (const auto& lod : payload.skinLods) {
        if (!lod.skinLods.empty() || !lod.jointCount || lod.jointSlots.size() != lod.jointCount ||
            lod.jointCount > mesh->jointCount || lod.morph.count != mesh->morph.count ||
            lod.morph.signature != mesh->morph.signature ||
            lod.morph.defaults != mesh->morph.defaults) {
            return nullptr;
        }
        auto coarse = AdoptLevel(lod);
        if (!coarse) {
            return nullptr;
        }
        mesh->skinLods.push_back(std::move(coarse));
    }
    return mesh;
}
} // namespace Luminumbra::Rendering
