#include "ClusterLod.h"

#include "KitLod.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <meshoptimizer.h>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
using Pixel = std::array<std::uint8_t, 4>;
using Swatch = std::array<Pixel, 2>;

auto Key(const StaticDraw* draw) {
    return std::tie(draw->key.instance_id, draw->key.node_id, draw->key.primitive_index);
}

// The terminal mip is the authored average. Library tiles have only level zero
// on the CPU, so take a fixed grid of samples from the selected layer.
double Channel(const StaticMaterial& material, std::size_t role, std::size_t channel) {
    if (const auto& tiles = material.library) {
        const auto edge = tiles->edge;
        const auto layer = role == 0 ? material.library_entry : 2 * material.library_entry + 1;
        const auto& bytes = role == 0 ? tiles->base_srgb8_alpha8 : tiles->data_rgba8;
        const auto start = static_cast<std::size_t>(layer) * edge * edge;
        unsigned sum = 0;
        for (unsigned y = 0; y < 4; ++y) {
            const double v =
                material.strip_v[0] + (static_cast<double>(y) + .5) * material.strip_v[1] / 4;
            const auto row = static_cast<std::size_t>(v * edge);
            for (unsigned x = 0; x < 4; ++x) {
                const auto pixel = start + row * edge + (2 * x + 1) * edge / 8;
                sum += bytes.at(4 * pixel + channel);
            }
        }
        return static_cast<double>(sum) / (16 * 255);
    }
    const auto& texture = material.textures[role].texture;
    if (!texture || texture->storage != StaticStorage::Rgba8 || texture->mips.empty()) {
        return 1;
    }
    return texture->mips.back().rgba8.at(channel) / 255.0;
}

std::uint8_t Quantize(double value) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 1.0) * 255));
}

Swatch PaletteEntry(const StaticDraw& draw) {
    const auto& material = *draw.material;
    const auto& base = material.textures.front().texture;
    const bool srgb = material.library || (base && base->encoding == StaticEncoding::Srgb);
    Pixel color{0, 0, 0, 255};
    for (std::size_t i = 0; i < 3; ++i) {
        double linear = Channel(material, 0, i);
        if (srgb) {
            linear = linear <= .04045 ? linear / 12.92 : std::pow((linear + .055) / 1.055, 2.4);
        }
        const double tint = i == 0 ? draw.variation.tint : i == 2 ? -draw.variation.tint : 0;
        color[i] = Quantize(linear * material.base_color[i] * (1 + tint));
    }
    return {color,
            Pixel{255,
                  Quantize(material.roughness * Channel(material, 1, 1)),
                  Quantize(material.metallic * Channel(material, 1, 2)),
                  255}};
}

std::shared_ptr<StaticMaterial> MakeMaterial(std::span<const Swatch> palette, bool twoSided) {
    auto material = std::make_shared<StaticMaterial>();
    material->double_sided = twoSided;
    for (std::size_t role = 0; role < 2; ++role) {
        auto texture = std::make_shared<StaticTexture>();
        StaticMip row{static_cast<std::uint32_t>(palette.size()), 1, {}};
        for (const auto& entry : palette) {
            row.rgba8.insert(row.rgba8.end(), entry[role].begin(), entry[role].end());
        }
        texture->identity = "hlod/palette/" + Authoring::Detail::Sha256(row.rgba8);
        // Nearest sampling at texel centres never mixes adjacent materials. Supply
        // a complete chain for the static texture upload contract.
        while (row.width > 0) {
            texture->mips.push_back(row);
            row.width /= 2;
            row.rgba8.resize(4 * row.width);
        }
        auto& binding = material->textures[role];
        binding.sampler = {33071, 33071, 9728, 9728};
        binding.texture = std::move(texture);
    }
    return material;
}

struct Builder {
    glm::dvec3 origin{};
    StaticMesh mesh;
    double deviation = 0;

    bool Append(const StaticDraw& part, float u, std::size_t target) {
        const auto& source = *part.mesh;
        const auto transform = glm::make_mat4(part.model.data());
        double rounding = 0;
        std::vector<Kit::LodVertex> vertices(source.vertices.size());
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            const auto point = glm::make_vec3(source.vertices[i].position.data());
            const auto world = glm::dvec3(transform * glm::dvec4(point, 1));
            const auto local = world - origin;
            for (int axis = 0; axis < 3; ++axis) {
                const double value = local[axis];
                if (!std::isfinite(value) || std::abs(value) > 1e6) {
                    return false;
                }
                vertices[i].pos[axis] = static_cast<float>(value);
                const auto k = static_cast<std::size_t>(axis);
                auto& bounds = mesh.bounds;
                if (mesh.vertices.empty() && i == 0) {
                    bounds.minimum[k] = bounds.maximum[k] = value;
                } else {
                    bounds.minimum[k] = std::min(bounds.minimum[k], value);
                    bounds.maximum[k] = std::max(bounds.maximum[k], value);
                }
            }
            const glm::dvec3 packed(glm::make_vec3(vertices[i].pos));
            rounding = std::max(rounding, glm::distance(local, packed));
        }
        // UV splits and hard edges no longer split the topology within a swatch.
        std::vector<unsigned int> remap(vertices.size());
        const auto unique = meshopt_generateVertexRemap(remap.data(),
                                                        source.indices.data(),
                                                        source.indices.size(),
                                                        vertices.data(),
                                                        vertices.size(),
                                                        sizeof(Kit::LodVertex));
        meshopt_remapVertexBuffer(vertices.data(),
                                  vertices.data(),
                                  vertices.size(),
                                  sizeof(Kit::LodVertex),
                                  remap.data());
        vertices.resize(unique);
        std::vector<unsigned int> welded(source.indices.size());
        meshopt_remapIndexBuffer(welded.data(), source.indices.data(), welded.size(), remap.data());
        std::vector<unsigned int> reduced(welded.size());
        reduced.resize(meshopt_simplify(reduced.data(),
                                        welded.data(),
                                        welded.size(),
                                        vertices.front().pos,
                                        vertices.size(),
                                        sizeof(Kit::LodVertex),
                                        target * 3,
                                        1.f));
        if (reduced.empty() || reduced.size() > target * 3) {
            return false;
        }
        const double error = Kit::MeasureDeviation(vertices, welded, reduced);
        if (!std::isfinite(error)) {
            return false;
        }
        deviation = std::max(deviation, error + rounding);
        const bool mirrored = glm::determinant(glm::dmat3(transform)) < 0;
        const auto point = [&](std::size_t i) {
            return glm::make_vec3(vertices[reduced[i]].pos);
        };
        for (std::size_t i = 0; i < reduced.size(); i += 3) {
            const auto a = point(i);
            const auto b = point(i + (mirrored ? 2 : 1));
            const auto c = point(i + (mirrored ? 1 : 2));
            const auto face = glm::cross(b - a, c - a);
            if (!(glm::dot(face, face) > 0)) {
                return false;
            }
            const auto n = glm::normalize(face);
            for (const auto& p : {a, b, c}) {
                mesh.indices.push_back(static_cast<std::uint32_t>(mesh.vertices.size()));
                mesh.vertices.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {u, .5f}});
            }
        }
        return true;
    }
};
} // namespace

std::vector<std::uint8_t> ClusterProxy::Bytes() const {
    std::vector<std::uint8_t> bytes{'H', 'L', 'O', 'D', 1};
    const auto write = [&](auto scalar) {
        using Bits = std::conditional_t<sizeof(scalar) == 8, std::uint64_t, std::uint32_t>;
        const auto bits = std::bit_cast<Bits>(scalar);
        for (unsigned shift = 0; shift < sizeof(bits) * 8; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>(bits >> shift));
        }
    };
    write(max_deviation_m);
    for (auto value : draw.model) {
        write(value);
    }
    for (auto value : draw.world_bounds.minimum) {
        write(value);
    }
    for (auto value : draw.world_bounds.maximum) {
        write(value);
    }
    write(static_cast<std::uint32_t>(draw.mesh->vertices.size()));
    for (const auto& vertex : draw.mesh->vertices) {
        for (auto value : vertex.position) {
            write(value);
        }
        for (auto value : vertex.normal) {
            write(value);
        }
        for (auto value : vertex.uv) {
            write(value);
        }
    }
    write(static_cast<std::uint32_t>(draw.mesh->indices.size()));
    for (auto index : draw.mesh->indices) {
        write(index);
    }
    bytes.push_back(static_cast<std::uint8_t>(draw.material->double_sided));
    for (const auto& binding : draw.material->textures) {
        if (binding.texture) {
            for (const auto& mip : binding.texture->mips) {
                write(mip.width);
                bytes.insert(bytes.end(), mip.rgba8.begin(), mip.rgba8.end());
            }
        }
    }
    return bytes;
}

std::optional<ClusterProxy> BuildClusterProxy(std::span<const StaticDraw* const> parts,
                                              std::size_t triangleBudget) {
    if (parts.size() < 2 || parts.size() > 16384 || parts.size() > triangleBudget) {
        return std::nullopt;
    }
    std::size_t total = 0;
    for (const auto* part : parts) {
        if (!part || !part->mesh || !part->material ||
            part->material->alpha_mode != StaticAlphaMode::Opaque ||
            std::ranges::any_of(part->material->emissive, [](double value) { return value > 0; }) ||
            part->material->landmark_radius > 0) {
            return std::nullopt;
        }
        const auto& mesh = *part->mesh;
        // The proxy welds positions and cannot represent a split growth seam.
        if (!mesh.growth_order.empty() || mesh.vertices.empty() || mesh.vertices.size() > 4000000 ||
            mesh.indices.empty() || mesh.indices.size() % 3 != 0 ||
            mesh.indices.size() / 3 > 4000000 - total ||
            std::ranges::max(mesh.indices) >= mesh.vertices.size()) {
            return std::nullopt;
        }
        total += mesh.indices.size() / 3;
    }
    std::vector<const StaticDraw*> sorted(parts.begin(), parts.end());
    std::ranges::sort(sorted, {}, Key);
    std::vector<Swatch> palette;
    std::vector<std::size_t> slots;
    const auto* first = sorted.front();
    for (const auto* part : sorted) {
        if (part->material->double_sided != first->material->double_sided) {
            return std::nullopt;
        }
        const auto entry = PaletteEntry(*part);
        const auto found = std::ranges::find(palette, entry);
        slots.push_back(static_cast<std::size_t>(found - palette.begin()));
        if (found == palette.end()) {
            palette.push_back(entry);
        }
    }
    Builder builder;
    builder.origin = glm::make_vec3(first->model.data() + 12);
    const auto budget = std::min({triangleBudget, total, std::size_t{4000000 / 3}});
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0 && Key(sorted[i - 1]) == Key(sorted[i])) {
            return std::nullopt;
        }
        const float u = (static_cast<float>(slots[i]) + .5f) / static_cast<float>(palette.size());
        const auto count = sorted[i]->mesh->indices.size() / 3;
        // Reserve one triangle per primitive before sharing the remainder by size.
        const auto extra = static_cast<std::uint64_t>(count - 1) * (budget - sorted.size());
        const auto target = total == sorted.size()
                                ? std::size_t{1}
                                : 1 + static_cast<std::size_t>(extra / (total - sorted.size()));
        if (!builder.Append(*sorted[i], u, target) || builder.mesh.indices.size() > budget * 3) {
            return std::nullopt;
        }
    }

    ClusterProxy proxy;
    auto& draw = proxy.draw;
    draw.key = first->key;
    draw.merged_proxy = true;
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (int axis = 0; axis < 3; ++axis) {
        const auto i = static_cast<std::size_t>(axis);
        draw.model[12 + i] = builder.origin[axis];
        draw.world_bounds.minimum[i] = builder.origin[axis] + builder.mesh.bounds.minimum[i];
        draw.world_bounds.maximum[i] = builder.origin[axis] + builder.mesh.bounds.maximum[i];
    }
    proxy.max_deviation_m = static_cast<float>(builder.deviation);
    auto mesh = std::make_shared<StaticMesh>(std::move(builder.mesh));
    auto material = MakeMaterial(palette, first->material->double_sided);
    draw.mesh = mesh;
    draw.material = material;
    mesh->identity = "hlod/" + Authoring::Detail::Sha256(proxy.Bytes());
    material->identity = mesh->identity + "/palette";
    draw.material_id = material->identity;
    return proxy;
}
} // namespace Luminumbra::Rendering
