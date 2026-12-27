#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#define CGLTF_IMPLEMENTATION
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
#include "cgltf.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#include "meshoptimizer.h" // This will now be found via the include path in CMake

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#include "ActionCompression.h"
#include "KitGlassImport.h"
#include "kit/KitFinish.h"
#include "kit/KitLibrary.h"
#include "kit/KitLod.h"
#include "kit/KitMeshCodec.h"
#include "kit/KitTextures.h"
#include "kit/MorphImport.h"
#include "luminumbra_client/rendering/TreeLod.h"
#include "luminumbra_common/animation/BodyPalette.h"
#include "luminumbra_common/animation/BodyRootPath.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "luminumbra_common/authoring/WearBake.h"
#include "luminumbra_common/core/BoundedFile.h"

using Vertex = Luminumbra::Kit::LodVertex;

namespace {

namespace anim = luminumbra::animation;
using luminumbra::animation::AnimTargetType;
using luminumbra::animation::HashJointName;
using luminumbra::animation::kMaxJointsPerSkeleton;
using luminumbra::animation::Lms2Header;
using luminumbra::animation::Lms2Joint;
using luminumbra::animation::SkinnedVertexData;
using Luminumbra::Authoring::LMeshAlphaMode;
using Luminumbra::Authoring::LMeshHeader;
using Luminumbra::Authoring::LMeshMaps;
using Luminumbra::Authoring::LMeshMaterial;
namespace GlassImport = Luminumbra::KitGlassImport;

// Use a common denominator for all four remainders. Subtracting independently
// rounded fractions would break ties (for example, weights 1, 1, 3, 4).
void QuantizeWeights(const double weights[4], double total, uint8_t out[4]) {
    int quantized[4];
    double remainders[4];
    int sum = 0;
    for (int i = 0; i < 4; ++i) {
        const double numerator = weights[i] * 255;
        quantized[i] = static_cast<int>(numerator / total);
        remainders[i] = numerator - quantized[i] * total;
        sum += quantized[i];
    }

    int deficit = 255 - sum;
    while (deficit > 0) {
        int best = 0;
        for (int i = 1; i < 4; ++i) {
            if (remainders[i] > remainders[best])
                best = i;
        }
        quantized[best] += 1;
        remainders[best] = -1.0f;
        --deficit;
    }

    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<uint8_t>(std::clamp(quantized[i], 0, 255));
    }
}

std::string JointName(const cgltf_node* node, size_t fallbackIndex) {
    if (node->name && node->name[0] != '\0')
        return node->name;
    return "joint" + std::to_string(fallbackIndex);
}

std::string OutputStem(const std::string& output_path) {
    const size_t dot = output_path.find_last_of('.');
    const size_t sep = output_path.find_last_of("/\\");
    if (dot != std::string::npos && (sep == std::string::npos || dot > sep)) {
        return output_path.substr(0, dot);
    }
    return output_path;
}

using ImportMatrix = std::array<float, 16>;
constexpr ImportMatrix kImportIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

struct StaticInstance {
    const cgltf_mesh* mesh = nullptr;
    ImportMatrix world = kImportIdentity;
    size_t nodeIndex = SIZE_MAX; // No node for a mesh-only library document.
};

bool ImportError(const char* rule, const std::string& message) {
    std::cerr << "Error [" << rule << "]: " << message << '\n';
    return false;
}

// cgltf_validate reads index data. Check storage before it forms pointers or
// computes an end offset from the supplied count and stride.
bool ValidateMeshStorage(const cgltf_data& data) {
    for (size_t i = 0; i < data.buffers_count; ++i) {
        if (!data.buffers[i].data)
            return ImportError("mesh.buffer", "Missing data for buffer " + std::to_string(i));
    }
    for (size_t i = 0; i < data.buffer_views_count; ++i) {
        const auto& view = data.buffer_views[i];
        if (!view.buffer || view.offset > view.buffer->size ||
            view.size > view.buffer->size - view.offset)
            return ImportError("mesh.buffer",
                               "Buffer view " + std::to_string(i) + " exceeds its buffer.");
    }
    for (size_t i = 0; i < data.accessors_count; ++i) {
        const auto& a = data.accessors[i];
        const auto* view = a.buffer_view;
        if (!view)
            continue; // Required mesh attributes must also have explicit storage below.
        const size_t component = cgltf_component_size(a.component_type);
        const size_t width = cgltf_calc_size(a.type, a.component_type);
        if (!component || !width || !a.count || a.stride < width || a.stride > 252 ||
            view->stride % 4 || view->offset % component || a.offset % component ||
            a.offset > view->size || width > view->size - a.offset ||
            a.count - 1 > (view->size - a.offset - width) / a.stride)
            return ImportError("mesh.accessor",
                               "Accessor " + std::to_string(i) +
                                   " has invalid buffer view bounds, alignment or stride.");
    }
    return true;
}

bool FiniteAffine(const ImportMatrix& matrix) {
    return std::all_of(matrix.begin(), matrix.end(), [](float v) { return std::isfinite(v); }) &&
           matrix[3] == 0 && matrix[7] == 0 && matrix[11] == 0 && matrix[15] == 1;
}

bool ValidateStaticLocal(const ImportMatrix& local, size_t index);

bool CollectStaticInstances(const cgltf_data* data, std::vector<StaticInstance>& instances) {
    if (data->animations_count != 0)
        return ImportError("static.animation",
                           "Bake a selected static pose before mesh conversion.");

    const cgltf_scene* scene = data->scene;
    if (!scene && data->scenes_count > 1)
        return ImportError("scene.ambiguous",
                           "Select a default scene before exporting multiple scenes.");
    if (!scene && data->scenes_count == 1)
        scene = &data->scenes[0];

    struct Pending {
        const cgltf_node* node;
        ImportMatrix parent;
    };
    std::vector<Pending> pending;
    if (scene) {
        for (size_t i = scene->nodes_count; i > 0; --i)
            pending.push_back({scene->nodes[i - 1], kImportIdentity});
    } else if (data->nodes_count) {
        for (size_t i = data->nodes_count; i > 0; --i) {
            if (!data->nodes[i - 1].parent)
                pending.push_back({&data->nodes[i - 1], kImportIdentity});
        }
    } else {
        // Preserve the legacy library path only when there are no scene nodes
        // whose placement or membership could be discarded.
        for (size_t i = 0; i < data->meshes_count; ++i)
            instances.push_back({&data->meshes[i], kImportIdentity, SIZE_MAX});
    }

    std::vector<bool> visited(data->nodes_count, false);
    while (!pending.empty()) {
        const Pending entry = pending.back();
        pending.pop_back();
        const auto* node = entry.node;
        const size_t index = static_cast<size_t>(node - data->nodes);
        if (visited[index])
            return ImportError("scene.hierarchy",
                               "Repeated or cyclic node " + std::to_string(index));
        visited[index] = true;
        if (node->has_mesh_gpu_instancing)
            return ImportError("scene.gpu_instances",
                               "Realize GPU instances on node " + std::to_string(index));
        if (node->has_matrix && (node->has_translation || node->has_rotation || node->has_scale))
            return ImportError("scene.transform",
                               "Use matrix or TRS, not both, on node " + std::to_string(index));
        if (!node->has_matrix) {
            double length = 0;
            for (const float value : node->rotation)
                length += double(value) * value;
            if (!std::isfinite(length) || std::abs(length - 1) > 1e-4)
                return ImportError("scene.rotation",
                                   "Normalize the rotation quaternion on node " +
                                       std::to_string(index));
        }
        ImportMatrix local;
        cgltf_node_transform_local(node, local.data());
        if (!ValidateStaticLocal(local, index))
            return false;
        ImportMatrix world{};
        for (size_t col = 0; col < 4; ++col) {
            for (size_t row = 0; row < 4; ++row) {
                for (size_t k = 0; k < 4; ++k)
                    world[col * 4 + row] += entry.parent[k * 4 + row] * local[col * 4 + k];
            }
        }
        if (!FiniteAffine(world))
            return ImportError("scene.transform",
                               "World transform overflows on node " + std::to_string(index));
        if (node->mesh)
            instances.push_back({node->mesh, world, index});
        for (size_t i = node->children_count; i > 0; --i)
            pending.push_back({node->children[i - 1], world});
    }
    return true;
}

class StaticTransform {
    const ImportMatrix& matrix;
    double cofactors[9]{};
    double determinant = 0;

public:
    explicit StaticTransform(const ImportMatrix& m)
        : matrix(m) {
        for (size_t col = 0; col < 3; ++col) {
            const size_t a = ((col + 1) % 3) * 4;
            const size_t b = ((col + 2) % 3) * 4;
            cofactors[col * 3] = double(m[a + 1]) * m[b + 2] - double(m[a + 2]) * m[b + 1];
            cofactors[col * 3 + 1] = double(m[a + 2]) * m[b] - double(m[a]) * m[b + 2];
            cofactors[col * 3 + 2] = double(m[a]) * m[b + 1] - double(m[a + 1]) * m[b];
        }
        determinant = m[0] * cofactors[0] + m[1] * cofactors[1] + m[2] * cofactors[2];
    }

    bool Apply(Vertex& vertex) const {
        for (const float v : vertex.pos)
            if (!std::isfinite(v))
                return false;
        for (const float v : vertex.norm)
            if (!std::isfinite(v))
                return false;
        for (const float v : vertex.uv)
            if (!std::isfinite(v))
                return false;
        double length = 0;
        for (const float v : vertex.norm)
            length += double(v) * v;
        if (length == 0)
            return false;
        // Avoid changing previously supported identity geometry's exact bytes.
        if (matrix == kImportIdentity)
            return true;
        const Vertex source = vertex;
        double normal[3]{};
        length = 0;
        for (size_t row = 0; row < 3; ++row) {
            double position = matrix[12 + row];
            for (size_t col = 0; col < 3; ++col) {
                position += double(matrix[col * 4 + row]) * source.pos[col];
                normal[row] += cofactors[col * 3 + row] * source.norm[col] / determinant;
            }
            vertex.pos[row] = static_cast<float>(position);
            if (!std::isfinite(vertex.pos[row]))
                return false;
            length += normal[row] * normal[row];
        }
        if (!std::isfinite(length) || length == 0)
            return false;
        const double inverseLength = 1 / std::sqrt(length);
        for (size_t row = 0; row < 3; ++row)
            vertex.norm[row] = static_cast<float>(normal[row] * inverseLength);
        return true;
    }

    bool IsSingular() const {
        return determinant == 0 || !std::isfinite(determinant);
    }

    bool IsMirrored() const {
        return determinant < 0;
    }
};

bool ValidateStaticLocal(const ImportMatrix& local, size_t index) {
    if (!FiniteAffine(local))
        return ImportError("scene.transform",
                           "Expected finite affine transform on node " + std::to_string(index));
    // Rounding during composition can give a singular ancestor a nonzero
    // world determinant, e.g. a zero scale between two rotations.
    if (StaticTransform(local).IsSingular())
        return ImportError("scene.singular_transform",
                           "Remove singular transform on node " + std::to_string(index));
    return true;
}

// Ordinary geometry still uses LMSH. For a kit part keep the authored factors
// separate so a scalar above one never gets clamped into core glTF RGB.
bool StaticMaterialFor(const cgltf_material* source, LMeshMaterial& result, bool kit) {
    if (!source)
        return true;
    if (source->has_emissive_strength && !kit)
        return ImportError("material.extension", "Use luminumbra_emission for kit intensity.");
    if (source->alpha_mode == cgltf_alpha_mode_blend)
        result.alpha_mode = LMeshAlphaMode::Blend;
    else if (source->alpha_mode == cgltf_alpha_mode_mask)
        result.alpha_mode = LMeshAlphaMode::Mask;

    std::copy_n(source->emissive_factor, 3, result.emissive.begin());
    const bool emits =
        result.emissive != std::array<float, 3>{} || source->emissive_texture.texture;
    result.emission_intensity = emits ? 1.f : 0.f;
    if (source->has_emissive_strength) {
        const float intensity = source->emissive_strength.emissive_strength;
        if (!(intensity >= 0.f && intensity <= 8.f) || (intensity > 0.f && !emits))
            return ImportError("material.emissive_strength",
                               "Expected emissiveStrength in [0,8] and an emission source.");
        result.emission_intensity = intensity;
        if (intensity > 0.f && result.emissive == std::array<float, 3>{})
            result.emissive.fill(1.f);
    }
    if (source->extras.data) {
        const char* p = source->extras.data;
        while (*p && std::isspace(static_cast<unsigned char>(*p)))
            ++p;
        if (*p == '{') {
            const auto extras = nlohmann::json::parse(p, nullptr, false);
            if (extras.is_discarded() || !extras.is_object())
                return ImportError("material.extras", "Invalid material extras.");
            if (extras.contains("luminumbra_emission")) {
                const auto& emission = extras.at("luminumbra_emission");
                if (!emission.is_object() || emission.size() != 1 ||
                    !emission.contains("intensity") || !emission.at("intensity").is_number())
                    return ImportError("material.emission", "Expected a single numeric intensity.");
                const double intensity = emission.at("intensity").get<double>();
                if (!(intensity >= 0 && intensity <= 8) || (intensity > 0 && !emits))
                    return ImportError("material.emission",
                                       "Expected intensity in [0,8] and an emission source.");
                result.emission_intensity = static_cast<float>(intensity);
                if (intensity > 0 && result.emissive == std::array<float, 3>{})
                    result.emissive.fill(1.f); // Texture-only kit emission.
            }
        }
    }
    if (emits || result.alpha_mode != LMeshAlphaMode::Opaque) {
        result.alpha_cutoff = source->alpha_cutoff;
        if (source->has_pbr_metallic_roughness)
            std::copy_n(
                source->pbr_metallic_roughness.base_color_factor, 4, result.base_color.begin());
    }
    return result.valid() ||
           ImportError("material.factor", "Expected finite material factors in [0,1].");
}

struct KitWind {
    bool authored = false;
    bool response = false;
};

bool IsWindTuple(const cgltf_accessor& accessor) {
    return accessor.type == cgltf_type_vec4 &&
           accessor.component_type == cgltf_component_type_r_8u && accessor.normalized &&
           !accessor.is_sparse && accessor.buffer_view;
}

bool ValidateVertexChannels(const cgltf_data& data, bool checkWind, bool grows, KitWind& wind) {
    bool missing = false;
    for (size_t i = 0; i < data.meshes_count; ++i) {
        const auto& mesh = data.meshes[i];
        for (size_t j = 0; j < mesh.primitives_count; ++j) {
            const auto& primitive = mesh.primitives[j];
            const auto* position =
                cgltf_find_accessor(&primitive, cgltf_attribute_type_position, 0);
            bool present = false;
            bool ordered = false;
            for (size_t k = 0; k < primitive.attributes_count; ++k) {
                const auto& attr = primitive.attributes[k];
                const std::string_view name(attr.name);
                if (name == "_GROWTH_ORDER") {
                    if (!grows) {
                        return ImportError("plant.order_forbidden",
                                           "_GROWTH_ORDER requires --kit --plant-manifest FILE "
                                           "and a stage with grows: true.");
                    }
                    // ReadPlant checked the pinned bytes, including JSON types and every
                    // strided sample. Check the decoded layout before copying from cgltf.
                    const auto& order = *attr.data;
                    if (ordered || !position || order.count != position->count ||
                        order.type != cgltf_type_scalar || order.normalized || order.is_sparse ||
                        !order.buffer_view || order.component_type != cgltf_component_type_r_32f) {
                        return ImportError("plant.order_format",
                                           "Supply one unnormalized FLOAT SCALAR per POSITION.");
                    }
                    ordered = true;
                    continue;
                }
                if (!checkWind) {
                    continue;
                }
                if (name == "COLOR_0" && IsWindTuple(*attr.data))
                    wind.response = true;
                if (!name.starts_with('_'))
                    continue;
                if (name != "_WIND")
                    return ImportError("attribute.custom",
                                       "Unknown kit attribute " + std::string(name));
                if (present || !position || !IsWindTuple(*attr.data) ||
                    attr.data->count != position->count)
                    return ImportError("attribute.wind",
                                       "Supply one normalized UBYTE VEC4 per vertex.");
                present = true;
            }
            if (grows && (!ordered || !present)) {
                return ImportError("plant.order_missing",
                                   "Supply _WIND and _GROWTH_ORDER on every growing primitive.");
            }
            missing |= !present;
            wind.authored |= present;
        }
    }
    if (wind.authored && (missing || data.skins_count))
        return ImportError("attribute.wind", "Supply _WIND on every primitive of a static part.");
    return true;
}

// leafLight (--leaf-light): keep COLOR_0 alpha, the share of light a leaf passes, in the normal's
// length. A length of 1 + alpha needs no new vertex stream; the renderer normalizes before
// lighting.
bool AppendStaticPrimitive(const cgltf_primitive& primitive,
                           const StaticInstance& instance,
                           size_t primitiveIndex,
                           std::vector<Vertex>& vertices,
                           std::vector<uint32_t>& indices,
                           int glassUv = -1,
                           KitWind wind = {},
                           bool emissionOnly = false,
                           bool leafLight = false) {
    const std::string owner = instance.nodeIndex == SIZE_MAX
                                  ? "mesh library"
                                  : "node " + std::to_string(instance.nodeIndex);
    const std::string location = owner + ", primitive " + std::to_string(primitiveIndex) + ": ";
    const auto fail = [&](const char* rule, const char* message) {
        return ImportError(rule, location + message);
    };
    if (primitive.type != cgltf_primitive_type_triangles)
        return fail("mesh.topology", "Export indexed triangles.");
    if (primitive.targets_count)
        return fail("mesh.morph_targets", "Bake shape keys before static mesh conversion.");
    const StaticTransform transform(instance.world);
    if (transform.IsSingular())
        return fail("scene.singular_transform", "Remove zero-scale or singular transforms.");
    const cgltf_texture_view* color = nullptr;
    int wantedUv = 0;
    if (primitive.material && primitive.material->has_pbr_metallic_roughness)
        color = &primitive.material->pbr_metallic_roughness.base_color_texture;
    if (primitive.material && emissionOnly)
        color = &primitive.material->emissive_texture;
    if (color) {
        wantedUv = color->has_transform && color->transform.has_texcoord ? color->transform.texcoord
                                                                         : color->texcoord;
    }
    if (glassUv >= 0)
        wantedUv = glassUv;
    const cgltf_accessor* weights = nullptr;
    const cgltf_accessor* order = nullptr;
    const cgltf_accessor* light = nullptr;
    const cgltf_accessor *position = nullptr, *normal = nullptr, *uv = nullptr;
    for (size_t i = 0; i < primitive.attributes_count; ++i) {
        const auto& attr = primitive.attributes[i];
        if (wind.authored && std::string_view(attr.name) == "_WIND")
            weights = attr.data;
        if (std::string_view(attr.name) == "_GROWTH_ORDER") {
            order = attr.data;
        }
        if (!wind.authored && wind.response && std::string_view(attr.name) == "COLOR_0" &&
            IsWindTuple(*attr.data))
            weights = attr.data;
        if (leafLight && std::string_view(attr.name) == "COLOR_0" && IsWindTuple(*attr.data))
            light = attr.data;
        if (attr.type == cgltf_attribute_type_position)
            position = attr.data;
        if (attr.type == cgltf_attribute_type_normal)
            normal = attr.data;
        if (attr.type == cgltf_attribute_type_texcoord && attr.index == wantedUv)
            uv = attr.data;
    }
    const auto* index = primitive.indices;
    if (!position || !normal || !uv || !index)
        return fail("mesh.attributes",
                    "Supply POSITION, NORMAL, the material's TEXCOORD set, and indices.");
    if (position->is_sparse || normal->is_sparse || uv->is_sparse || index->is_sparse)
        return fail("mesh.sparse_accessor",
                    "Expand sparse attributes and indices before conversion.");
    if (!position->buffer_view || !normal->buffer_view || !uv->buffer_view || !index->buffer_view)
        return fail("mesh.accessor", "Supply buffer views for all mesh attributes and indices.");
    if (position->type != cgltf_type_vec3 || normal->type != cgltf_type_vec3 ||
        uv->type != cgltf_type_vec2 || position->count == 0 || normal->count != position->count ||
        uv->count != position->count || (weights && weights->count != position->count))
        return fail("mesh.attributes", "Attribute types and vertex counts must agree.");
    if (leafLight && (!light || light->count != position->count))
        return fail("attribute.leaf_light",
                    "--leaf-light needs COLOR_0 as one normalized UBYTE VEC4 per vertex.");
    if (index->count == 0 || index->count % 3 != 0)
        return fail("mesh.indices", "Triangle index count must be a nonzero multiple of three.");
    const size_t offset = vertices.size();
    if (offset > UINT32_MAX || position->count > UINT32_MAX - offset ||
        indices.size() > UINT32_MAX || index->count > UINT32_MAX - indices.size())
        return fail("mesh.limit", "Geometry exceeds the 32-bit mesh format.");
    for (size_t i = 0; i < position->count; ++i) {
        Vertex vertex{};
        if (order && (!cgltf_accessor_read_float(order, i, &vertex.growthOrder, 1) ||
                      !Luminumbra::Authoring::ValidGrowthOrder(vertex.growthOrder))) {
            return fail("plant.order_range", "Expected finite _GROWTH_ORDER in [0, 1].");
        }
        if (weights) {
            const auto* bytes = cgltf_buffer_view_data(weights->buffer_view) + weights->offset +
                                i * weights->stride;
            // Rigid props use response R alone. Never interpret wetting, detail
            // or transmission as branch motion or phase.
            std::copy_n(bytes, wind.authored ? 4 : 1, vertex.wind.begin());
        }
        if (!cgltf_accessor_read_float(position, i, vertex.pos, 3) ||
            !cgltf_accessor_read_float(normal, i, vertex.norm, 3) ||
            !cgltf_accessor_read_float(uv, i, vertex.uv, 2))
            return fail("mesh.accessor", "Cannot decode a required vertex attribute.");
        if (color && color->has_transform) {
            const auto& t = color->transform;
            const float u = vertex.uv[0] * t.scale[0];
            const float v = vertex.uv[1] * t.scale[1];
            const float c = std::cos(t.rotation), s = std::sin(t.rotation);
            vertex.uv[0] = c * u - s * v + t.offset[0];
            vertex.uv[1] = s * u + c * v + t.offset[1];
        }
        if (!transform.Apply(vertex))
            return fail(
                "mesh.nonfinite",
                "Export finite attributes and nonzero normals within representable bounds.");
        if (light) {
            const auto alpha =
                (cgltf_buffer_view_data(light->buffer_view) + light->offset + i * light->stride)[3];
            const double scale =
                (1 + alpha / 255.0) / std::hypot(vertex.norm[0], vertex.norm[1], vertex.norm[2]);
            for (float& lane : vertex.norm)
                lane = static_cast<float>(lane * scale);
        }
        vertices.push_back(vertex);
    }
    for (size_t i = 0; i < index->count; i += 3) {
        uint32_t triangle[3];
        for (size_t lane = 0; lane < 3; ++lane) {
            const size_t local = cgltf_accessor_read_index(index, i + lane);
            if (local >= position->count)
                return fail("mesh.indices", "Index is outside the primitive's vertex range.");
            triangle[lane] = static_cast<uint32_t>(local + offset);
        }
        if (transform.IsMirrored())
            std::swap(triangle[1], triangle[2]);
        indices.insert(indices.end(), std::begin(triangle), std::end(triangle));
    }
    return true;
}

// cgltf decodes an absent view as zeroes and permits overlapping strides.
// Require real, aligned storage before allocating tracks or reading skin data.
bool DenseSkinAccessor(const cgltf_accessor* accessor, bool vertex = false) {
    if (!accessor || accessor->is_sparse || !accessor->buffer_view || !accessor->count)
        return false;
    const auto& view = *accessor->buffer_view;
    const size_t width = cgltf_calc_size(accessor->type, accessor->component_type);
    const size_t alignment = cgltf_component_size(accessor->component_type);
    if (!view.buffer || !view.buffer->data || view.offset > view.buffer->size ||
        view.size > view.buffer->size - view.offset || accessor->offset > view.size ||
        width > view.size - accessor->offset || !alignment || !width ||
        accessor->offset % alignment || view.offset % alignment || accessor->stride < width ||
        (vertex ? accessor->stride % 4 != 0 || accessor->stride > 252 : view.stride != 0))
        return false;
    return accessor->count - 1 <= (view.size - accessor->offset - width) / accessor->stride;
}

struct SkinMorphImport {
    const cgltf_node* node = nullptr;
    std::vector<anim::SkinMorphTarget> targets;
};

// Read JSON metadata without cgltf's numeric coercions (e.g. boolean weights).
bool ReadMorphMetadata(const cgltf_data& data,
                       const nlohmann::json& source,
                       SkinMorphImport& morph) {
    const auto& mesh = *morph.node->mesh;
    const size_t count = mesh.primitives[0].targets_count;
    if (!count || count > anim::kMaxSkinMorphs) {
        return ImportError("morph.target_count", "Supply one to four named morph targets.");
    }
    morph.targets.resize(count);
    try {
        const auto& geometry = source.at("meshes").at(static_cast<size_t>(&mesh - data.meshes));
        const auto& names = geometry.at("extras").at("targetNames");
        if (!names.is_array() || names.size() != count) {
            return ImportError("morph.name", "Supply a name for every target.");
        }
        for (const auto& target : geometry.at("primitives").at(0).at("targets")) {
            for (const auto& index : target) {
                if (!index.is_number_unsigned()) {
                    return ImportError("morph.delta", "Deltas must reference accessor indices.");
                }
            }
        }
        for (size_t i = 0; i < count; ++i) {
            const auto& name = names.at(i).get_ref<const std::string&>();
            if (!anim::ValidMorphName(name)) {
                return ImportError("morph.name", "Use 1..63 printable ASCII bytes per name.");
            }
            std::copy(name.begin(), name.end(), morph.targets[i].name.begin());
        }
        const auto& node = source.at("nodes").at(static_cast<size_t>(morph.node - data.nodes));
        if (!node.at("mesh").is_number_unsigned() || !node.at("skin").is_number_unsigned() ||
            !source.at("skins").at(0).at("inverseBindMatrices").is_number_unsigned()) {
            return ImportError("morph.instance", "Supply integer mesh, skin and bind indices.");
        }
        if (source.contains("animations")) {
            for (const auto& animation : source.at("animations")) {
                for (const auto& channel : animation.at("channels")) {
                    const auto& target = channel.at("target");
                    if (target.at("path") != "weights") {
                        continue;
                    }
                    const auto& index = channel.at("sampler");
                    if (!index.is_number_unsigned() || !target.at("node").is_number_unsigned()) {
                        return ImportError("morph.channel",
                                           "Supply integer node and sampler indices.");
                    }
                    const auto& sampler = animation.at("samplers").at(index.get<size_t>());
                    const auto mode = sampler.value("interpolation", "LINEAR");
                    if ((mode != "LINEAR" && mode != "STEP") ||
                        !sampler.at("input").is_number_unsigned() ||
                        !sampler.at("output").is_number_unsigned()) {
                        return ImportError("morph.sampler",
                                           "Use STEP or LINEAR with integer accessor indices.");
                    }
                }
            }
        }
        for (const auto* owner : {&geometry, &node}) {
            if (!owner->contains("weights")) {
                continue;
            }
            const auto& weights = owner->at("weights");
            if (!weights.is_array() || weights.size() != count) {
                return ImportError("morph.weights", "Supply one weight per target.");
            }
            for (size_t i = 0; i < count; ++i) {
                const auto& weight = weights.at(i);
                if (!weight.is_number() || weight < 0 || weight > 1) {
                    return ImportError("morph.weights", "Supply numeric weights in [0,1].");
                }
                morph.targets[i].weight = weight.get<float>();
            }
        }
    } catch (const nlohmann::json::exception&) {
        return ImportError("morph.metadata", "Invalid target or animation metadata.");
    }
    return anim::ValidMorphTargets(morph.targets) ||
           ImportError("morph.name", "Supply distinct target names.");
}

bool ReadMorphDeltas(const cgltf_primitive& primitive, bool budgeted, anim::SkinLod& lod) {
    const auto* base = cgltf_find_accessor(&primitive, cgltf_attribute_type_position, 0);
    if (!base || base->count > anim::kMorphMaxVertices || !primitive.indices ||
        primitive.indices->count > anim::kMorphMaxIndices ||
        (budgeted &&
         (base->count > primitive.indices->count || primitive.indices->count > 150000))) {
        return ImportError("morph.geometry", "Invalid or oversized indexed geometry.");
    }
    for (size_t i = 0; i < primitive.attributes_count; ++i) {
        const auto& attribute = primitive.attributes[i];
        const std::string_view name(attribute.name);
        if (name == "JOINTS_0" || name == "WEIGHTS_0") {
            continue;
        }
        if ((name != "POSITION" && name != "NORMAL" && name != "TEXCOORD_0") ||
            attribute.data->component_type != cgltf_component_type_r_32f ||
            attribute.data->normalized) {
            return ImportError("morph.base_attribute", "Use float positions, normals and UVs.");
        }
    }
    lod.morphDeltas.resize(base->count * primitive.targets_count);
    for (size_t t = 0; t < primitive.targets_count; ++t) {
        const auto& target = primitive.targets[t];
        if (target.attributes_count == 0 || target.attributes_count > 2) {
            return ImportError("morph.delta", "Supply POSITION and/or NORMAL deltas.");
        }
        for (size_t a = 0; a < target.attributes_count; ++a) {
            const auto& attr = target.attributes[a];
            const std::string_view name(attr.name);
            const auto* stream = attr.data;
            if ((name != "POSITION" && name != "NORMAL") ||
                (a && name == target.attributes[0].name) || !DenseSkinAccessor(stream, true) ||
                stream->normalized || stream->component_type != cgltf_component_type_r_32f ||
                stream->type != cgltf_type_vec3 || stream->count != base->count) {
                return ImportError("morph.delta", "Use dense float VEC3 deltas matching POSITION.");
            }
            for (size_t v = 0; v < base->count; ++v) {
                auto& delta = lod.morphDeltas[t * base->count + v];
                auto& values = name == "POSITION" ? delta.position : delta.normal;
                if (!cgltf_accessor_read_float(stream, v, values.data(), 3) ||
                    !anim::ValidMorphDelta(delta)) {
                    return ImportError("morph.delta", "Supply finite deltas.");
                }
            }
        }
    }
    return true;
}

// Each authored level owns its delta streams. The animation channel belongs to LOD0
// and drives the same named targets and effective defaults at every distance.
bool ReadMorphLevels(const cgltf_data& data,
                     const std::vector<const cgltf_node*>& selected,
                     const std::vector<size_t>& levels,
                     std::vector<anim::SkinLod>& chain,
                     SkinMorphImport& morph) {
    const auto source =
        nlohmann::json::parse(data.json, data.json + data.json_size, nullptr, false);
    if (source.is_discarded()) {
        return ImportError("morph.metadata", "Invalid GLB metadata.");
    }
    chain.resize(data.meshes_count);
    for (size_t i = 0; i < data.nodes_count; ++i) {
        const auto* node = &data.nodes[i];
        if (!node->mesh && !node->skin && !node->weights) {
            continue;
        }
        if (!node->mesh || !node->skin || node->mesh->primitives_count != 1 ||
            std::ranges::find(selected, node) == selected.end()) {
            return ImportError("morph.instance",
                               "Supply one selected skinned primitive per level.");
        }
        const auto level = levels[static_cast<size_t>(node->mesh - data.meshes)];
        if (level >= chain.size() || !chain[level].morphDeltas.empty()) {
            return ImportError("morph.instance", "Supply one instance per level starting at LOD0.");
        }
        SkinMorphImport current;
        current.node = node;
        if (!ReadMorphMetadata(data, source, current)) {
            return false;
        }
        if (!morph.targets.empty() && current.targets != morph.targets) {
            return ImportError("morph.binding",
                               "Match target names, order and defaults across levels.");
        }
        if (level == 0) {
            morph.node = node;
        }
        morph.targets = std::move(current.targets);
        if (!ReadMorphDeltas(node->mesh->primitives[0], chain.size() > 1, chain[level])) {
            return false;
        }
    }
    return morph.node || ImportError("morph.instance", "Supply a skinned LOD0 mesh.");
}

struct PreparedClip {
    std::string path;
    luminumbra::animation::AnimClipAsset asset;
};

bool PrepareAnimationClips(const cgltf_data* data,
                           const std::string& outputPath,
                           const std::vector<Lms2Joint>& joints,
                           std::vector<PreparedClip>& clips,
                           const SkinMorphImport& morph) {
    using luminumbra::animation::AnimInterpolation;
    using luminumbra::animation::AnimTrack;
    std::unordered_set<std::string> paths;
    for (size_t a = 0; a < data->animations_count; ++a) {
        const auto& source = data->animations[a];
        if (morph.node && !source.channels_count) {
            return ImportError("animation.empty", "Supply at least one animation channel.");
        }
        PreparedClip clip;
        const std::string name =
            source.name && source.name[0] ? source.name : "anim" + std::to_string(a);
        if (name.back() == '.' || name.back() == ' ' ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '_' || c == '-' || c == '.' || c == ' ';
            })) {
            return ImportError(
                "animation.name",
                "Use portable ASCII clip names without path separators or trailing dots/spaces.");
        }
        auto folded = name;
        for (char& c : folded) {
            if (c >= 'A' && c <= 'Z') {
                c += 'a' - 'A';
            }
        }
        if (!paths.insert(folded).second) {
            return ImportError("animation.name",
                               "Clip names must be distinct on case-insensitive filesystems.");
        }
        clip.path = OutputStem(outputPath) + "." + name + ".lanim";
        std::unordered_set<uint64_t> targets;
        for (size_t c = 0; c < source.channels_count; ++c) {
            const auto& channel = source.channels[c];
            if (!channel.target_node) {
                if (morph.node) {
                    return ImportError("animation.target", "Supply an animation target node.");
                }
                continue; // Optional target node, per glTF.
            }
            if (!channel.sampler) {
                return ImportError("animation.sampler",
                                   "Supply a sampler for every animation channel.");
            }
            AnimTrack track;
            auto& header = track.header;
            const bool weights = channel.target_path == cgltf_animation_path_type_weights;
            if (weights) {
                if (channel.target_node != morph.node) {
                    return ImportError("animation.target",
                                       "Weights must target the skinned morph mesh.");
                }
                const auto binding = anim::BindMorphTargets(morph.targets);
                header.jointNameHash = binding.signature;
                header.targetType = static_cast<uint32_t>(AnimTargetType::Weights);
                header.componentCount = binding.count;
                clip.asset.header.version = anim::kLanimMorphVersion;
            } else {
                header.jointNameHash = HashJointName(JointName(
                    channel.target_node, static_cast<size_t>(channel.target_node - data->nodes)));
                // Resolve by node identity as well as the name hash: an unrelated
                // same-named node must not acquire authority over this skeleton.
                bool targetFound = false;
                for (const auto& joint : joints) {
                    if (joint.nameHash != header.jointNameHash) {
                        continue;
                    }
                    for (size_t n = 0; n < data->nodes_count; ++n) {
                        const auto* node = &data->nodes[n];
                        if (node != channel.target_node &&
                            HashJointName(JointName(node, n)) == header.jointNameHash) {
                            return ImportError(
                                "animation.target",
                                "Animation target names must resolve to one source node.");
                        }
                    }
                    targetFound = true;
                }
                if (!targetFound) {
                    return ImportError(
                        "animation.target",
                        "Export clips targeting this skin's joints and ancestors only.");
                }
                switch (channel.target_path) {
                    case cgltf_animation_path_type_translation:
                        header.targetType = static_cast<uint32_t>(AnimTargetType::Translation);
                        header.componentCount = 3;
                        break;
                    case cgltf_animation_path_type_rotation:
                        header.targetType = static_cast<uint32_t>(AnimTargetType::Rotation);
                        header.componentCount = 4;
                        break;
                    case cgltf_animation_path_type_scale:
                        header.targetType = static_cast<uint32_t>(AnimTargetType::Scale);
                        header.componentCount = 3;
                        break;
                    default:
                        return ImportError("animation.target",
                                           "Unsupported animation target path.");
                }
            }
            if (!targets.insert((uint64_t(header.jointNameHash) << 32) | header.targetType)
                     .second) {
                return ImportError("animation.duplicate_track",
                                   "Use one channel per joint property in a clip.");
            }
            switch (channel.sampler->interpolation) {
                case cgltf_interpolation_type_linear:
                    track.interpolation = AnimInterpolation::Linear;
                    break;
                case cgltf_interpolation_type_step:
                    track.interpolation = AnimInterpolation::Step;
                    break;
                case cgltf_interpolation_type_cubic_spline:
                    track.interpolation = AnimInterpolation::CubicSpline;
                    break;
                default:
                    return ImportError("animation.interpolation",
                                       "Use LINEAR, STEP or CUBICSPLINE interpolation.");
            }
            if (weights && track.interpolation == AnimInterpolation::CubicSpline) {
                return ImportError("morph.sampler", "Use STEP or LINEAR for weights.");
            }
            const auto* input = channel.sampler->input;
            const auto* output = channel.sampler->output;
            const size_t factor = track.interpolation == AnimInterpolation::CubicSpline ? 3 : 1;
            const auto shape = weights                      ? cgltf_type_scalar
                               : header.componentCount == 4 ? cgltf_type_vec4
                                                            : cgltf_type_vec3;
            const size_t lanes = weights ? 1 : header.componentCount;
            if (!DenseSkinAccessor(input) || !DenseSkinAccessor(output) ||
                input->count > UINT32_MAX || input->type != cgltf_type_scalar ||
                input->component_type != cgltf_component_type_r_32f || input->normalized ||
                output->type != shape || output->component_type != cgltf_component_type_r_32f ||
                output->normalized ||
                output->count != input->count * factor * (weights ? header.componentCount : 1u)) {
                return ImportError("animation.accessor",
                                   "Supply dense float keys with matching time/value counts.");
            }
            header.keyCount = static_cast<uint32_t>(input->count);
            track.times.resize(input->count);
            track.values.resize(output->count * lanes);
            for (size_t k = 0; k < input->count; ++k) {
                if (!cgltf_accessor_read_float(input, k, &track.times[k], 1)) {
                    return ImportError("animation.accessor", "Cannot read animation times.");
                }
                clip.asset.header.duration = std::max(clip.asset.header.duration, track.times[k]);
            }
            for (size_t k = 0; k < output->count; ++k) {
                if (!cgltf_accessor_read_float(output, k, &track.values[k * lanes], lanes)) {
                    return ImportError("animation.accessor", "Cannot read animation values.");
                }
            }
            if (!anim::ValidateAnimTrack(track, clip.asset.header.duration)) {
                if (weights) {
                    return ImportError("morph.weights",
                                       "Use weights in [0,1] and increasing times.");
                }
                return ImportError("animation.keys",
                                   "Use finite values, unit rotations and strictly increasing "
                                   "nonnegative key times.");
            }
            clip.asset.tracks.push_back(std::move(track));
        }
        if (clip.asset.tracks.empty()) {
            continue;
        }
        if (clip.asset.tracks.size() > UINT32_MAX) {
            return ImportError("animation.limit", "Too many animation tracks.");
        }
        clip.asset.header.trackCount = static_cast<uint32_t>(clip.asset.tracks.size());
        clips.push_back(std::move(clip));
    }
    return true;
}

// LANM v2/v3 bytes exactly as written beside the mesh.
std::string EncodeAnimClip(const luminumbra::animation::AnimClipAsset& asset) {
    std::string bytes;
    const auto append = [&](const void* data, size_t size) {
        bytes.append(static_cast<const char*>(data), size);
    };
    append(&asset.header, sizeof(asset.header));
    for (const auto& track : asset.tracks) {
        const luminumbra::animation::LanimTrackHeaderV2 header{
            track.header, static_cast<uint32_t>(track.interpolation)};
        append(&header, sizeof(header));
        append(track.times.data(), track.times.size() * sizeof(float));
        append(track.values.data(), track.values.size() * sizeof(float));
    }
    return bytes;
}

bool WriteAnimationClips(const std::vector<PreparedClip>& clips) {
    for (const auto& clip : clips) {
        std::ofstream output(clip.path, std::ios::binary);
        if (!output)
            return ImportError("animation.write", "Cannot open " + clip.path);
        const std::string bytes = EncodeAnimClip(clip.asset);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.close();
        if (!output)
            return ImportError("animation.write", "Cannot finish " + clip.path);
        std::cout << "  - Animation clip -> '" << clip.path << "' (" << clip.asset.header.trackCount
                  << " tracks, " << clip.asset.header.duration << "s)\n";
    }
    return true;
}

// A compiled LMS2 contains one skin and all of its transform ancestors.
// Other skins must be exported separately rather than sharing the wrong palette.
bool SelectedSceneNodes(const cgltf_data* data, std::vector<const cgltf_node*>& nodes) {
    const cgltf_scene* scene = data->scene;
    if (!scene && data->scenes_count > 1)
        return ImportError("scene.ambiguous", "Select a default scene before conversion.");
    if (!scene && data->scenes_count == 1)
        scene = data->scenes;
    std::vector<const cgltf_node*> pending;
    if (scene) {
        for (size_t i = scene->nodes_count; i > 0; --i)
            pending.push_back(scene->nodes[i - 1]);
    } else {
        for (size_t i = data->nodes_count; i > 0; --i)
            if (!data->nodes[i - 1].parent)
                pending.push_back(&data->nodes[i - 1]);
    }
    std::vector<bool> visited(data->nodes_count, false);
    while (!pending.empty()) {
        const auto* node = pending.back();
        pending.pop_back();
        const size_t index = static_cast<size_t>(node - data->nodes);
        if (visited[index])
            return ImportError("scene.hierarchy", "A scene node is referenced more than once.");
        visited[index] = true;
        nodes.push_back(node);
        for (size_t i = node->children_count; i > 0; --i)
            pending.push_back(node->children[i - 1]);
    }
    return true;
}

bool JointLocalPose(const cgltf_node* node, Lms2Joint& joint) {
    ImportMatrix matrix;
    cgltf_node_transform_local(node, matrix.data());
    if (!FiniteAffine(matrix) || StaticTransform(matrix).IsSingular() ||
        (node->has_matrix && (node->has_translation || node->has_rotation || node->has_scale)))
        return ImportError("skin.transform", "Joint transforms must be finite, nonsingular TRS.");
    if (!node->has_matrix) {
        double length = 0;
        for (const float value : node->rotation)
            length += double(value) * value;
        if (std::abs(length - 1) > 1e-4)
            return ImportError("skin.rotation", "Normalize the joint's rotation quaternion.");
        std::copy_n(node->translation, 3, joint.localTranslation);
        std::copy_n(node->rotation, 4, joint.localRotation);
        std::copy_n(node->scale, 3, joint.localScale);
        return true;
    }

    double rotation[3][3]; // [column][row]
    for (size_t col = 0; col < 3; ++col) {
        double length = 0;
        for (size_t row = 0; row < 3; ++row)
            length += double(matrix[col * 4 + row]) * matrix[col * 4 + row];
        const double scale =
            std::sqrt(length) * (col == 0 && StaticTransform(matrix).IsMirrored() ? -1 : 1);
        joint.localScale[col] = static_cast<float>(scale);
        for (size_t row = 0; row < 3; ++row)
            rotation[col][row] = matrix[col * 4 + row] / scale;
    }
    for (size_t a = 0; a < 3; ++a) {
        for (size_t b = a + 1; b < 3; ++b) {
            double dot = 0;
            for (size_t row = 0; row < 3; ++row)
                dot += rotation[a][row] * rotation[b][row];
            if (std::abs(dot) > 1e-5)
                return ImportError("skin.shear", "Bake joint shear into a TRS rig before export.");
        }
    }
    double q[4]{};
    const double trace = rotation[0][0] + rotation[1][1] + rotation[2][2];
    if (trace > 0) {
        const double s = 2 * std::sqrt(trace + 1);
        q[3] = s / 4;
        q[0] = (rotation[1][2] - rotation[2][1]) / s;
        q[1] = (rotation[2][0] - rotation[0][2]) / s;
        q[2] = (rotation[0][1] - rotation[1][0]) / s;
    } else {
        size_t a = 0;
        if (rotation[1][1] > rotation[a][a])
            a = 1;
        if (rotation[2][2] > rotation[a][a])
            a = 2;
        const size_t b = (a + 1) % 3, c = (a + 2) % 3;
        const double s = 2 * std::sqrt(1 + rotation[a][a] - rotation[b][b] - rotation[c][c]);
        q[a] = s / 4;
        q[b] = (rotation[a][b] + rotation[b][a]) / s;
        q[c] = (rotation[a][c] + rotation[c][a]) / s;
        q[3] = (rotation[b][c] - rotation[c][b]) / s;
    }
    double length = 0;
    for (const double value : q)
        length += value * value;
    const double norm = (q[3] < 0 ? -1 : 1) / std::sqrt(length);
    for (size_t i = 0; i < 4; ++i) {
        joint.localRotation[i] = static_cast<float>(q[i] * norm);
        if (joint.localRotation[i] == 0)
            joint.localRotation[i] = 0; // Canonical positive zero.
    }
    std::copy_n(matrix.data() + 12, 3, joint.localTranslation);
    return true;
}

bool ImportSkeleton(const cgltf_data* data,
                    const cgltf_skin* skin,
                    const std::vector<const cgltf_node*>& selected,
                    std::vector<Lms2Joint>& joints,
                    std::vector<uint8_t>& remap,
                    std::vector<ImportMatrix>& bindPalette,
                    std::vector<std::string>& jointNames) {
    if (skin->joints_count == 0 || skin->joints_count > kMaxJointsPerSkeleton)
        return ImportError("skin.limit", "Export between 1 and 256 joints per skin.");
    const auto* inverse = skin->inverse_bind_matrices;
    if (!DenseSkinAccessor(inverse) || inverse->type != cgltf_type_mat4 ||
        inverse->component_type != cgltf_component_type_r_32f || inverse->normalized ||
        inverse->count != skin->joints_count)
        return ImportError(
            "skin.inverse_bind",
            "Supply a dense, non-normalized float MAT4 inverse bind for every joint.");
    std::unordered_map<const cgltf_node*, size_t> original;
    for (size_t j = 0; j < skin->joints_count; ++j)
        if (!original.emplace(skin->joints[j], j).second)
            return ImportError("skin.duplicate_joint",
                               "Each skin joint must refer to a distinct node.");
    std::vector<const cgltf_node*> ordered;
    std::unordered_map<const cgltf_node*, int32_t> index;
    std::unordered_map<uint32_t, const cgltf_node*> names;
    const cgltf_node* commonRoot = nullptr;
    for (size_t j = 0; j < skin->joints_count; ++j) {
        std::vector<const cgltf_node*> chain;
        const auto* root = skin->joints[j];
        bool includesSkeleton = !skin->skeleton;
        while (root->parent) {
            includesSkeleton |= root == skin->skeleton;
            root = root->parent;
        }
        if (!includesSkeleton && root != skin->skeleton)
            return ImportError("skin.hierarchy", "The declared skeleton must contain every joint.");
        if (commonRoot && commonRoot != root)
            return ImportError("skin.hierarchy", "Skin joints must share a scene root.");
        commonRoot = root;
        for (const auto* node = skin->joints[j]; node && !index.contains(node);
             node = node->parent) {
            if (std::find(selected.begin(), selected.end(), node) == selected.end())
                return ImportError("skin.scene",
                                   "All joint ancestors must belong to the selected scene.");
            chain.push_back(node);
        }
        while (!chain.empty()) {
            const auto* node = chain.back();
            chain.pop_back();
            if (ordered.size() == kMaxJointsPerSkeleton)
                return ImportError("skin.limit",
                                   "Joint ancestors exceed the 256-transform palette.");
            Lms2Joint joint;
            joint.nameHash =
                HashJointName(JointName(node, static_cast<size_t>(node - data->nodes)));
            if (!names.emplace(joint.nameHash, node).second)
                return ImportError("skin.joint_identity",
                                   "Use distinct joint/ancestor names without hash collisions.");
            if (node->parent)
                joint.parentIndex = index.at(node->parent);
            if (!JointLocalPose(node, joint))
                return false;
            const auto source = original.find(node);
            if (source != original.end()) {
                if (!cgltf_accessor_read_float(inverse, source->second, joint.inverseBind, 16) ||
                    !luminumbra::animation::ValidInverseBind(joint.inverseBind))
                    return ImportError("skin.inverse_bind",
                                       "Inverse binds must be finite, affine and nonsingular.");
            }
            ImportMatrix global;
            cgltf_node_transform_world(node, global.data());
            ImportMatrix palette{};
            for (size_t col = 0; col < 4; ++col)
                for (size_t row = 0; row < 4; ++row)
                    for (size_t k = 0; k < 4; ++k)
                        palette[col * 4 + row] +=
                            global[k * 4 + row] * joint.inverseBind[col * 4 + k];
            if (!FiniteAffine(palette))
                return ImportError("skin.bounds", "The joint bind palette overflows.");
            index.emplace(node, static_cast<int32_t>(ordered.size()));
            ordered.push_back(node);
            jointNames.push_back(JointName(node, static_cast<size_t>(node - data->nodes)));
            joints.push_back(joint);
            bindPalette.push_back(palette);
        }
    }
    remap.resize(skin->joints_count);
    for (size_t j = 0; j < skin->joints_count; ++j)
        remap[j] = static_cast<uint8_t>(index.at(skin->joints[j]));
    return true;
}

// ----------------------------------------------------------------------------
// Body rig generation (opt-in).
//
// A sibling "<input stem>.body_rig_source.json" binds semantic roles to joints by full source
// path. The import then compiles the companion before anything is written, stages the mesh, the
// clips, the companion and a manifest, verifies the staged generation as a runtime would load it,
// and only then publishes it with the manifest last. Any failure leaves the previous complete
// generation in place. Without the sibling file the import is unchanged.
// ----------------------------------------------------------------------------

struct RigImport {
    bool enabled = false;
    std::string sourceSha256;
    luminumbra::body::RigCompanion companion;
    std::vector<luminumbra::body::RootPathSourceEntry> rootPaths;
};

constexpr uintmax_t kMaxRigSourceBytes = 4u << 20;

bool ReadWholeFile(const std::filesystem::path& path,
                   std::string& out,
                   uintmax_t limit = 512u << 20) {
    return Luminumbra::Filesystem::ReadBoundedFile(path, limit, out);
}

bool PrepareRigImport(const std::string& input_path,
                      const std::vector<std::string>& jointNames,
                      const std::vector<Lms2Joint>& joints,
                      RigImport& rig) {
    const std::filesystem::path source = OutputStem(input_path) + ".body_rig_source.json";
    std::error_code ec;
    if (std::filesystem::exists(OutputStem(input_path) + ".body_root_source.json", ec) || ec)
        return ImportError("root.source",
                           "Move root_paths into the rig source and remove the old sidecar.");
    if (!std::filesystem::exists(source, ec))
        return !ec || ImportError("rig.source", "Cannot inspect the rig source.");
    std::string text;
    if (!ReadWholeFile(source, text, kMaxRigSourceBytes))
        return ImportError("rig.source", "The rig source cannot be read or exceeds 4 MiB.");
    std::vector<std::string> paths;
    for (size_t i = 0; i < jointNames.size(); ++i) {
        if (jointNames[i].find('/') != std::string::npos)
            return ImportError("rig.path", "Rig joint names cannot contain '/'.");
        paths.push_back(joints[i].parentIndex >= 0
                            ? paths[static_cast<size_t>(joints[i].parentIndex)] + "/" +
                                  jointNames[i]
                            : jointNames[i]);
    }
    luminumbra::body::RigError error;
    if (!luminumbra::body::CompileRigCompanion(
            text, paths, joints, rig.companion, error, &rig.rootPaths))
        return ImportError(error.rule.c_str(), error.message);
    rig.sourceSha256 = luminumbra::body::Sha256Hex(text);
    rig.enabled = true;
    return true;
}

// ----------------------------------------------------------------------------
// Root-led action paths
//
// The rig source names root-led actions in root_paths with reviewed integer knots and, when a
// clip carries the motion, the clip name. The knots are the authority: a named clip must follow
// them within one millimetre and one yaw unit at every tick, its root translation and yaw are then
// removed from the visual track, and the stripped clip must show no residual root motion. Each path
// is baked to "<output stem>.root_path_<id>.json" bound to the stripped clip and the companion
// authority digest, and published inside the rig generation before its manifest.
// ----------------------------------------------------------------------------

struct StagedRootPath {
    luminumbra::body::RootPathSourceEntry definition;
    std::string name;
    std::string bytes;
};

bool PrepareRootPaths(const std::string& output_path,
                      const RigImport& rig,
                      const std::vector<Lms2Joint>& joints,
                      std::vector<PreparedClip>& clips,
                      std::vector<StagedRootPath>& baked) {
    namespace body = luminumbra::body;
    if (rig.rootPaths.empty())
        return true;
    body::RootPathError error;
    const auto& bindings = rig.companion.visual->bindings;
    const auto root =
        std::find_if(bindings.begin(), bindings.end(), [](const auto& b) { return b.role == 0; });
    if (root == bindings.end())
        return ImportError("root.joint", "The rig root role binds no joint.");
    const std::string stem = std::filesystem::path(OutputStem(output_path)).filename().string();
    for (const auto& entry : rig.rootPaths) {
        body::BakedRootPath out;
        out.authoritySha256 = rig.companion.authoritySha256;
        if (!body::RootPathFromKnots(entry.actionPath, entry.loop, entry.knots, out.path, error))
            return ImportError(error.rule.c_str(), error.message);
        StagedRootPath staged;
        staged.definition = entry;
        staged.name = stem + ".root_path_" + std::to_string(entry.actionPath) + ".json";
        if (!entry.clip.empty()) {
            const std::string clipPath = OutputStem(output_path) + "." + entry.clip + ".lanim";
            const auto clip = std::find_if(
                clips.begin(), clips.end(), [&](const auto& c) { return c.path == clipPath; });
            if (clip == clips.end())
                return ImportError("root.clip",
                                   "Root path " + std::to_string(entry.actionPath) +
                                       " names clip '" + entry.clip + "', which is not imported.");
            body::RootPath extracted;
            if (!body::ExtractRootPath(
                    clip->asset, joints, root->joint, entry.loop, extracted, error) ||
                !body::CompareRootPaths(out.path, extracted, body::kRootParityTolerance, error) ||
                !body::StripRootMotion(clip->asset, joints, root->joint, error))
                return ImportError(error.rule.c_str(), entry.clip + ": " + error.message);
            body::RootPath residual;
            if (!body::ExtractRootPath(
                    clip->asset, joints, root->joint, entry.loop, residual, error))
                return ImportError(error.rule.c_str(), entry.clip + ": " + error.message);
            if (std::any_of(residual.steps.begin(), residual.steps.end(), [](const auto& s) {
                    return s != body::RootStep{};
                }))
                return ImportError("root.residual",
                                   entry.clip +
                                       ": root motion remains after stripping; key the root "
                                       "rotation more densely.");
            out.clip = entry.clip;
            out.clipSha256 = body::Sha256Hex(EncodeAnimClip(clip->asset));
        }
        staged.bytes = body::EncodeBakedRootPath(out);
        baked.push_back(std::move(staged));
    }
    return true;
}

std::string ActionClipName(const PreparedClip& clip, const std::string& stem) {
    const auto file = std::filesystem::path(clip.path).filename().string();
    return file.substr(stem.size() + 1, file.size() - stem.size() - 7);
}

anim::ActionSet StageActions(const std::string& text,
                             const std::string& stem,
                             const RigImport& rig,
                             const anim::Skeleton& skeleton,
                             std::vector<PreparedClip>& clips,
                             std::vector<anim::AnimationClip>& movements) {
    std::vector<anim::NamedActionSource> sources;
    for (const auto& clip : clips) {
        sources.push_back({ActionClipName(clip, stem), &clip.asset});
    }
    auto actions = anim::ReadActionSet(text, {}, rig.companion, skeleton, sources);
    constexpr auto bases = std::to_array<std::string_view>(
        {"idle", "walk", "jog", "run", "crouch", "crouch_walk", "crawl", "grip", "wall_pull"});
    for (const auto& source : sources) {
        if (std::ranges::find(bases, source.name) != bases.end()) {
            movements.push_back(anim::BuildClip(*source.asset));
            anim::BindClip(skeleton, movements.back());
        }
    }
    for (auto& clip : clips) {
        const auto name = ActionClipName(clip, stem);
        // A baked root path already pins its stripped LANM bytes.
        if (std::ranges::find(rig.rootPaths, name, &luminumbra::body::RootPathSourceEntry::clip) ==
            rig.rootPaths.end()) {
            Luminumbra::Authoring::ReduceActionKeys(skeleton, actions, name, clip.asset, movements);
        }
    }
    return actions;
}

void VerifyActions(const anim::ActionSet& actions,
                   const std::filesystem::path& stage,
                   const std::string& stem,
                   const anim::Skeleton& skeleton,
                   std::span<const anim::AnimationClip> movements) {
    for (const auto& row : actions.clips) {
        anim::AnimClipAsset readback;
        const auto path = stage / (stem + "." + row.name + ".lanim");
        if (!anim::LoadAnimClipAsset(path, readback, skeleton.joints.size())) {
            throw std::invalid_argument("cannot read staged action: " + row.name);
        }
        auto decoded = anim::BuildClip(readback);
        anim::BindClip(skeleton, decoded);
        if (!Luminumbra::Authoring::ActionAccuracy(
                skeleton, row, decoded, anim::kMaxActionModelScale, movements)) {
            throw std::invalid_argument("action readback exceeds tolerance: " + row.name);
        }
    }
}

template<typename WriteMesh>
bool PublishRigGeneration(const std::string& input_path,
                          const std::string& output_path,
                          const RigImport& rig,
                          const std::vector<PreparedClip>& clips,
                          const std::vector<StagedRootPath>& rootPaths,
                          const std::string& actionText,
                          const std::vector<Lms2Joint>& joints,
                          const WriteMesh& writeMesh) {
    namespace fs = std::filesystem;
    using luminumbra::body::RigGenerationFile;
    const fs::path outPath(output_path);
    const fs::path dir = outPath.has_parent_path() ? outPath.parent_path() : fs::path(".");
    const std::string stem = fs::path(OutputStem(output_path)).filename().string();
    const fs::path stage = dir / (".rig_stage_" + stem);
    std::error_code ec;
    fs::remove_all(stage, ec);
    fs::create_directories(stage, ec);
    if (ec)
        return ImportError("generation.stage", "Cannot create the staging directory.");
    const auto fail = [&](const char* rule, const std::string& message) {
        std::error_code ignore;
        fs::remove_all(stage, ignore);
        return ImportError(rule, message);
    };

    const auto describe = [&](const std::string& name, RigGenerationFile& file) {
        std::string bytes;
        if (!ReadWholeFile(stage / name, bytes))
            return false;
        file = {name, bytes.size(), luminumbra::body::Sha256Hex(bytes)};
        return true;
    };

    std::vector<std::string> names;
    const std::string meshName = outPath.filename().string();
    if (!writeMesh((stage / meshName).string()))
        return fail("generation.write", "Cannot stage the mesh.");
    names.push_back(meshName);
    std::vector<PreparedClip> staged = clips;
    anim::ActionSet actions;
    std::vector<anim::AnimationClip> movements;
    anim::Skeleton skeleton;
    if (!actionText.empty()) {
        anim::SkinnedMeshAsset binding;
        binding.joints = joints;
        skeleton = anim::BuildSkeleton(binding);
        try {
            actions = StageActions(actionText, stem, rig, skeleton, staged, movements);
        } catch (const std::exception& e) {
            return fail("action.source", e.what());
        }
    }
    for (auto& clip : staged) {
        const std::string name = fs::path(clip.path).filename().string();
        clip.path = (stage / name).string();
        names.push_back(name);
    }
    if (!WriteAnimationClips(staged))
        return fail("generation.write", "Cannot stage the animation clips.");
    const std::string companionName = stem + ".body_rig.json";
    const std::string manifestName = stem + ".body_rig.manifest.json";
    {
        std::ofstream out(stage / companionName, std::ios::binary);
        out.write(rig.companion.bytes.data(),
                  static_cast<std::streamsize>(rig.companion.bytes.size()));
        out.close();
        if (!out)
            return fail("generation.write", "Cannot stage the companion.");
    }
    names.push_back(companionName);
    std::vector<luminumbra::body::RigRootFile> rootFiles;
    for (const auto& path : rootPaths) {
        std::ofstream out(stage / path.name, std::ios::binary);
        out.write(path.bytes.data(), static_cast<std::streamsize>(path.bytes.size()));
        out.close();
        if (!out)
            return fail("generation.write", "Cannot stage " + path.name);
        rootFiles.push_back(
            {path.definition,
             {path.name, path.bytes.size(), luminumbra::body::Sha256Hex(path.bytes)}});
        names.push_back(path.name);
    }

    RigGenerationFile meshFile;
    RigGenerationFile companionFile;
    std::vector<RigGenerationFile> clipFiles;
    if (!describe(meshName, meshFile) || !describe(companionName, companionFile))
        return fail("generation.write", "Cannot read back the staged files.");
    for (size_t i = 0; i < staged.size(); ++i) {
        RigGenerationFile file;
        if (!describe(fs::path(staged[i].path).filename().string(), file))
            return fail("generation.write", "Cannot read back the staged files.");
        clipFiles.push_back(file);
    }
    std::string inputBytes;
    if (!ReadWholeFile(input_path, inputBytes))
        return fail("generation.write", "Cannot read the source asset.");
    const std::string manifest =
        luminumbra::body::BuildRigManifest(meshFile,
                                           clipFiles,
                                           companionFile,
                                           rig.companion,
                                           luminumbra::body::Sha256Hex(inputBytes),
                                           rig.sourceSha256,
                                           rootFiles);
    {
        std::ofstream out(stage / manifestName, std::ios::binary);
        out.write(manifest.data(), static_cast<std::streamsize>(manifest.size()));
        out.close();
        if (!out)
            return fail("generation.write", "Cannot stage the manifest.");
    }
    if (!actions.clips.empty()) {
        try {
            VerifyActions(actions, stage, stem, skeleton, movements);
            auto document = nlohmann::json::parse(actionText);
            document["manifest_sha256"] = luminumbra::body::Sha256Hex(manifest);
            const auto bytes = document.dump();
            if (bytes.size() > kMaxRigSourceBytes) {
                return fail("action.write", "Compiled action set exceeds 4 MiB.");
            }
            const auto name = stem + ".actions.json";
            std::ofstream out(stage / name, std::ios::binary);
            out << bytes;
            out.close();
            if (!out) {
                return fail("action.write", "Cannot stage the action set.");
            }
            names.push_back(name);
        } catch (const std::exception& e) {
            return fail("action.readback", e.what());
        }
    }
    names.push_back(manifestName);

    luminumbra::body::RigGeneration verified;
    luminumbra::body::RigError error;
    if (!luminumbra::body::VerifyRigGeneration(stage / manifestName, verified, error))
        return fail(error.rule.c_str(), error.message);
    struct Moved {
        fs::path dest;
        fs::path prev;
        bool hadPrevious = false;
    };
    std::vector<Moved> moved;
    const auto rollback = [&]() {
        std::error_code ignore;
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            fs::remove(it->dest, ignore);
            if (it->hadPrevious)
                fs::rename(it->prev, it->dest, ignore);
        }
        fs::remove_all(stage, ignore);
    };
    for (const auto& name : names) {
        Moved entry;
        entry.dest = dir / name;
        entry.prev = dir / (name + ".prev");
        entry.hadPrevious = fs::exists(entry.dest, ec);
        if (entry.hadPrevious) {
            fs::remove(entry.prev, ec);
            fs::rename(entry.dest, entry.prev, ec);
            if (ec) {
                rollback();
                return ImportError("generation.publish", "Cannot back up " + name);
            }
        }
        moved.push_back(entry);
        fs::rename(stage / name, entry.dest, ec);
        if (ec) {
            rollback();
            return ImportError("generation.publish", "Cannot publish " + name);
        }
    }
    for (const auto& entry : moved)
        if (entry.hadPrevious)
            fs::remove(entry.prev, ec);
    fs::remove_all(stage, ec);
    std::cout << "  - Rig companion -> '" << (dir / companionName).string() << "'\n";
    std::cout << "  - Rig manifest -> '" << (dir / manifestName).string() << "'\n";
    return true;
}

struct InfluenceSet {
    const cgltf_accessor* joints = nullptr;
    const cgltf_accessor* weights = nullptr;
};

bool CollectInfluences(const cgltf_primitive& primitive, std::vector<InfluenceSet>& sets) {
    for (size_t a = 0; a < primitive.attributes_count; ++a) {
        const auto& attribute = primitive.attributes[a];
        const bool joints = attribute.type == cgltf_attribute_type_joints;
        if (!joints && attribute.type != cgltf_attribute_type_weights)
            continue;
        // cgltf parses the suffix with atoi. Require a canonical semantic and
        // bound storage by the number of attributes, never an unchecked suffix.
        const auto index = static_cast<size_t>(attribute.index);
        if (index >= primitive.attributes_count ||
            (joints ? "JOINTS_" : "WEIGHTS_") + std::to_string(index) != attribute.name)
            return ImportError("skin.influences", "Use consecutive skin sets starting at zero.");
        if (sets.size() <= index)
            sets.resize(index + 1);
        auto& slot = joints ? sets[index].joints : sets[index].weights;
        if (slot)
            return ImportError("skin.influences", "Supply each skin attribute only once.");
        slot = attribute.data;
    }
    if (sets.empty())
        return ImportError("skin.attributes", "Supply JOINTS_0 and WEIGHTS_0.");
    const auto unsignedLanes = [](const cgltf_accessor* accessor) {
        return accessor->component_type == cgltf_component_type_r_8u ||
               accessor->component_type == cgltf_component_type_r_16u;
    };
    for (const auto& [joints, weights] : sets) {
        if (!DenseSkinAccessor(joints, true) || !DenseSkinAccessor(weights, true) ||
            joints->type != cgltf_type_vec4 || weights->type != cgltf_type_vec4 ||
            joints->normalized || !unsignedLanes(joints) ||
            !(weights->normalized ? unsignedLanes(weights)
                                  : weights->component_type == cgltf_component_type_r_32f))
            return ImportError(
                "skin.attributes",
                "Supply paired dense VEC4 joint indices and float or normalized weights.");
    }
    return true;
}

bool ReadInfluences(const std::vector<InfluenceSet>& sets,
                    size_t vertexIndex,
                    const std::vector<uint8_t>& remap,
                    SkinnedVertexData& vertex,
                    size_t limit) {
    std::bitset<kMaxJointsPerSkeleton> seen;
    size_t positive = 0;
    double kept[4]{};
    for (const auto& [joints, weights] : sets) {
        cgltf_uint indices[4]{};
        float values[4]{};
        if (!cgltf_accessor_read_uint(joints, vertexIndex, indices, 4) ||
            !cgltf_accessor_read_float(weights, vertexIndex, values, 4)) {
            return ImportError("skin.accessor", "Cannot decode the skin's vertex attributes.");
        }
        for (size_t lane = 0; lane < 4; ++lane) {
            const auto index = indices[lane];
            if (index >= remap.size() || !std::isfinite(values[lane]) || values[lane] < 0) {
                return ImportError(
                    "skin.weights",
                    "Weights must be finite and nonnegative with valid joint indices.");
            }
            if (values[lane] > 0) {
                if (seen.test(index)) {
                    return ImportError(sets.size() == 1 ? "skin.weights" : "skin.influences",
                                       "Merge duplicate nonzero influences before export.");
                }
                seen.set(index);
                ++positive;
                if (positive > limit) {
                    return ImportError("skin.lod.influences",
                                       "Too many positive weights for this detail level.");
                }
            }
            // Recover exact integer ratios after cgltf's float conversion.
            // Both UNORM8 and UNORM16 have an integral numerator over 65535.
            const double scaled = double(values[lane]) * 65535;
            const double weight = weights->normalized ? std::round(scaled) : scaled;
            // Preserve the original lane layout for a single set. For multiple
            // sets, a strict comparison keeps earlier set/lane pairs on ties.
            size_t slot = lane;
            if (sets.size() > 1) {
                slot = 4;
                while (slot > 0 && weight > kept[slot - 1]) {
                    if (slot < 4) {
                        kept[slot] = kept[slot - 1];
                        vertex.joints[slot] = vertex.joints[slot - 1];
                    }
                    --slot;
                }
                if (slot == 4) {
                    continue;
                }
            }
            kept[slot] = weight;
            vertex.joints[slot] = remap[index];
        }
    }
    const double total = kept[0] + kept[1] + kept[2] + kept[3];
    if (total == 0 || total > double(FLT_MAX) * 65535) {
        return ImportError("skin.weights", "Provide a positive, representable weight sum.");
    }
    QuantizeWeights(kept, total, vertex.weights);
    return true;
}

nlohmann::json SkinExtras(const cgltf_data& data, const cgltf_extras& extras) {
    // cgltf decodes target names specially and only records offsets for mesh extras.
    if (extras.start_offset >= extras.end_offset || extras.end_offset > data.json_size) {
        return {};
    }
    return nlohmann::json::parse(
        data.json + extras.start_offset, data.json + extras.end_offset, nullptr, false);
}

bool SkinProfile(const cgltf_data& data, uint32_t& role, std::vector<size_t>& levels) {
    const auto asset = SkinExtras(data, data.asset.extras);
    if (asset.contains("body_role")) {
        const auto& name = asset.at("body_role");
        if (!name.is_string()) {
            return ImportError("skin.lod.role", "Supply a string body_role.");
        }
        const auto found = std::ranges::find(anim::kSkinRoles,
                                             std::string_view(name.get_ref<const std::string&>()));
        if (found == anim::kSkinRoles.end()) {
            return ImportError("skin.lod.role", "Unknown skinned body_role.");
        }
        if (data.skins_count != 1) {
            return ImportError("skin.lod.role", "A body asset requires exactly one skin.");
        }
        role = static_cast<uint32_t>(found - anim::kSkinRoles.begin());
    }
    for (size_t i = 0; i < data.meshes_count; ++i) {
        const auto mesh = SkinExtras(data, data.meshes[i].extras);
        if (role == UINT32_MAX && !mesh.contains("body_lod")) {
            levels.push_back(0);
            continue;
        }
        if (role == UINT32_MAX || !mesh.contains("body_lod") ||
            !mesh.at("body_lod").is_number_unsigned() || mesh.at("body_lod").get<uint64_t>() > 4) {
            return ImportError("skin.lod.level",
                               "Declare asset body_role and body_lod 0 through 4 on each mesh.");
        }
        levels.push_back(mesh.at("body_lod").get<size_t>());
    }
    return true;
}

void OptimizeSkinGeometry(anim::SkinLod& lod) {
    const auto& master_raw_vertices = lod.vertices;
    const auto& master_indices = lod.indices;
    // meshoptimizer pipeline with the skinned stride so joints/weights survive
    // the remap untouched.
    std::vector<unsigned int> remap(master_raw_vertices.size());
    size_t unique_vertex_count = meshopt_generateVertexRemap(remap.data(),
                                                             master_indices.data(),
                                                             master_indices.size(),
                                                             master_raw_vertices.data(),
                                                             master_raw_vertices.size(),
                                                             sizeof(SkinnedVertexData));

    std::vector<uint32_t> optimized_indices(master_indices.size());
    meshopt_remapIndexBuffer(
        optimized_indices.data(), master_indices.data(), master_indices.size(), remap.data());

    std::vector<SkinnedVertexData> optimized_vertices(unique_vertex_count);
    meshopt_remapVertexBuffer(optimized_vertices.data(),
                              master_raw_vertices.data(),
                              master_raw_vertices.size(),
                              sizeof(SkinnedVertexData),
                              remap.data());

    meshopt_optimizeVertexCache(optimized_indices.data(),
                                optimized_indices.data(),
                                optimized_indices.size(),
                                unique_vertex_count);
    meshopt_optimizeOverdraw(optimized_indices.data(),
                             optimized_indices.data(),
                             optimized_indices.size(),
                             &optimized_vertices[0].pos[0],
                             unique_vertex_count,
                             sizeof(SkinnedVertexData),
                             1.05f);
    meshopt_optimizeVertexFetch(optimized_vertices.data(),
                                optimized_indices.data(),
                                optimized_indices.size(),
                                optimized_vertices.data(),
                                unique_vertex_count,
                                sizeof(SkinnedVertexData));

    lod.vertices = std::move(optimized_vertices);
    lod.indices = std::move(optimized_indices);
}

// Protect all bound frames and the complete joint paths to them. Reverse skeleton
// order visits children before parents, so a removal always collapses a leaf.
bool ReduceSkinLevels(std::vector<anim::SkinLod>& chain,
                      const std::vector<Lms2Joint>& joints,
                      const std::vector<std::string>& names,
                      const RigImport& rig) {
    namespace body = luminumbra::body;
    std::vector<bool> required(joints.size(), false);
    required.front() = true;
    std::vector<body::PaletteAnchor> anchors;
    if (rig.enabled) {
        anchors = body::ProtectedPaletteAnchors(rig.companion);
        for (const auto& binding : rig.companion.visual->bindings) {
            required[binding.joint] = true;
        }
    }
    std::vector<bool> detail(joints.size(), false);
    for (size_t i = 0; i < names.size(); ++i) {
        auto name = names[i];
        for (char& ch : name) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch + ('a' - 'A'));
            }
        }
        for (const auto* token : {"finger",
                                  "thumb",
                                  "index",
                                  "middle",
                                  "ring",
                                  "pinky",
                                  "face",
                                  "brow",
                                  "lip",
                                  "jaw",
                                  "twist"}) {
            if (name.find(token) != std::string::npos) {
                detail[i] = true;
            }
        }
    }
    std::vector<bool> retained(joints.size(), true);
    anim::SkinnedMeshAsset source;
    source.joints = joints;
    for (size_t level = 1; level < chain.size(); ++level) {
        size_t count = static_cast<size_t>(std::ranges::count(retained, true));
        // First collapse cosmetic leaves, even on small skeletons. Then prune
        // remaining optional leaves only as far as this level requires.
        for (const bool cosmetic : {true, false}) {
            auto keep = required;
            for (size_t j = joints.size(); j-- > 0;) {
                if (!retained[j]) {
                    continue;
                }
                const bool removeLeaf =
                    cosmetic ? static_cast<bool>(detail[j]) : count > anim::kSkinBoneCaps[level];
                if (!keep[j] && removeLeaf) {
                    retained[j] = false;
                    --count;
                } else if (joints[j].parentIndex >= 0) {
                    keep[static_cast<size_t>(joints[j].parentIndex)] = true;
                }
            }
        }
        if (count > anim::kSkinBoneCaps[level]) {
            return ImportError("skin.lod.bones", "Gameplay frames exceed the LOD bone budget.");
        }
        auto& lod = chain[level];
        source.vertices = std::move(lod.vertices);
        body::BodyPalette reduced;
        body::PaletteError error;
        if (!body::ReducePalette(
                source, retained, anchors, body::PaletteTier::Near, reduced, error)) {
            return ImportError(error.rule.c_str(), error.message);
        }
        lod.slots = std::move(reduced.slots);
        lod.vertices = std::move(reduced.vertices);
    }
    return true;
}

void WriteSkinLods(std::ostream& out, uint32_t role, std::span<const anim::SkinLod> chain) {
    const auto write = [&out](const auto& values) {
        out.write(reinterpret_cast<const char*>(values.data()),
                  static_cast<std::streamsize>(values.size() * sizeof(*values.data())));
    };
    write(std::to_array<uint32_t>({role, static_cast<uint32_t>(chain.size())}));
    for (const auto& lod : chain.subspan(1)) {
        write(std::to_array<uint32_t>({static_cast<uint32_t>(lod.slots.size()),
                                       static_cast<uint32_t>(lod.vertices.size()),
                                       static_cast<uint32_t>(lod.indices.size())}));
        write(lod.slots);
        write(lod.vertices);
        write(lod.indices);
    }
}

bool SkinBounds(const std::vector<anim::SkinLod>& chain,
                const std::vector<ImportMatrix>& bindPalette,
                Lms2Header& header) {
    float min_ext[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
    float max_ext[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const auto& lod : chain) {
        const auto count = lod.vertices.size();
        for (size_t i = 0; i < count; ++i) {
            const auto& v = lod.vertices[i];
            for (size_t row = 0; row < 3; ++row) {
                const auto transform = [&](const auto& xyz, bool translate) {
                    float result = 0;
                    for (size_t lane = 0; lane < 4; ++lane) {
                        if (!v.weights[lane]) {
                            continue;
                        }
                        const auto slot = v.joints[lane];
                        const auto& matrix =
                            bindPalette[lod.slots.empty() ? slot : lod.slots[slot]];
                        float component = translate ? matrix[12 + row] : 0.0f;
                        for (size_t col = 0; col < 3; ++col) {
                            component += matrix[col * 4 + row] * xyz[col];
                        }
                        result += component * (static_cast<float>(v.weights[lane]) / 255.0f);
                    }
                    return result;
                };
                float low = transform(v.pos, true);
                float high = low;
                // Independent weights can displace the same vertex simultaneously.
                for (size_t d = i; d < lod.morphDeltas.size(); d += count) {
                    const float offset = transform(lod.morphDeltas[d].position, false);
                    if (!std::isfinite(offset)) {
                        return ImportError("morph.bounds", "Morph bounds overflow.");
                    }
                    low += std::min(offset, 0.0f);
                    high += std::max(offset, 0.0f);
                }
                if (!std::isfinite(low) || !std::isfinite(high)) {
                    return ImportError("skin.bounds",
                                       "Skinned bind positions overflow the mesh format.");
                }
                min_ext[row] = std::min(min_ext[row], low);
                max_ext[row] = std::max(max_ext[row], high);
            }
        }
    }
    header.boundingSphere[0] = (min_ext[0] + max_ext[0]) / 2.0f;
    header.boundingSphere[1] = (min_ext[1] + max_ext[1]) / 2.0f;
    header.boundingSphere[2] = (min_ext[2] + max_ext[2]) / 2.0f;
    const float dx = max_ext[0] - header.boundingSphere[0];
    const float dy = max_ext[1] - header.boundingSphere[1];
    const float dz = max_ext[2] - header.boundingSphere[2];
    header.boundingSphere[3] = sqrtf(dx * dx + dy * dy + dz * dz);

    if (!std::all_of(std::begin(header.boundingSphere),
                     std::end(header.boundingSphere),
                     [](float v) { return std::isfinite(v); })) {
        return ImportError("skin.bounds", "The bind-pose bounding sphere overflows.");
    }

    return true;
}

bool process_skinned_gltf(cgltf_data* data,
                          const std::string& input_path,
                          const std::string& output_path,
                          uint32_t role,
                          const std::vector<size_t>& levels,
                          bool skinnedMorph,
                          bool emitLods,
                          bool leafLight) {
    std::vector<const cgltf_node*> selected;
    if (!SelectedSceneNodes(data, selected)) {
        return false;
    }
    const cgltf_skin* skin = nullptr;
    for (const auto* node : selected) {
        if (!node->mesh) {
            continue;
        }
        if (!node->skin) {
            return ImportError("skin.mixed_geometry",
                               "Export unskinned attachments as separate assets.");
        }
        if (node->has_mesh_gpu_instancing) {
            return ImportError("skin.gpu_instances",
                               "Realize GPU instances before skin conversion.");
        }
        if (skin && skin != node->skin) {
            return ImportError("skin.multiple",
                               "Export each active skin as a separate LMS2 asset.");
        }
        skin = node->skin;
    }
    if (!skin) {
        return ImportError("skin.missing", "No skinned mesh belongs to the selected scene.");
    }
    std::vector<Lms2Joint> joints;
    std::vector<uint8_t> jointRemap;
    std::vector<ImportMatrix> bindPalette;
    std::vector<std::string> jointNames;
    if (!ImportSkeleton(data, skin, selected, joints, jointRemap, bindPalette, jointNames)) {
        return false;
    }

    // An authored rig source beside the input opts the import into a complete generation.
    RigImport rig;
    if (!PrepareRigImport(input_path, jointNames, joints, rig)) {
        return false;
    }

    const bool budgeted = role != UINT32_MAX;
    if (budgeted && joints.size() > anim::kSkinBoneCaps.front()) {
        return ImportError("skin.lod.bones", "LOD0 exceeds the expanded skeleton budget.");
    }
    std::vector<anim::SkinLod> chain(1);
    SkinMorphImport morph;
    if (skinnedMorph && !ReadMorphLevels(*data, selected, levels, chain, morph)) {
        return false;
    }
    for (const auto* node : selected) {
        if (!node->mesh) {
            continue;
        }
        const size_t level = levels[static_cast<size_t>(node->mesh - data->meshes)];
        if (chain.size() <= level) {
            chain.resize(level + 1);
        }
        auto& master_raw_vertices = chain[level].vertices;
        auto& master_indices = chain[level].indices;
        const size_t limit = budgeted ? anim::kSkinInfluences[level] : kMaxJointsPerSkeleton;
        for (size_t p = 0; p < node->mesh->primitives_count; ++p) {
            const auto& primitive = node->mesh->primitives[p];
            std::vector<InfluenceSet> influences;
            if (!CollectInfluences(primitive, influences)) {
                return false;
            }
            std::vector<Vertex> geometry;
            std::vector<uint32_t> indices;
            // glTF skinning ignores the mesh node's transform; joint globals
            // provide placement. Reuse static geometry/UV validation at identity.
            const StaticInstance instance{
                node->mesh, kImportIdentity, static_cast<size_t>(node - data->nodes)};
            auto base = primitive;
            if (skinnedMorph) {
                // ReadMorphLevels already validated the deltas against this exact base.
                base.targets_count = 0;
                base.targets = nullptr;
            }
            if (!AppendStaticPrimitive(
                    base, instance, p, geometry, indices, -1, {}, false, leafLight)) {
                return false;
            }
            const size_t offset = master_raw_vertices.size();
            if (geometry.size() > UINT32_MAX - offset ||
                indices.size() > UINT32_MAX - master_indices.size()) {
                return ImportError("skin.limit", "Geometry exceeds the 32-bit mesh format.");
            }
            for (size_t v = 0; v < geometry.size(); ++v) {
                SkinnedVertexData vertex{};
                std::copy_n(geometry[v].pos, 3, vertex.pos);
                std::copy_n(geometry[v].norm, 3, vertex.norm);
                std::copy_n(geometry[v].uv, 2, vertex.uv);
                if (!ReadInfluences(influences, v, jointRemap, vertex, limit)) {
                    return false;
                }
                master_raw_vertices.push_back(vertex);
            }
            for (const uint32_t index : indices) {
                master_indices.push_back(static_cast<uint32_t>(offset + index));
            }
        }
    }

    std::vector<uint32_t> triangles;
    for (const auto& lod : chain) {
        if (lod.vertices.empty() || lod.indices.empty()) {
            return ImportError("skin.lod.missing", "Provide nonempty contiguous skin levels.");
        }
        if (skinnedMorph && lod.morphDeltas.size() != lod.vertices.size() * morph.targets.size()) {
            return ImportError("morph.geometry",
                               "Use indexed vertices with matching deltas at every level.");
        }
        triangles.push_back(static_cast<uint32_t>(lod.indices.size() / 3));
    }
    if (budgeted && !anim::ValidSkinChain(role, triangles)) {
        return ImportError("skin.lod.chain", "Invalid triangle budget or final detail level.");
    }
    if (budgeted && !ReduceSkinLevels(chain, joints, jointNames, rig)) {
        return false;
    }
    const auto rawCount = chain.front().vertices.size();
    // Equal base vertices may have different deltas. Keep their source order.
    if (!skinnedMorph) {
        for (auto& lod : chain) {
            OptimizeSkinGeometry(lod);
        }
    }
    const auto& optimized_vertices = chain.front().vertices;
    auto& optimized_indices = chain.front().indices;
    const auto unique_vertex_count = optimized_vertices.size();
    Lms2Header header;
    if (skinnedMorph) {
        header.version = anim::kLms2MorphVersion;
    } else if (budgeted) {
        header.version = anim::kLms2LodVersion;
    }
    header.vertexCount = static_cast<uint32_t>(unique_vertex_count);
    header.indexCount = static_cast<uint32_t>(optimized_indices.size());
    header.jointCount = static_cast<uint32_t>(joints.size());
    if (!SkinBounds(chain, bindPalette, header)) {
        return false;
    }

    std::vector<PreparedClip> clips;
    if (!PrepareAnimationClips(data, output_path, joints, clips, morph)) {
        return false;
    }
    std::vector<StagedRootPath> rootPaths;
    if (!PrepareRootPaths(output_path, rig, joints, clips, rootPaths)) {
        return false;
    }
    const std::filesystem::path actionPath = OutputStem(input_path) + ".actions_source.json";
    std::string actionText;
    std::error_code actionError;
    if (std::filesystem::exists(actionPath, actionError)) {
        if (!rig.enabled || !ReadWholeFile(actionPath, actionText, kMaxRigSourceBytes) ||
            actionText.empty()) {
            return ImportError("action.source", "Actions need a rig and a readable source.");
        }
    }
    if (actionError) {
        return ImportError("action.source", "Cannot inspect action source.");
    }

    const auto writeMesh = [&](const std::string& path) {
        std::ofstream outFile(path, std::ios::binary);
        if (!outFile) {
            std::cerr << "Error: Could not open output file " << path << std::endl;
            return false;
        }
        outFile.write(reinterpret_cast<const char*>(&header), sizeof(header));
        outFile.write(
            reinterpret_cast<const char*>(optimized_vertices.data()),
            static_cast<std::streamsize>(unique_vertex_count * sizeof(SkinnedVertexData)));
        outFile.write(reinterpret_cast<const char*>(optimized_indices.data()),
                      static_cast<std::streamsize>(optimized_indices.size() * sizeof(uint32_t)));
        outFile.write(reinterpret_cast<const char*>(joints.data()),
                      static_cast<std::streamsize>(joints.size() * sizeof(Lms2Joint)));
        if (budgeted || skinnedMorph) {
            WriteSkinLods(outFile, role, chain);
        }
        if (skinnedMorph) {
            const auto targetCount = static_cast<uint32_t>(morph.targets.size());
            outFile.write(reinterpret_cast<const char*>(&targetCount), sizeof(targetCount));
            outFile.write(
                reinterpret_cast<const char*>(morph.targets.data()),
                static_cast<std::streamsize>(targetCount * sizeof(anim::SkinMorphTarget)));
            for (const auto& lod : chain) {
                outFile.write(reinterpret_cast<const char*>(lod.morphDeltas.data()),
                              static_cast<std::streamsize>(lod.morphDeltas.size() *
                                                           sizeof(anim::MorphDelta)));
            }
        }
        outFile.close();
        return static_cast<bool>(outFile);
    };

    if (rig.enabled) {
        if (!PublishRigGeneration(input_path, output_path, rig, clips, rootPaths,
                                  actionText, joints, writeMesh)) {
            return false;
        }
    } else {
        if (!writeMesh(output_path)) {
            return false;
        }
    }

    std::cout << "Successfully processed skinned '" << input_path << "' -> '" << output_path
              << "' (LMS2)" << std::endl;
    std::cout << "  - Vertices: " << rawCount << " -> " << unique_vertex_count << std::endl;
    std::cout << "  - Indices: " << optimized_indices.size() << std::endl;
    std::cout << "  - Joints: " << joints.size() << std::endl;

    if (skinnedMorph && emitLods) {
        const auto original = optimized_indices;
        for (int level = 1; level <= 2; ++level) {
            const auto budget = 3 * std::max<size_t>(1, (original.size() / 3) >> level);
            optimized_indices.resize(original.size());
            const auto reduced = meshopt_simplify(optimized_indices.data(),
                                                  original.data(),
                                                  original.size(),
                                                  optimized_vertices.front().pos,
                                                  unique_vertex_count,
                                                  sizeof(SkinnedVertexData),
                                                  budget,
                                                  0.10f,
                                                  0,
                                                  nullptr);
            if (reduced == 0) {
                optimized_indices = original;
            } else {
                optimized_indices.resize(reduced);
            }
            header.indexCount = static_cast<uint32_t>(optimized_indices.size());
            if (!writeMesh(Luminumbra::Rendering::LodMeshPath(output_path, level))) {
                return false;
            }
        }
    }
    return rig.enabled || WriteAnimationClips(clips);
}

// ----------------------------------------------------------------------------
// Texture import: PNG -> .ltex
//
//.ltex is a minimal, self-describing mip-chained 8-bit texture container. The
// header is written field-by-field (no struct padding) so the on-disk layout
// is unambiguous and trivially round-trippable:
//
//   u32 magic    = 'LTEX' little-endian (0x5845544C)
//   u16 version  = 1
//   u16 mip_count
//   u32 width    (mip 0)
//   u32 height   (mip 0)
//   u8  channels (1..4)
//   <raw mip chain>: for each level, width*height*channels bytes, dimensions
//                     halve (floored, min 1) per level, box-filtered from the
//                     previous level. Layout matches glTexSubImage3D upload.
//
// Ordinary textures retain the .ltex ABI. Kit KTX2 sidecars have an independent
// encoder and runtime path.
// ----------------------------------------------------------------------------

constexpr uint32_t kLtexMagic = 0x5845544C; // 'LTEX' little-endian
constexpr uint16_t kLtexVersion = 1;

struct LtexMip {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels; // width * height * channels
};

// A byte a becomes covered at scale (threshold - 0.5) / a. Walk those
// transitions exactly: a fixed-step search can jump several at low cutoffs.
void PreserveInlineCoverage(LtexMip& mip,
                            uint32_t threshold,
                            uint64_t baseCovered,
                            uint64_t baseTexels) {
    std::array<uint32_t, 256> histogram{};
    for (size_t p = 3; p < mip.pixels.size(); p += 4)
        ++histogram[mip.pixels[p]];

    // Compare counts by cross multiplication, preferring more coverage on a tie.
    // If even all nonzero texels fall short, saturate them as before.
    const uint64_t target = baseCovered * (mip.pixels.size() / 4);
    constexpr uint32_t steps = 256;
    uint32_t numerator = target == 0 ? 1u : steps * steps;
    uint32_t denominator = steps;
    uint64_t below = 0;
    for (uint32_t a = 255; a > 0 && below < target; --a) {
        const uint64_t above = below + histogram[a] * baseTexels;
        if (above >= target) {
            const bool include = above - target <= target - below;
            // Retain the old 1/256 scale whenever it separates the two
            // counts. Otherwise use the exact rational transition.
            const uint32_t edge = (2 * threshold - 1) * (steps / 2);
            numerator = (edge + a - 1) / a - (include ? 0u : 1u);
            const uint32_t first = include ? a : a + 1;
            if ((first - 1) * numerator >= edge || first * numerator < edge) {
                numerator = 2 * threshold - 1;
                denominator = 2 * first;
            }
            break;
        }
        below = above;
    }
    for (size_t p = 3; p < mip.pixels.size(); p += 4) {
        const uint32_t scaled = (mip.pixels[p] * numerator + denominator / 2) / denominator;
        mip.pixels[p] = static_cast<uint8_t>(std::min(scaled, 255u));
    }
}

// Box-filter downsample by 2 (floored, min 1). Averages the up-to-4 source
// texels covering each destination texel; deterministic integer rounding.
LtexMip BoxFilterDownsample(const LtexMip& src, uint32_t channels) {
    LtexMip dst;
    dst.width = std::max(1u, src.width / 2u);
    dst.height = std::max(1u, src.height / 2u);
    dst.pixels.resize(static_cast<size_t>(dst.width) * dst.height * channels);

    for (uint32_t y = 0; y < dst.height; ++y) {
        const uint32_t sy0 = std::min(y * 2u, src.height - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, src.height - 1u);
        for (uint32_t x = 0; x < dst.width; ++x) {
            const uint32_t sx0 = std::min(x * 2u, src.width - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, src.width - 1u);
            for (uint32_t c = 0; c < channels; ++c) {
                auto at = [&](uint32_t px, uint32_t py) -> uint32_t {
                    return src.pixels[(static_cast<size_t>(py) * src.width + px) * channels + c];
                };
                const uint32_t sum = at(sx0, sy0) + at(sx1, sy0) + at(sx0, sy1) + at(sx1, sy1);
                // Round-to-nearest of the 4-texel average.
                dst.pixels[(static_cast<size_t>(y) * dst.width + x) * channels + c] =
                    static_cast<uint8_t>((sum + 2u) / 4u);
            }
        }
    }
    return dst;
}

// Build the full mip chain down to 1x1.
std::vector<LtexMip> BuildMipChain(LtexMip base, uint32_t channels) {
    std::vector<LtexMip> chain;
    chain.push_back(std::move(base));
    while (chain.back().width > 1u || chain.back().height > 1u) {
        chain.push_back(BoxFilterDownsample(chain.back(), channels));
    }
    return chain;
}

bool WriteLtex(const std::string& output_path,
               uint32_t width,
               uint32_t height,
               uint32_t channels,
               const std::vector<LtexMip>& mips) {
    std::ofstream out(output_path, std::ios::binary);
    if (!out) {
        std::cerr << "Error: Could not open output file " << output_path << std::endl;
        return false;
    }

    const uint16_t mip_count = static_cast<uint16_t>(mips.size());
    const uint8_t channels8 = static_cast<uint8_t>(channels);

    out.write(reinterpret_cast<const char*>(&kLtexMagic), sizeof(kLtexMagic));
    out.write(reinterpret_cast<const char*>(&kLtexVersion), sizeof(kLtexVersion));
    out.write(reinterpret_cast<const char*>(&mip_count), sizeof(mip_count));
    out.write(reinterpret_cast<const char*>(&width), sizeof(width));
    out.write(reinterpret_cast<const char*>(&height), sizeof(height));
    out.write(reinterpret_cast<const char*>(&channels8), sizeof(channels8));

    for (const LtexMip& mip : mips) {
        out.write(reinterpret_cast<const char*>(mip.pixels.data()),
                  static_cast<std::streamsize>(mip.pixels.size()));
    }
    return static_cast<bool>(out);
}

} // namespace

// Public entry point (also used by the round-trip test, which re-declares this
// signature). Imports a PNG and writes a box-filter mip-chained.ltex.
//
// target_size: when > 0 the source is resized to target_size x
// target_size (sRGB-correct box/Mitchell resample via stb_image_resize2) before
// the mip chain is built. Terrain albedo/normal source plates are 2K PBR maps;
// the committed  terrain arrays are 256x256 so the whole terrain set
// stays well inside the 96 MB residency budget. When target_size == 0 the source
// is imported at its native size (the  round-trip behaviour, byte-stable).
//
// emit_preview_png: when true a sibling <stem>.png is written next to
// the.ltex holding the (possibly resized) mip-0 image, so the downsized terrain
// plate is committable/reviewable as a PNG alongside the binary.ltex.
// 4-arg worker. The 2-arg public overload below preserves the
// ABI/declaration the round-trip test links against.
bool process_material_texture_with_cutoff(const std::string& input_path,
                                          const std::string& output_path,
                                          uint32_t target_size,
                                          bool emit_preview_png,
                                          bool normal_map,
                                          const std::string& alpha_mask,
                                          bool material_mips,
                                          bool linear_data,
                                          float alpha_cutoff) {
    const bool inline_coverage = alpha_cutoff >= 0;
    if (!std::isfinite(alpha_cutoff) || alpha_cutoff > 1 ||
        (inline_coverage && (normal_map || linear_data))) {
        std::cerr << "Error: Alpha coverage needs a color texture and a cutoff in [0, 1]"
                  << std::endl;
        return false;
    }
    int width = 0;
    int height = 0;
    int source_channels = 0;
    // Do NOT flip:.ltex stores PNG row order; the runtime upload path applies
    // any flip it needs. Force 4 channels (RGBA) for the texture-array path.
    constexpr int kForcedChannels = 4;
    stbi_set_flip_vertically_on_load(false);
    unsigned char* data =
        stbi_load(input_path.c_str(), &width, &height, &source_channels, kForcedChannels);
    if (!data) {
        std::cerr << "Error: Could not load image: " << input_path << " (" << stbi_failure_reason()
                  << ")" << std::endl;
        return false;
    }
    if (width <= 0 || height <= 0) {
        std::cerr << "Error: Image has invalid dimensions: " << input_path << std::endl;
        stbi_image_free(data);
        return false;
    }
    if (!alpha_mask.empty()) {
        int mask_width = 0, mask_height = 0, mask_channels = 0;
        unsigned char* mask =
            stbi_load(alpha_mask.c_str(), &mask_width, &mask_height, &mask_channels, 1);
        if (!mask || mask_width != width || mask_height != height || normal_map) {
            std::cerr << "Error: Alpha mask must match the albedo dimensions: " << alpha_mask
                      << std::endl;
            stbi_image_free(mask);
            stbi_image_free(data);
            return false;
        }
        for (size_t p = 0; p < static_cast<size_t>(width) * static_cast<size_t>(height); ++p)
            data[p * 4 + 3] = mask[p];
        stbi_image_free(mask);
    }

    const uint32_t channels = static_cast<uint32_t>(kForcedChannels);
    LtexMip base;

    if (target_size > 0 && (static_cast<uint32_t>(width) != target_size ||
                            static_cast<uint32_t>(height) != target_size)) {
        std::vector<uint8_t> resized(static_cast<size_t>(target_size) * target_size * channels);
        const auto resize =
            (normal_map || linear_data) ? stbir_resize_uint8_linear : stbir_resize_uint8_srgb;
        unsigned char* out = resize(data,
                                    width,
                                    height,
                                    0,
                                    resized.data(),
                                    static_cast<int>(target_size),
                                    static_cast<int>(target_size),
                                    0,
                                    STBIR_RGBA);
        if (!out) {
            std::cerr << "Error: Could not resize image: " << input_path << std::endl;
            stbi_image_free(data);
            return false;
        }
        base.width = target_size;
        base.height = target_size;
        base.pixels = std::move(resized);
        width = static_cast<int>(target_size);
        height = static_cast<int>(target_size);
    } else {
        base.width = static_cast<uint32_t>(width);
        base.height = static_cast<uint32_t>(height);
        base.pixels.assign(
            data, data + static_cast<size_t>(width) * static_cast<size_t>(height) * channels);
    }
    stbi_image_free(data);

    auto normalize_normals = [](LtexMip& mip) {
        for (size_t p = 0; p < mip.pixels.size(); p += 4) {
            float n[3];
            float length_squared = 0.0f;
            for (int c = 0; c < 3; ++c) {
                n[c] = mip.pixels[p + static_cast<size_t>(c)] / 127.5f - 1.0f;
                length_squared += n[c] * n[c];
            }
            const float inverse_length =
                length_squared > 1e-8f ? 1.0f / std::sqrt(length_squared) : 0.0f;
            for (int c = 0; c < 3; ++c) {
                const float component =
                    inverse_length > 0.0f ? n[c] * inverse_length : (c == 2 ? 1.0f : 0.0f);
                mip.pixels[p + static_cast<size_t>(c)] = static_cast<uint8_t>(
                    std::clamp(std::lround((component + 1.0f) * 127.5f), 0l, 255l));
            }
        }
    };
    if (normal_map)
        normalize_normals(base);

    if (emit_preview_png) {
        const std::string preview = OutputStem(output_path) + ".png";
        if (!stbi_write_png(preview.c_str(),
                            width,
                            height,
                            static_cast<int>(channels),
                            base.pixels.data(),
                            width * static_cast<int>(channels))) {
            std::cerr << "Warning: Could not write preview PNG: " << preview << std::endl;
        } else {
            std::cout << "  - Preview PNG: " << preview << std::endl;
        }
    }

    std::vector<LtexMip> mips;
    if (!normal_map && alpha_mask.empty() && !material_mips && !linear_data && !inline_coverage) {
        // Preserve the existing native texture import ABI and its byte-level fixtures.
        mips = BuildMipChain(std::move(base), channels);
    } else {
        // Retain the existing external-mask path's exact arithmetic.
        auto coverage = [](const LtexMip& mip, float scale) {
            size_t covered = 0;
            for (size_t p = 3; p < mip.pixels.size(); p += 4)
                covered += mip.pixels[p] * scale >= 127.5f;
            return static_cast<float>(covered) / static_cast<float>(mip.width * mip.height);
        };
        const float base_coverage =
            !inline_coverage && !alpha_mask.empty() ? coverage(base, 1.0f) : 0;
        const uint32_t threshold =
            alpha_cutoff > 0 ? static_cast<uint32_t>(std::ceil(alpha_cutoff * 255.0f)) : 0;
        uint64_t baseCovered = 0;
        if (threshold > 0) {
            for (size_t p = 3; p < base.pixels.size(); p += 4)
                baseCovered += base.pixels[p] >= threshold;
        }
        mips.push_back(std::move(base));
        while (mips.back().width > 1 || mips.back().height > 1) {
            const auto& source = mips.back();
            LtexMip mip;
            mip.width = std::max(1u, source.width / 2);
            mip.height = std::max(1u, source.height / 2);
            mip.pixels.resize(static_cast<size_t>(mip.width) * mip.height * channels);
            const auto resize =
                (normal_map || linear_data) ? stbir_resize_uint8_linear : stbir_resize_uint8_srgb;
            if (!resize(source.pixels.data(),
                        static_cast<int>(source.width),
                        static_cast<int>(source.height),
                        0,
                        mip.pixels.data(),
                        static_cast<int>(mip.width),
                        static_cast<int>(mip.height),
                        0,
                        STBIR_RGBA))
                return false;
            if (normal_map) {
                normalize_normals(mip);
            } else if (threshold > 0) {
                PreserveInlineCoverage(mip, threshold, baseCovered, mips.front().pixels.size() / 4);
            } else if (!alpha_mask.empty() && !inline_coverage) {
                float lo = 0.0f, hi = 256.0f;
                for (int iteration = 0; iteration < 16; ++iteration) {
                    const float mid = (lo + hi) * 0.5f;
                    if (coverage(mip, mid) < base_coverage)
                        lo = mid;
                    else
                        hi = mid;
                }
                const float scale = std::abs(coverage(mip, lo) - base_coverage) <
                                            std::abs(coverage(mip, hi) - base_coverage)
                                        ? lo
                                        : hi;
                for (size_t p = 3; p < mip.pixels.size(); p += 4)
                    mip.pixels[p] = static_cast<uint8_t>(
                        std::clamp(std::lround(mip.pixels[p] * scale), 0l, 255l));
            }
            mips.push_back(std::move(mip));
        }
    }
    if (!WriteLtex(output_path,
                   static_cast<uint32_t>(width),
                   static_cast<uint32_t>(height),
                   channels,
                   mips)) {
        return false;
    }

    std::cout << "Successfully processed texture '" << input_path << "' -> '" << output_path
              << "' (LTEX)" << std::endl;
    std::cout << "  - Dimensions: " << width << "x" << height << ", channels: " << channels
              << std::endl;
    std::cout << "  - Mip levels: " << mips.size() << std::endl;
    return true;
}

bool process_material_texture(const std::string& input_path,
                              const std::string& output_path,
                              uint32_t target_size,
                              bool emit_preview_png,
                              bool normal_map,
                              const std::string& alpha_mask,
                              bool material_mips,
                              bool linear_data) {
    return process_material_texture_with_cutoff(input_path,
                                                output_path,
                                                target_size,
                                                emit_preview_png,
                                                normal_map,
                                                alpha_mask,
                                                material_mips,
                                                linear_data,
                                                -1.0f);
}

bool process_texture_resized(const std::string& input_path,
                             const std::string& output_path,
                             uint32_t target_size,
                             bool emit_preview_png) {
    return process_material_texture(
        input_path, output_path, target_size, emit_preview_png, false, {}, false, false);
}

//  ABI: native-size PNG ->.ltex import. Stable signature the round-trip
// test re-declares and links against.
bool process_texture(const std::string& input_path, const std::string& output_path) {
    return process_texture_resized(input_path, output_path, 0, false);
}

// optional triangle budget for the static (.lmesh) path, set by main from
// --max-tris. A file-static keeps process_gltf's 2-arg signature intact so the
// asset round-trip tests (which forward-declare process_gltf(string,string)) and
// the CMake auto-asset rule keep linking unchanged. 0 = no decimation.
// Per-invocation option: main() resets it and the LOD loop rewrites it; tests call the renamed
// main() repeatedly in one process.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static size_t g_max_tris = 0;
// when >= 0, export ONLY this global primitive index (counted across all
// meshes) instead of merging every primitive. Multi-material assets (e.g. the
// tree: trunk/branch/leaves, each with its OWN atlas + UV set) are split into
// one.lmesh per part so each part samples its correct texture via the static-
// model UV lane. -1 = merge all (default, unchanged behaviour).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_only_primitive = -1;
// --bake-wear: write LMS3 (LMSH plus four wear bytes per vertex). Off by default so
// every existing output stays byte-identical.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static bool g_bake_wear = false;

// --wind: keep the authored _WIND stream (LMS5) without the other --kit rules.
static bool& WindOnly() {
    static constinit thread_local bool enabled = false;
    return enabled;
}

// --texture-mode bc|basis selects the kit texture payload. Direct BC is the
// first-party default; Basis Universal stays available per part.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static Luminumbra::Kit::TextureMode g_texture_mode = Luminumbra::Kit::TextureMode::Bc;

static bool ParseTextureMode(const std::string& value) {
    if (value == "bc" || value == "basis") {
        g_texture_mode =
            value == "bc" ? Luminumbra::Kit::TextureMode::Bc : Luminumbra::Kit::TextureMode::Basis;
        return true;
    }
    std::cerr << "Error: --texture-mode needs bc or basis" << std::endl;
    return false;
}

static bool WriteStaticMeshFile(const std::string& output_path,
                                std::span<const Vertex> optimized_vertices,
                                std::span<const uint32_t> optimized_indices,
                                const Luminumbra::Kit::LodSurface& surface,
                                bool wrote_texture_index,
                                Luminumbra::Kit::VertexStreams streams) {
    if (!wrote_texture_index && Luminumbra::Kit::HasKitTextureCompanions(output_path))
        return ImportError("textures.stale",
                           "Choose an output without old kit texture companions.");
    const size_t unique_vertex_count = optimized_vertices.size();
    if (optimized_vertices.empty())
        return ImportError("mesh.bounds", "Cannot bound an empty mesh.");
    const auto sphere = Luminumbra::Kit::StaticMeshSphere(optimized_vertices);
    if (!std::all_of(
            std::begin(sphere), std::end(sphere), [](float v) { return std::isfinite(v); })) {
        return ImportError("mesh.bounds",
                           "Compiled bounding sphere exceeds the finite mesh format.");
    }

    const auto& [material, glass, maps] = surface;
    const bool has_material = material != LMeshMaterial{} || glass.transmission > 0 || maps.roles;
    if (streams.growth && !streams.wind) {
        return ImportError("attribute.wind_missing", "Growth order requires _WIND.");
    }
    if (streams.wind && (g_bake_wear || has_material)) {
        return ImportError("mesh.wind", "Wind requires a standalone kit geometry stream.");
    }
    if (g_bake_wear && has_material) {
        return ImportError(
            "mesh.wear",
            "Cannot combine --bake-wear (LMS3) with kit material or glass trailer (LMS4).");
    }

    std::vector<luminumbra::authoring::WearTexel> wear;
    if (g_bake_wear) {
        std::vector<std::array<float, 3>> wearPositions(unique_vertex_count);
        std::vector<std::array<float, 3>> wearNormals(unique_vertex_count);
        for (size_t i = 0; i < unique_vertex_count; ++i) {
            for (size_t k = 0; k < 3; ++k) {
                wearPositions[i][k] = optimized_vertices[i].pos[k];
                wearNormals[i][k] = optimized_vertices[i].norm[k];
            }
        }
        try {
            wear = luminumbra::authoring::BakeWear(wearPositions, wearNormals, optimized_indices);
        } catch (const std::exception& error) {
            return ImportError("mesh.wear", error.what());
        }
    }

    std::ofstream outFile(output_path, std::ios::binary);
    if (!outFile) {
        std::cerr << "Error: Could not open output file " << output_path << std::endl;
        return false;
    }

    LMeshHeader header;
    header.magic = streams.growth ? Luminumbra::Authoring::kLMeshGrowthMagic
                   : streams.wind ? Luminumbra::Authoring::kLMeshWindMagic
                   : g_bake_wear  ? luminumbra::authoring::kWearMeshMagic
                   : has_material ? Luminumbra::Authoring::kLMeshMagic
                                  : Luminumbra::Authoring::kLMeshLegacyMagic;
    header.vertexCount = (uint32_t)unique_vertex_count;
    header.indexCount = (uint32_t)optimized_indices.size();
    std::copy(sphere.begin(), sphere.end(), header.boundingSphere);

    outFile.write(reinterpret_cast<const char*>(&header), sizeof(LMeshHeader));
    static_assert(offsetof(Vertex, wind) == 32);
    for (const auto& vertex : optimized_vertices)
        outFile.write(reinterpret_cast<const char*>(&vertex), offsetof(Vertex, wind));
    outFile.write(reinterpret_cast<const char*>(optimized_indices.data()),
                  static_cast<std::streamsize>(optimized_indices.size() * sizeof(uint32_t)));
    if (streams.wind) {
        for (const auto& vertex : optimized_vertices)
            outFile.write(reinterpret_cast<const char*>(vertex.wind.data()), sizeof(vertex.wind));
        if (streams.growth) {
            for (const auto& vertex : optimized_vertices) {
                outFile.write(reinterpret_cast<const char*>(&vertex.growthOrder), sizeof(float));
            }
        }
    } else if (g_bake_wear) {
        outFile.write(reinterpret_cast<const char*>(wear.data()),
                      static_cast<std::streamsize>(wear.size() * sizeof(wear[0])));
    } else if (has_material) {
        outFile.write(reinterpret_cast<const char*>(&material), sizeof(material));
        if (maps.roles)
            outFile.write(reinterpret_cast<const char*>(&maps), sizeof(maps));
        if (glass.transmission > 0)
            outFile.write(reinterpret_cast<const char*>(&glass), sizeof(glass));
    }
    outFile.close();
    if (!outFile)
        return ImportError("mesh.output", "Failed to write static mesh.");

    return static_cast<bool>(outFile);
}

namespace {
// A companion authenticates the exact mesh bytes. Finish all four pairs before
// replacing any of them, keeping previous files available for rollback.
class LibraryLodStage {
    std::filesystem::path directory;
    std::vector<std::filesystem::path> files;

    std::filesystem::path Previous(const std::filesystem::path& path) const {
        auto backup = directory / path.filename();
        backup += ".prev";
        return backup;
    }

public:
    LibraryLodStage() = default;
    LibraryLodStage(const LibraryLodStage&) = delete;
    LibraryLodStage& operator=(const LibraryLodStage&) = delete;

    bool Begin(std::string& mesh, const Luminumbra::Kit::LodBuild& build) {
        namespace fs = std::filesystem;
        files = {mesh, mesh + ".matlib.json"};
        for (auto level = build.firstGenerated; level < build.levels.size(); ++level) {
            const auto path = Luminumbra::Rendering::LodMeshPath(mesh, static_cast<int>(level));
            files.emplace_back(path);
            files.emplace_back(path + ".matlib.json");
        }
        std::error_code error;
        for (const auto& path : files) {
            const auto status = fs::symlink_status(path, error);
            if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status))
                return ImportError("mesh.output", "Cannot replace " + path.string());
        }
        const fs::path stage = mesh + ".lod-stage";
        if (!fs::create_directory(stage, error))
            return ImportError("mesh.output", "Cannot create " + stage.string());
        directory = stage;
        mesh = (directory / files.front().filename()).string();
        return true;
    }

    bool Publish() {
        namespace fs = std::filesystem;
        std::error_code error;
        for (auto it = files.begin(); it != files.end(); ++it) {
            const auto staged = directory / it->filename();
            if (fs::exists(*it, error))
                fs::rename(*it, Previous(*it), error);
            if (!error)
                fs::rename(staged, *it, error);
            if (!error)
                continue;

            // The failed rename may already have moved this level's previous file.
            bool restored = true;
            for (auto restore = files.begin(); restore <= it; ++restore) {
                const auto previous = Previous(*restore);
                if (fs::exists(previous, error))
                    fs::rename(previous, *restore, error);
                else if (!error && restore != it)
                    fs::remove(*restore, error);
                if (error)
                    restored = false;
            }
            if (!restored) {
                // Keep the only remaining copies if the filesystem also refuses rollback.
                const auto recovery = directory.string();
                directory.clear();
                return ImportError("mesh.output", "Cannot restore all files. Check " + recovery);
            }
            return ImportError("mesh.output", "Cannot publish " + it->string());
        }
        return true;
    }

    ~LibraryLodStage() {
        std::error_code error;
        if (!directory.empty())
            std::filesystem::remove_all(directory, error);
    }
};
} // namespace

static bool ProcessMesh(const std::string& input_path,
                        const std::string& output_path,
                        bool kit,
                        Luminumbra::Kit::LodBuild* lods = nullptr,
                        const Luminumbra::Kit::LibraryOptions& library = {},
                        bool emit_lods = false,
                        bool skinnedMorph = false,
                        bool leafLight = false) {
    cgltf_options options = {};
    cgltf_data* data = nullptr;
    const auto parsed = lods && !lods->source.empty()
                            ? cgltf_parse(&options, lods->source.data(), lods->source.size(), &data)
                            : cgltf_parse_file(&options, input_path.c_str(), &data);
    if (parsed != cgltf_result_success) {
        std::cerr << "Error: Could not parse glTF file: " << input_path << std::endl;
        return false;
    }
    // Pinned inputs have already passed native admission. For direct imports,
    // look for hidden growth in decoded JSON without changing cgltf's input.
    if (!lods || lods->source.empty()) {
        namespace KitJson = Luminumbra::Authoring::KitJson;
        const std::string_view text(data->json, data->json_size);
        if (const auto* rule = KitJson::PlantEscapeError(text);
            rule && KitJson::HasGrowthOrder(KitJson::Json::parse(text, nullptr, false))) {
            cgltf_free(data);
            return ImportError(rule, "Write plant property names and semantic values literally.");
        }
    }

    if (skinnedMorph && (data->file_type != cgltf_file_type_glb || data->buffers_count != 1 ||
                         data->buffers[0].uri || data->skins_count != 1 || !data->meshes_count ||
                         data->meshes_count > anim::kSkinBoneCaps.size() ||
                         data->extensions_used_count || data->extensions_required_count)) {
        cgltf_free(data);
        return ImportError("morph.profile",
                           "Use one embedded GLB buffer and one skin without extensions.");
    }
    std::vector<std::uint8_t> decoded;
    if (kit && !Luminumbra::Kit::PrepareGeometry(data, decoded)) {
        cgltf_free(data);
        return false;
    }
    if (kit && (data->file_type != cgltf_file_type_glb || data->buffers_count != 1 ||
                data->buffers[0].uri)) {
        cgltf_free(data);
        return ImportError("kit.buffer", "Kit parts require one embedded GLB buffer.");
    }
    if (cgltf_load_buffers(&options, data, input_path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        return ImportError("mesh.buffer", "Could not load glTF buffers for: " + input_path);
    }

    if (!ValidateMeshStorage(*data)) {
        cgltf_free(data);
        return false;
    }

    if (skinnedMorph) {
        for (size_t i = 0; i < data->accessors_count; ++i) {
            if (data->accessors[i].is_sparse) {
                cgltf_free(data);
                return ImportError("morph.sparse", "Expand sparse accessors before conversion.");
            }
        }
    }
    if (cgltf_validate(data) != cgltf_result_success) {
        std::cerr << "Error: Invalid glTF data: " << input_path << std::endl;
        cgltf_free(data);
        return false;
    }

    KitWind wind;
    const bool grows = kit && lods && lods->streams.growth;
    if (!ValidateVertexChannels(*data, kit || WindOnly(), grows, wind)) {
        cgltf_free(data);
        return false;
    }
    // Explicit wear bakes retain their existing format for color-only inputs.
    wind.response = kit && wind.response && !data->skins_count && !g_bake_wear;
    const Luminumbra::Kit::VertexStreams streams{wind.authored || wind.response, grows};
    if (lods) {
        lods->authoredWind = wind.authored;
        lods->streams = streams;
    }
    if (kit && output_path.ends_with(".finishes.json")) {
        const bool ok = Luminumbra::Kit::CompileKitMaterials(*data, output_path);
        cgltf_free(data);
        return ok;
    }
    Luminumbra::Kit::LibraryImport bindings;
    if (!bindings.Validate(*data, kit, library)) {
        cgltf_free(data);
        return false;
    }
    const bool linked = !bindings.references.empty();
    if (linked && lods && g_bake_wear) {
        cgltf_free(data);
        return ImportError("matlib.wear", "Library LODs do not support --bake-wear.");
    }
    // Identical geometry can have the same digest across different profiles.
    // Check every mesh we will replace before writing even the texture index.
    if (!linked) {
        const auto clean = [](const std::string& path) {
            std::error_code error;
            return !std::filesystem::exists(path + ".matlib.json", error) && !error;
        };
        bool ready = clean(output_path);
        if (skinnedMorph && emit_lods) {
            for (int level = 1; ready && level <= 2; ++level) {
                ready = clean(Luminumbra::Rendering::LodMeshPath(output_path, level));
            }
        }
        if (lods) {
            for (auto level = lods->firstGenerated; ready && level < lods->levels.size(); ++level)
                ready =
                    clean(Luminumbra::Rendering::LodMeshPath(output_path, static_cast<int>(level)));
        }
        if (!ready) {
            cgltf_free(data);
            return ImportError("matlib.stale",
                               "Choose an output without an old library companion.");
        }
    }
    // Standalone kits publish an index even for zero maps. Library-bound parts
    // sample shared tiles and carry no textures of their own.
    const int prefabUv = lods ? lods->prefabUv : -1;
    const bool write_texture_index = kit && !linked && prefabUv < 0;
    if (write_texture_index &&
        !Luminumbra::Kit::WriteKitTextures(*data, output_path, g_texture_mode)) {
        cgltf_free(data);
        return false;
    }
    if (!kit) {
        for (size_t i = 0; i < data->extensions_required_count; ++i) {
            const std::string_view name(data->extensions_required[i]);
            if (name != "KHR_texture_transform" && name != GlassImport::kTransmission &&
                name != GlassImport::kIor && name != GlassImport::kVolume) {
                ImportError("extension.unsupported", data->extensions_required[i]);
                cgltf_free(data);
                return false;
            }
        }
    }

    // Skinned assets take the LMS2 path; unskinned input continues through the
    // static writer below. Identity geometry retains its existing byte layout;
    // scene instances and transforms are now baked into the static geometry.
    uint32_t skinRole = UINT32_MAX;
    std::vector<size_t> skinLevels;
    if (!SkinProfile(*data, skinRole, skinLevels)) {
        cgltf_free(data);
        return false;
    }
    if (data->skins_count > 0) {
        std::vector<const cgltf_node*> selected;
        if (!SelectedSceneNodes(data, selected)) {
            cgltf_free(data);
            return false;
        }
        const bool skinned =
            std::any_of(selected.begin(), selected.end(), [](const cgltf_node* node) {
                return node->mesh && node->skin;
            });
        if (skinned || skinnedMorph) {
            if (lods) {
                cgltf_free(data);
                return ImportError("kit.lod.static", "Generation requires static geometry.");
            }
            if (skinRole != UINT32_MAX && emit_lods) {
                cgltf_free(data);
                return ImportError("skin.lod.chain", "Supply authored levels without --emit-lods.");
            }
            const bool ok = process_skinned_gltf(data,
                                                 input_path,
                                                 output_path,
                                                 skinRole,
                                                 skinLevels,
                                                 skinnedMorph,
                                                 emit_lods,
                                                 leafLight);
            cgltf_free(data);
            return ok;
        }
    }

    if (skinRole != UINT32_MAX) {
        cgltf_free(data);
        return ImportError("skin.lod.role", "A body_role requires skinned geometry.");
    }
    std::vector<GlassImport::Material> optics(data->materials_count);
    if (!GlassImport::Read({data->json, data->json_size}, data->textures_count, optics, kit)) {
        cgltf_free(data);
        return ImportError("material.glass_volume",
                           "Invalid static glass extensions, maps or factors.");
    }
    std::vector<StaticInstance> instances;
    if (!CollectStaticInstances(data, instances)) {
        cgltf_free(data);
        return false;
    }
    std::vector<Vertex> master_raw_vertices;
    std::vector<uint32_t> master_indices;
    std::vector<Luminumbra::Kit::LodPrimitive> primitives;
    Luminumbra::Kit::LodSurface surface;
    bool selected_material = false;
    bool mixed = false;
    // --primitive keeps identifying a source mesh primitive, independently of
    // node traversal order. Every selected instance of that primitive is baked.
    std::vector<size_t> primitiveOffsets(data->meshes_count, 0);
    for (size_t i = 1; i < data->meshes_count; ++i)
        primitiveOffsets[i] = primitiveOffsets[i - 1] + data->meshes[i - 1].primitives_count;
    for (const auto& instance : instances) {
        const size_t meshIndex = static_cast<size_t>(instance.mesh - data->meshes);
        for (size_t i = 0; i < instance.mesh->primitives_count; ++i) {
            const size_t primitiveIndex = primitiveOffsets[meshIndex] + i;
            if (g_only_primitive >= 0 && primitiveIndex != static_cast<size_t>(g_only_primitive))
                continue;
            if (prefabUv >= 0) {
                // A prefab instances this local draw and applies its own texture transform.
                // Read the streams from the pinned GLB once, even for repeated nodes.
                if (!primitives.empty()) {
                    continue;
                }
                auto local = instance.mesh->primitives[i];
                local.material = nullptr;
                if (!AppendStaticPrimitive(local,
                                           StaticInstance{instance.mesh},
                                           primitiveIndex,
                                           master_raw_vertices,
                                           master_indices,
                                           prefabUv,
                                           wind)) {
                    cgltf_free(data);
                    return false;
                }
                primitives.push_back({master_raw_vertices.size(), master_indices.size(), -1});
                continue;
            }
            LMeshMaterial part;
            const auto* source = instance.mesh->primitives[i].material;
            const auto properties =
                source ? optics[cgltf_material_index(data, source)] : GlassImport::Material{};
            if (!StaticMaterialFor(source, part, kit)) {
                cgltf_free(data);
                return false;
            }
            if (properties.optics.transmission > 0 && part.base_color[3] <= 0) {
                cgltf_free(data);
                return ImportError("material.glass_volume", "Expected positive glass coverage.");
            }
            LMeshMaps maps;
            if (kit && source && (part != LMeshMaterial{} || source->emissive_texture.texture)) {
                const auto& base = source->pbr_metallic_roughness.base_color_texture;
                const auto& emission = source->emissive_texture;
                if (base.texture && emission.texture && base.texcoord != emission.texcoord) {
                    cgltf_free(data);
                    return ImportError("material.uv", "Base and emission maps need one UV set.");
                }
                maps.roles = (base.texture ? LMeshMaps::kBase : 0u) |
                             (emission.texture ? LMeshMaps::kEmissive : 0u);
                if (maps.roles)
                    maps.material = static_cast<std::uint32_t>(cgltf_material_index(data, source));
            }
            if (selected_material && (part != surface.material ||
                                      properties.optics != surface.glass || maps != surface.maps)) {
                mixed = true;
                if (!kit && !emit_lods) {
                    cgltf_free(data);
                    return ImportError(
                        "material.mixed",
                        "Use --primitive to compile distinct kit materials separately.");
                }
            }
            surface = {part, properties.optics, maps};
            selected_material = true;
            if (!AppendStaticPrimitive(instance.mesh->primitives[i],
                                       instance,
                                       primitiveIndex,
                                       master_raw_vertices,
                                       master_indices,
                                       properties.uv,
                                       wind,
                                       maps.roles == LMeshMaps::kEmissive,
                                       leafLight)) {
                cgltf_free(data);
                return false;
            }
            if (lods || linked) {
                primitives.push_back({master_raw_vertices.size(),
                                      master_indices.size(),
                                      source ? static_cast<int>(source - data->materials) : -1});
            }
        }
    }

    if (master_raw_vertices.empty()) {
        std::cerr << "Error: No valid primitives found in " << input_path << std::endl;
        cgltf_free(data);
        return false;
    }

    cgltf_free(data);
    // One LMS4 record describes one surface. Multi-draw kits keep their
    // separate prefab/range bindings. Never apply the last slot to every draw.
    if (mixed || linked || emit_lods || (kit && (streams.wind || g_bake_wear)))
        surface = {};
    if (lods)
        lods->surface = surface;
    LibraryLodStage stage;
    std::string mesh_path = output_path;
    if (linked && lods && !stage.Begin(mesh_path, *lods))
        return false;
    if (lods && !Luminumbra::Kit::GenerateLods(
                    mesh_path, master_raw_vertices, master_indices, primitives, *lods))
        return false;

    // Now, run the optimization pipeline on the combined geometry
    std::vector<unsigned int> remap(master_raw_vertices.size());
    size_t unique_vertex_count = meshopt_generateVertexRemap(remap.data(),
                                                             master_indices.data(),
                                                             master_indices.size(),
                                                             master_raw_vertices.data(),
                                                             master_raw_vertices.size(),
                                                             sizeof(Vertex));

    std::vector<uint32_t> optimized_indices(master_indices.size());
    meshopt_remapIndexBuffer(
        optimized_indices.data(), master_indices.data(), master_indices.size(), remap.data());

    std::vector<Vertex> optimized_vertices(unique_vertex_count);
    meshopt_remapVertexBuffer(optimized_vertices.data(),
                              master_raw_vertices.data(),
                              master_raw_vertices.size(),
                              sizeof(Vertex),
                              remap.data());

    // Cache and overdraw passes reorder triangles. Never move a triangle
    // through a library draw boundary. Vertex fetch preserves index order.
    if (linked && primitives.size() > 1) {
        if (g_max_tris && optimized_indices.size() / 3 > g_max_tris) {
            return ImportError("matlib.lod", "Simplify separate material ranges with --primitive.");
        }
    } else {
        meshopt_optimizeVertexCache(optimized_indices.data(),
                                    optimized_indices.data(),
                                    optimized_indices.size(),
                                    unique_vertex_count);
        meshopt_optimizeOverdraw(optimized_indices.data(),
                                 optimized_indices.data(),
                                 optimized_indices.size(),
                                 &optimized_vertices[0].pos[0],
                                 unique_vertex_count,
                                 sizeof(Vertex),
                                 1.05f);
    }
    meshopt_optimizeVertexFetch(optimized_vertices.data(),
                                optimized_indices.data(),
                                optimized_indices.size(),
                                optimized_vertices.data(),
                                unique_vertex_count,
                                sizeof(Vertex));

    // optional decimation to a triangle budget (LOD0). Photogrammetry/SpeedTree
    // exports can be millions of tris (a scanned tree can exceed 2M); at instance scale
    // that is a vertex/overdraw bomb with no LOD. meshopt_simplify collapses toward
    // the target while bounding the geometric error and preserving the UV seams;
    // we then re-optimize and COMPACT the vertex buffer so the written mesh is tight.
    if (g_max_tris > 0 && optimized_indices.size() / 3 > g_max_tris) {
        const size_t target_index_count = g_max_tris * 3;
        std::vector<unsigned int> simplified(optimized_indices.size());
        float result_error = 0.0f;
        // Sparse computes relative error against the referenced subset extents.
        // Preserve disconnected components. Topology and error limits may stop
        // above the target; record actual counts instead of pruning canopy coverage.
        if (streams.growth) {
            if (!Luminumbra::Kit::SimplifyGrowth(optimized_vertices,
                                                 optimized_indices,
                                                 target_index_count,
                                                 simplified,
                                                 result_error)) {
                return ImportError("kit.lod.boundary", "Cannot preserve plant borders and seams.");
            }
        } else {
            const auto count = meshopt_simplify(simplified.data(),
                                                optimized_indices.data(),
                                                optimized_indices.size(),
                                                &optimized_vertices[0].pos[0],
                                                unique_vertex_count,
                                                sizeof(Vertex),
                                                target_index_count,
                                                /*target_error*/ 0.10f,
                                                meshopt_SimplifySparse,
                                                &result_error);
            simplified.resize(count);
        }
        optimized_indices.swap(simplified);
        if (linked)
            primitives.front().indexEnd = optimized_indices.size();
        meshopt_optimizeVertexCache(optimized_indices.data(),
                                    optimized_indices.data(),
                                    optimized_indices.size(),
                                    unique_vertex_count);
        const size_t new_vertex_count = meshopt_optimizeVertexFetch(optimized_vertices.data(),
                                                                    optimized_indices.data(),
                                                                    optimized_indices.size(),
                                                                    optimized_vertices.data(),
                                                                    unique_vertex_count,
                                                                    sizeof(Vertex));
        optimized_vertices.resize(new_vertex_count);
        unique_vertex_count = new_vertex_count;
        std::cout << "  - Simplified to " << (optimized_indices.size() / 3) << " tris (target "
                  << g_max_tris << ", rel error " << result_error << ")" << std::endl;
    }

    if (!WriteStaticMeshFile(mesh_path,
                             optimized_vertices,
                             optimized_indices,
                             surface,
                             write_texture_index,
                             streams))
        return false;
    if (!bindings.Write(mesh_path, library.pin, primitives, optimized_indices.size()))
        return ImportError("mesh.output", "Failed to write static mesh or material bindings.");
    if (linked && lods) {
        for (auto level = lods->firstGenerated; level < lods->levels.size(); ++level) {
            const auto path =
                Luminumbra::Rendering::LodMeshPath(mesh_path, static_cast<int>(level));
            const auto& measured = lods->levels[level];
            if (!bindings.Write(path, library.pin, measured.draws, measured.triangles * 3))
                return ImportError("mesh.output", "Failed to write LOD material bindings.");
        }
        if (!stage.Publish())
            return false;
    }
    std::cout << "Successfully processed '" << input_path << "' -> '" << output_path << "'"
              << std::endl;
    std::cout << "  - Vertices: " << master_raw_vertices.size() << " -> " << unique_vertex_count
              << std::endl;
    std::cout << "  - Indices: " << optimized_indices.size() << std::endl;

    return true;
}

bool Luminumbra::Kit::WriteStaticMesh(const std::string& output_path,
                                      std::span<const LodVertex> optimized_vertices,
                                      std::span<const uint32_t> optimized_indices,
                                      VertexStreams streams,
                                      const LodSurface& surface) {
    return WriteStaticMeshFile(
        output_path, optimized_vertices, optimized_indices, surface, false, streams);
}

bool process_gltf_checked(const std::string& input_path, const std::string& output_path) {
    return ProcessMesh(input_path, output_path, false);
}

void process_gltf(const std::string& input_path, const std::string& output_path) {
    (void)process_gltf_checked(input_path, output_path);
}

int main(int argc, char* argv[]) {
    if (argc > 1 && (std::string_view(argv[1]) == "--decode-ktx2" ||
                     std::string_view(argv[1]) == "--encode-ktx2"))
        return Luminumbra::Kit::TextureCommand(argc, argv) ? 0 : 1;
    g_only_primitive = -1;
    g_max_tris = 0;
    g_bake_wear = false;
    WindOnly() = false;
    if (argc >= 4 && std::string_view(argv[3]) == "--kit-manifest") {
        Luminumbra::Kit::LibraryOptions materials;
        const bool withLibrary = argc == 10 && std::string_view(argv[6]) == "--matlib";
        if (withLibrary) {
            materials = {argv[7], argv[8], argv[9]};
        } else if (argc != 6) {
            std::cerr << "Expected --kit-manifest SHA256 REGISTRY [--matlib DIR SHA256 REGISTRY]\n";
            return 1;
        }
        const auto compile = [&materials](const std::string& input,
                                          const std::string& output,
                                          bool kit,
                                          Luminumbra::Kit::LodBuild* lods) {
            return ProcessMesh(input, output, kit, lods, materials);
        };
        const bool compiled = Luminumbra::Kit::CompileKit(
            argv[1], argv[2], argv[4], argv[5], withLibrary, compile);
        return compiled ? 0 : 1;
    }
    if (argc < 3) {
        std::cerr << "Usage: AssetProcessor.exe <input.glb|input.png> "
                     "<output.lmesh|output.ltex|output.lmorph> "
                     "[target_size] [--preview-png] [--max-tris N]"
                  << std::endl;
        std::cerr << "  --matlib DIR SHA256 REGISTRY: resolve static kit materials and write "
                     "a .matlib.json companion for each library mesh, including emitted LODs\n";
        std::cerr << "       asset_processor <kit-dir> <output-dir> --kit-manifest <sha256> "
                     "<physical_materials.json> [--matlib DIR SHA256 REGISTRY]\n"
                     "  --matlib in manifest mode requires a part with plant_growth.\n";
        std::cerr
            << "  --skinned-morph [--emit-lods]: compile named skinned GLB targets to .lmesh\n";
        std::cerr << "  --kit --emit-lods: generate static kit LOD1 through LOD4 from LOD0\n";
        std::cerr << "  --kit --plant-manifest FILE: compile a pinned plant stage GLB\n";
        std::cerr << "  --primitive N --prefab-uv SET: local draw of a pinned growing stage\n";
        std::cerr << "  --kit: enforce kit material rules for mesh or morph output, or compile "
                     "material bindings to .finishes.json\n";
        std::cerr << "  --encode-kit or --decode-kit: transcode kit geometry to a GLB. "
                     "Keep growing stages uncompressed in one embedded GLB buffer.\n";
        std::cerr << "  --texture-mode bc|basis: with --kit, write direct BC (default) or Basis "
                     "Universal KTX2 maps\n";
        std::cerr << "  --decode-ktx2|--encode-ktx2 KIND INPUT OUTPUT: transcode one kit map\n";
        std::cerr << "  --max-tris N: for.lmesh output, simplify toward N triangles, bounded by "
                     "topology and error (LOD0)"
                  << std::endl;
        std::cerr << "  --emit-lods: for.lmesh output, also write coarser <stem>.lod1.lmesh /"
                     " <stem>.lod2.lmesh distance LODs (render-only; renderer falls back to LOD0"
                     " if absent)"
                  << std::endl;
        std::cerr
            << "  --primitive N: for.lmesh output, export ONLY global primitive N (per-part split"
               " of a multi-material asset) using that part's own UV set"
            << std::endl;
        std::cerr << "  --leaf-light: for canopy leaves, keep COLOR_0 alpha as the light a leaf "
                     "passes\n";
        std::cerr << "  target_size: for.ltex output, resize the source to N x N before mipping "
                     "(0 / omitted = native)"
                  << std::endl;
        std::cerr << "  --preview-png: for.ltex output, also write a sibling <stem>.png of the "
                     "(resized) mip-0 image"
                  << std::endl;
        std::cerr
            << "  --srgb: filter color mips in linear light\n"
               "  --linear: filter non-color data without gamma conversion\n"
               "  --normal-map: filter linear normals and renormalize\n"
               "  --alpha-mask <image>: merge an opacity map and preserve cutout coverage\n"
               "  --alpha-cutoff <0..1>: preserve inline RGBA cutout coverage at this threshold\n";
        return 1;
    }

    const std::string output_path = argv[2];
    auto ends_with = [](const std::string& s, const std::string& suffix) {
        if (s.size() < suffix.size())
            return false;
        return std::equal(suffix.rbegin(), suffix.rend(), s.rbegin(), [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    };

    if (argc >= 4 && std::string_view(argv[3]) == "--skinned-morph") {
        const bool lods = argc == 5 && std::string_view(argv[4]) == "--emit-lods";
        if (!output_path.ends_with(".lmesh") || (argc != 4 && !lods)) {
            return 1;
        }
        return ProcessMesh(argv[1], output_path, false, nullptr, {}, lods, true) ? 0 : 1;
    }

    if (argc == 4 && ends_with(output_path, ".glb")) {
        const std::string_view mode(argv[3]);
        if (mode == "--encode-kit" || mode == "--decode-kit")
            return Luminumbra::Kit::TranscodeGeometry(argv[1], argv[2], mode == "--encode-kit") ? 0
                                                                                                : 1;
    }

    if (ends_with(output_path, ".lmorph")) {
        const bool kit = (argc == 4 || argc == 6) && std::string(argv[3]) == "--kit";
        if (argc == 6 && (std::string(argv[4]) != "--texture-mode" || !ParseTextureMode(argv[5])))
            return 1;
        if (argc != 3 && !kit) {
            std::cerr
                << "Error: The static morph profile accepts no LOD/texture/primitive switches\n";
            return 1;
        }
        MorphMaterialCheck check;
        if (kit)
            check = [&](const cgltf_data& data) {
                return Luminumbra::Kit::ValidateKitMaterials(data) &&
                       Luminumbra::Kit::WriteKitTextures(data, output_path, g_texture_mode);
            };
        return process_morph_gltf_checked(argv[1], output_path, check) ? 0 : 1;
    }

    if (ends_with(output_path, ".ltex")) {
        uint32_t target_size = 0;
        bool emit_preview_png = false;
        bool normal_map = false;
        bool material_mips = false;
        bool linear_data = false;
        float alpha_cutoff = -1;
        std::string alpha_mask;
        for (int a = 3; a < argc; ++a) {
            const std::string arg = argv[a];
            if (arg == "--preview-png") {
                emit_preview_png = true;
            } else if (arg == "--linear") {
                linear_data = true;
            } else if (arg == "--srgb") {
                material_mips = true;
            } else if (arg == "--normal-map") {
                normal_map = true;
            } else if (arg == "--alpha-mask" && a + 1 < argc) {
                alpha_mask = argv[++a];
            } else if (arg == "--alpha-cutoff" && a + 1 < argc) {
                try {
                    const std::string value = argv[++a];
                    size_t consumed = 0;
                    alpha_cutoff = std::stof(value, &consumed);
                    if (consumed != value.size() || !std::isfinite(alpha_cutoff) ||
                        alpha_cutoff < 0 || alpha_cutoff > 1)
                        throw std::invalid_argument("cutoff");
                } catch (...) {
                    std::cerr << "Error: --alpha-cutoff needs a finite number in [0, 1]"
                              << std::endl;
                    return 1;
                }
            } else {
                try {
                    target_size = static_cast<uint32_t>(std::stoul(arg));
                } catch (...) {
                    std::cerr << "Error: unrecognized argument '" << arg << "'" << std::endl;
                    return 1;
                }
            }
        }
        if (target_size > 16384) {
            std::cerr << "Error: target size exceeds 16384" << std::endl;
            return 1;
        }
        return process_material_texture_with_cutoff(argv[1],
                                                    output_path,
                                                    target_size,
                                                    emit_preview_png,
                                                    normal_map,
                                                    alpha_mask,
                                                    material_mips,
                                                    linear_data,
                                                    alpha_cutoff)
                   ? 0
                   : 1;
    }

    // optional triangle budget for the static (.lmesh) path. --max-tris N
    // decimates the combined mesh to <= N triangles (LOD0). Used to bring
    // photogrammetry/SpeedTree exports down to an instanceable poly count.
    size_t max_tris = 0;
    // tree rendering (tree rendering): --emit-lods also writes coarser LOD variants
    // ("<stem>.lod1.lmesh", "<stem>.lod2.lmesh") next to the LOD0 output by
    // re-running the SAME meshopt decimation path at successively smaller triangle
    // budgets. The renderer (Luminumbra::Rendering::LodMeshPath / SelectTreeLod)
    // picks these by camera distance; missing variants fall back to LOD0. This is
    // a render-only optimization and does not change the LOD0 output.
    Luminumbra::Kit::LibraryOptions library;
    std::string plantManifest;
    int prefabUv = -1;
    bool kit = false;
    bool texture_mode = false;
    bool emit_lods = false;
    bool leaf_light = false;
    for (int a = 3; a < argc; ++a) {
        const std::string arg = argv[a];
        if (arg == "--max-tris" && a + 1 < argc) {
            try {
                max_tris = static_cast<size_t>(std::stoull(argv[++a]));
            } catch (...) {
                std::cerr << "Error: --max-tris needs an integer" << std::endl;
                return 1;
            }
        } else if (arg == "--primitive" && a + 1 < argc) {
            try {
                g_only_primitive = std::stoi(argv[++a]);
            } catch (...) {
                std::cerr << "Error: --primitive needs an integer" << std::endl;
                return 1;
            }
        } else if (arg == "--matlib" && a + 3 < argc && library.directory.empty()) {
            library = {argv[a + 1], argv[a + 2], argv[a + 3]};
            a += 3;
        } else if (arg == "--kit") {
            kit = true;
        } else if (arg == "--plant-manifest" && a + 1 < argc && plantManifest.empty()) {
            plantManifest = argv[++a];
        } else if (arg == "--prefab-uv" && a + 1 < argc && prefabUv < 0) {
            const std::string_view value(argv[++a]);
            if (value.size() != 1 || value.front() < '0' || value.front() > '7') {
                ImportError("kit.plant", "Expected a prefab UV set from 0 through 7.");
                return 1;
            }
            prefabUv = value.front() - '0';
        } else if (arg == "--texture-mode" && a + 1 < argc) {
            if (!ParseTextureMode(argv[++a]))
                return 1;
            texture_mode = true;
        } else if (arg == "--emit-lods") {
            emit_lods = true;
        } else if (arg == "--bake-wear") {
            g_bake_wear = true;
        } else if (arg == "--wind") {
            WindOnly() = true;
        } else if (arg == "--leaf-light") {
            leaf_light = true;
        } else {
            std::cerr << "Error: unrecognized argument '" << arg << "'" << std::endl;
            return 1;
        }
    }
    if (!plantManifest.empty() && !kit) {
        ImportError("kit.plant", "--plant-manifest requires --kit.");
        return 1;
    }
    if (prefabUv >= 0 &&
        (plantManifest.empty() || g_only_primitive < 0 || emit_lods || max_tris || g_bake_wear ||
         !library.directory.empty() || !output_path.ends_with(".lmesh"))) {
        ImportError("kit.plant", "Use --prefab-uv with a pinned plant and --primitive.");
        return 1;
    }
    if (output_path.ends_with(".finishes.json") &&
        (!kit || argc != (plantManifest.empty() ? 4 : 6))) {
        ImportError("kit.finish", "Use --kit with an optional --plant-manifest for finishes.");
        return 1;
    }
    if (texture_mode && !kit) {
        std::cerr << "Error: --texture-mode needs --kit" << std::endl;
        return 1;
    }
    if (leaf_light && (kit || g_bake_wear || !output_path.ends_with(".lmesh"))) {
        std::cerr << "Error: --leaf-light is for the .lmesh leaves of a canopy tree" << std::endl;
        return 1;
    }
    if (kit && emit_lods && (max_tris || !output_path.ends_with(".lmesh"))) {
        std::cerr << "kit.lod: use an unmodified LOD0 and a .lmesh output\n";
        return 1;
    }
    g_max_tris = max_tris;
    if (kit && (emit_lods || !plantManifest.empty())) {
        Luminumbra::Kit::LodBuild build;
        std::vector<std::uint8_t> storage;
        if (!plantManifest.empty() &&
            !Luminumbra::Kit::LoadPlantMember(argv[1], plantManifest, storage, build)) {
            return 1;
        }
        if (!emit_lods) {
            build.firstGenerated = build.levels.size();
        }
        if (prefabUv >= 0 && !build.streams.growth) {
            ImportError("kit.plant", "Plant prefab draws require grows: true.");
            return 1;
        }
        build.prefabUv = prefabUv;
        return ProcessMesh(argv[1], output_path, true, &build, library) ? 0 : 1;
    }
    if (!library.directory.empty() && !kit) {
        std::cerr << "Error: --matlib requires --kit" << std::endl;
        return 1;
    }
    if (!ProcessMesh(argv[1], output_path, kit, nullptr, library, emit_lods, false, leaf_light))
        return 1;

    if (emit_lods) {
        // Derive "<stem>.lodN.lmesh" from the LOD0 output path (matches the
        // renderer's LodMeshPath naming). LOD0 = the just-written output. LOD1/LOD2
        // are coarser triangle budgets relative to LOD0's effective budget; if no
        // --max-tris was given we fall back to fixed, modest budgets so distant
        // foliage still drops a large share of its triangles.
        const std::string kExt = ".lmesh";
        std::string stem = output_path;
        if (stem.size() >= kExt.size() &&
            stem.compare(stem.size() - kExt.size(), kExt.size(), kExt) == 0) {
            stem = stem.substr(0, stem.size() - kExt.size());
        }
        const size_t base_budget = (max_tris > 0) ? max_tris : 20000;
        const size_t lod_budgets[2] = {base_budget / 2, base_budget / 6};
        for (int lod = 1; lod <= 2; ++lod) {
            const size_t budget = lod_budgets[lod - 1];
            g_max_tris = (budget > 0) ? budget : 1;
            const std::string lod_path = stem + ".lod" + std::to_string(lod) + kExt;
            std::cout << "Emitting LOD" << lod << " (target " << g_max_tris << " tris) -> '"
                      << lod_path << "'" << std::endl;
            if (!ProcessMesh(
                    argv[1], lod_path, kit, nullptr, library, emit_lods, false, leaf_light))
                return 1;
        }
    }
    return 0;
}
