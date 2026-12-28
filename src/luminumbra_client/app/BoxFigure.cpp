#include "BoxFigure.h"

#include "luminumbra_common/animation/SkinnedMeshFormat.h"

#include <cstdint>
#include <fstream>
#include <vector>

#include <glm/vec2.hpp>

namespace Luminumbra::Client::App::BoxFigure {
namespace {
namespace anim = luminumbra::animation;

void AddBox(const Box& part,
            std::vector<anim::SkinnedVertexData>& vertices,
            std::vector<std::uint32_t>& indices) {
    const auto center = (part.low + part.high) * 0.5f;
    const auto half = (part.high - part.low) * 0.5f;
    for (int face = 0; face < 6; ++face) {
        const int axis = face / 2;
        const float sign = face % 2 ? -1.0f : 1.0f;
        glm::vec3 normal(0.0f), u(0.0f), v(0.0f);
        normal[axis] = sign;
        u[(axis + 1) % 3] = sign;
        v[(axis + 2) % 3] = 1.0f;
        const auto base = static_cast<std::uint32_t>(vertices.size());
        for (const auto& corner : {glm::vec2(-1, -1), {1, -1}, {1, 1}, {-1, 1}}) {
            const auto at = center + half * (normal + u * corner.x + v * corner.y);
            anim::SkinnedVertexData vertex{};
            for (int i = 0; i < 3; ++i) {
                vertex.pos[i] = at[i];
                vertex.norm[i] = normal[i];
            }
            vertex.uv[0] = corner.x * 0.5f + 0.5f;
            vertex.uv[1] = corner.y * 0.5f + 0.5f;
            vertex.joints[0] = part.joint;
            vertex.weights[0] = 255;
            vertices.push_back(vertex);
        }
        for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
            indices.push_back(base + i);
    }
}

template<class T>
void Put(std::ostream& out, const std::vector<T>& values) {
    out.write(reinterpret_cast<const char*>(values.data()),
              static_cast<std::streamsize>(values.size() * sizeof(T)));
}

} // namespace

bool Write(const std::filesystem::path& path,
           std::span<const Joint> bones,
           std::span<const Box> boxes,
           const glm::vec3& middle,
           float radius) {
    std::vector<anim::SkinnedVertexData> vertices;
    std::vector<std::uint32_t> indices;
    for (const auto& part : boxes)
        AddBox(part, vertices, indices);
    std::vector<anim::Lms2Joint> joints(bones.size());
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto& bind = bones[i];
        const auto parent =
            bind.parent < 0 ? glm::vec3(0.0f) : bones[static_cast<std::size_t>(bind.parent)].at;
        joints[i].nameHash = anim::HashJointName(bind.name);
        joints[i].parentIndex = bind.parent;
        for (int axis = 0; axis < 3; ++axis) {
            joints[i].localTranslation[axis] = bind.at[axis] - parent[axis];
            joints[i].inverseBind[12 + axis] = -bind.at[axis];
        }
    }
    anim::Lms2Header header{};
    header.vertexCount = static_cast<std::uint32_t>(vertices.size());
    header.indexCount = static_cast<std::uint32_t>(indices.size());
    header.jointCount = static_cast<std::uint32_t>(joints.size());
    for (int axis = 0; axis < 3; ++axis)
        header.boundingSphere[axis] = middle[axis];
    header.boundingSphere[3] = radius;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    Put(out, vertices);
    Put(out, indices);
    Put(out, joints);
    out.flush();
    return static_cast<bool>(out);
}

} // namespace Luminumbra::Client::App::BoxFigure
