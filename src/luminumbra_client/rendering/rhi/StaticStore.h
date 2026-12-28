#pragma once

#include "../TexturePool.h"
#include "../passes/StaticDrawPass.h"
#include "../static_scene/StaticFinishLod.h"
#include "../static_scene/StaticGrain.h"
#include "MaterialMips.h"
#include "Program.h"
#include "StaticDraw.h"
#include "authoring/GlassOptics.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// The part of the static encoders that no graphics API touches: the checks, the cache
// of meshes and images that a snapshot needs, and the parameters of each draw.
namespace Luminumbra::Rendering::Rhi::StaticScenes {

// The numbers of glTF, which are those of OpenGL.
inline constexpr std::uint32_t filter_nearest = 0x2600, filter_linear = 0x2601,
                               filter_nearest_mip_nearest = 0x2700,
                               filter_linear_mip_nearest = 0x2701,
                               filter_nearest_mip_linear = 0x2702,
                               filter_linear_mip_linear = 0x2703, wrap_repeat = 0x2901,
                               wrap_clamp = 0x812F, wrap_mirror = 0x8370;

inline void Require(bool condition, const char* message) {
    if (!condition)
        throw std::invalid_argument(message);
}

inline constexpr std::array<const char*, 5> sampler_names{
    "u_baseColor", "u_metallicRoughness", "u_normalMap", "u_occlusion", "u_emissive"};
inline constexpr std::array<const char*, kStaticTextureCount> uv_names{
    "u_uv[0]", "u_uv[1]", "u_uv[2]", "u_uv[3]", "u_uv[4]", "u_uv[5]", "u_uv[6]"};
// Snapshot on unit 0. Normal and occlusion are unused in the forward glass pass.
inline constexpr std::array<unsigned, kStaticTextureCount> glass_units{1, 3, 0, 0, 2, 4, 5};
inline constexpr std::array<const char*, kStaticTextureCount> glass_sampler_names{
    "u_baseColor",
    "u_metallicRoughness",
    "",
    "",
    "u_emissive",
    "u_thicknessMap",
    "u_transmissionMap"};

// Mark only entries touched by the current snapshot. A failed preflight or
// upload discards new objects, retaining every previously published resource.
struct Residency {
    bool resident = false, used = false;
    Residency() = default;
    Residency(const Residency&) = delete;
    Residency& operator=(const Residency&) = delete;
};
struct MeshEntry : Residency {
    bool has_wear = false, has_wind = false;
    float metres_per_uv = 0;
    std::shared_ptr<const StaticMesh> source;
};
struct PooledTexture : Residency {
    TextureDemand demand;
    unsigned first = 0;
};
struct TextureEntry : PooledTexture {
    std::shared_ptr<const StaticTexture> source;
};
struct LibraryEntry : PooledTexture {
    std::shared_ptr<const StaticTextureArray> source;
};

// The library carries only level zero. Filter colour in linear light when the
// budget drops the largest levels, without first allocating the full array.
inline std::vector<std::uint8_t> reduced_colour(const StaticTextureArray& source, unsigned first) {
    const auto linear = [] {
        std::array<double, 256> table{};
        for (std::size_t i = 0; i < table.size(); ++i) {
            const auto v = static_cast<double>(i) / 255;
            table[i] = v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
        }
        return table;
    }();
    std::vector<std::uint8_t> reduced;
    const auto stride = 1u << first;
    const auto width = source.edge;
    const auto edge = width >> first;
    const auto& pixels = source.base_srgb8_alpha8;
    reduced.reserve(source.entries * edge * edge * 4u);
    for (std::size_t layer = 0; layer < source.entries; ++layer) {
        for (unsigned y = 0; y < width; y += stride) {
            for (unsigned x = 0; x < width; x += stride) {
                std::array<double, 4> sum{};
                for (unsigned j = y; j < y + stride; ++j) {
                    for (unsigned i = x; i < x + stride; ++i) {
                        const auto start = ((layer * width + j) * width + i) * 4u;
                        for (unsigned k = 0; k < 3; ++k) {
                            sum[k] += linear[pixels[start + k]];
                        }
                        sum[3] += pixels[start + 3];
                    }
                }
                const double count = static_cast<double>(stride * stride);
                for (unsigned k = 0; k < 3; ++k) {
                    const auto v = sum[k] / count;
                    const auto encoded =
                        v <= .0031308 ? 12.92 * v : 1.055 * std::pow(v, 1. / 2.4) - .055;
                    reduced.push_back(static_cast<std::uint8_t>(std::lround(255 * encoded)));
                }
                reduced.push_back(static_cast<std::uint8_t>(std::lround(sum[3] / count)));
            }
        }
    }
    return reduced;
}

// Even data layers carry normal and height, odd layers carry ORM.
template<class Write>
void library_data(const StaticTextureArray& source, unsigned first, Write write) {
    const auto bytes = std::size_t{4} * source.edge * source.edge;
    for (std::uint32_t layer = 0; layer < 2 * source.entries; ++layer) {
        const auto pixels = std::span(source.data_rgba8).subspan(layer * bytes, bytes);
        const auto map = layer % 2 == 0 ? MaterialMap::Normal : MaterialMap::Surface;
        const auto upload = [&](auto level, auto side, auto data) {
            write(layer, level, side, data);
            return true;
        };
        Require(material_levels(pixels, source.edge, map, first, upload),
                "Invalid material library mip chain");
    }
}

using SamplerKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
inline float Value(double value) {
    Require(std::isfinite(value) && std::abs(value) <= 1e6,
            "Static draw scalar outside GPU profile bounds");
    return static_cast<float>(value);
}

inline void validate_mesh(const StaticMesh& mesh) {
    Require(!mesh.vertices.empty() && mesh.vertices.size() <= 4000000 && !mesh.indices.empty() &&
                mesh.indices.size() <= 12000000 && mesh.indices.size() % 3 == 0,
            "Unsupported static mesh extent");
    Require(mesh.wear.empty() || mesh.wear.size() == mesh.vertices.size(),
            "Static wear channel must match the vertex count");
    Require(mesh.wind.empty() || mesh.wind.size() == mesh.vertices.size(),
            "Static wind channel must match the vertex count");
    for (const auto& v : mesh.vertices) {
        for (const auto x : v.position)
            Value(x);
        for (const auto x : v.normal)
            Value(x);
        for (const auto x : v.uv)
            Value(x);
        Require(glm::length(glm::make_vec3(v.normal.data())) > 1e-8f,
                "Static mesh has zero normal");
    }
    for (auto index : mesh.indices)
        Require(index < mesh.vertices.size(), "Static mesh index outside vertices");
}

inline void validate_texture(const StaticTexture& texture) {
    Require(texture.encoding == StaticEncoding::Linear || texture.encoding == StaticEncoding::Srgb,
            "Unsupported static texture encoding");
    const auto storage = texture.storage;
    const bool linear = texture.encoding == StaticEncoding::Linear;
    Require(storage == StaticStorage::Rgba8 || storage == StaticStorage::Bc7 ||
                (linear && (storage == StaticStorage::Bc4 || storage == StaticStorage::Bc5 ||
                            storage == StaticStorage::Bc6h || storage == StaticStorage::Rgba16f)) ||
                (storage == StaticStorage::Bc1 && texture.encoding == StaticEncoding::Srgb),
            "Unsupported static texture storage");
    Require(texture.mips.size() <= 15, "Too many static texture mips");
    std::uint32_t width = texture.mips.front().width, height = texture.mips.front().height;
    Require(width > 0 && height > 0 && width <= 16384 && height <= 16384,
            "Unsupported static texture extent");
    const auto pixelBytes = storage == StaticStorage::Rgba8     ? 4ull
                            : storage == StaticStorage::Rgba16f ? 8ull
                                                                : 0ull;
    const auto blockBytes =
        storage == StaticStorage::Bc1 || storage == StaticStorage::Bc4 ? 8u : 16u;
    for (size_t i = 0; i < texture.mips.size(); ++i) {
        const auto& mip = texture.mips[i];
        const auto size = pixelBytes != 0 ? pixelBytes * width * height
                                          : ((width + 3) / 4) * ((height + 3) / 4) * blockBytes;
        Require(mip.width == width && mip.height == height && mip.rgba8.size() == size,
                "Static texture mip extent mismatch");
        if (i + 1 == texture.mips.size())
            Require(width == 1 && height == 1, "Incomplete static texture mip chain");
        else
            Require(width != 1 || height != 1, "Duplicate terminal static texture mip");
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
}

inline void validate_draw(const StaticDraw& draw) {
    Value(draw.story_origin_y);
    for (auto value : draw.model)
        Value(value);
    for (auto value : draw.normal)
        Value(value);
    const auto& material = *draw.material;
    Require(material.alpha_mode == StaticAlphaMode::Opaque ||
                material.alpha_mode == StaticAlphaMode::Mask ||
                material.alpha_mode == StaticAlphaMode::Blend,
            "Unsupported static alpha mode");
    Require(!material.library ||
                (material.alpha_mode != StaticAlphaMode::Blend && !material.glass.has_value()),
            "Material library arrays do not support blended glass");
    for (auto value : material.base_color)
        Require(Value(value) >= 0 && value <= 1, "Invalid base color factor");
    Require(material.emissive_strength >= 0 && material.emissive_strength <= 8,
            "Invalid emissive strength");
    for (auto value : material.emissive)
        Require(Value(value) >= 0 && value <= 1, "Invalid emissive factor");
    Require(Value(material.glow_intensity) >= 0 && material.glow_intensity <= 8 &&
                material.glow_pulse >= .9 && material.glow_pulse <= 1.1 &&
                material.glow_response >= 0 && material.glow_response <= 1,
            "Invalid glow profile");
    Require(
        (material.glow_intensity == 1 && material.glow_pulse == 1 && material.glow_response == 0) ||
            material.textures[4].texture,
        "Missing emission mask");
    for (auto value : {material.metallic,
                       material.roughness,
                       material.occlusion_strength,
                       material.alpha_cutoff})
        Require(Value(value) >= 0 && value <= 1, "Invalid static material scalar");
    for (const auto role : {StaticTextureRole::MetallicRoughness,
                            StaticTextureRole::Normal,
                            StaticTextureRole::Occlusion,
                            StaticTextureRole::Thickness,
                            StaticTextureRole::Transmission}) {
        const auto& texture = material.textures[static_cast<std::size_t>(role)].texture;
        Require(!texture || texture->encoding == StaticEncoding::Linear,
                "Static data maps require linear samples");
    }
    if (const auto& glass = material.glass) {
        Require(material.alpha_mode == StaticAlphaMode::Blend && !material.double_sided &&
                    material.metallic == 0 && material.base_color[3] > 0 &&
                    Authoring::ValidGlassOptics(*glass),
                "Invalid static glass optics");
    }
    Require(Value(material.normal_scale) >= 0, "Invalid normal scale");
    const glm::dmat4 world = glm::make_mat4(draw.model.data());
    const double determinant = glm::determinant(glm::dmat3(world));
    Require(world[0][3] == 0 && world[1][3] == 0 && world[2][3] == 0 && world[3][3] == 1 &&
                std::abs(determinant) > 1e-12 && (determinant < 0) == draw.reverse_front_face,
            "Invalid static affine matrix or mirrored winding");
    const glm::dmat3 normal = glm::transpose(glm::inverse(glm::dmat3(world)));
    for (size_t i = 0; i < 9; ++i)
        Require(std::abs(glm::value_ptr(normal)[i] - draw.normal[i]) <=
                    1e-6 * std::max(1.0, std::abs(glm::value_ptr(normal)[i])),
                "Static inverse-transpose normal differs from the full affine matrix");

    for (const auto& binding : material.textures) {
        Value(binding.rotation);
        for (double v : binding.offset)
            Value(v);
        for (double v : binding.scale)
            Value(v);
    }
}

// Only one layer can be active. Validate direct snapshot submissions before
// the first draw, just like the base material factors.
inline glm::vec4 finish_layer(const StaticFinish& f) {
    const auto scalar = [](double v, double low = 0, double high = 1) {
        Require(v >= low && v <= high, "Invalid static finish factor");
        return Value(v);
    };
    scalar(f.dielectric_f0, 0, .1);
    switch (f.kind) {
        case StaticFinishKind::Legacy:
        case StaticFinishKind::Glossy:
        case StaticFinishKind::Polished:
            return glm::vec4(0);
        case StaticFinishKind::Coat:
            return {scalar(f.coat), scalar(f.coat_roughness, .05, .45), 0, 0};
        case StaticFinishKind::Pearl:
            return {scalar(f.iridescence),
                    scalar(f.film_ior, 1.2, 1.8),
                    scalar(f.thickness_nm, 100, 800),
                    0};
        case StaticFinishKind::Sheen:
            return {scalar(f.sheen[0]),
                    scalar(f.sheen[1]),
                    scalar(f.sheen[2]),
                    scalar(f.sheen_roughness, .1)};
        case StaticFinishKind::Thin:
            return {scalar(f.transmission), 0, 0, 0};
        case StaticFinishKind::Subsurface: {
            // Constant optical path. Resolve attenuation once per draw so the
            // existing layer can carry RGB transmittance and the diffuse split.
            const float path = scalar(f.thickness, .001, .1) / scalar(f.attenuation_distance, .001);
            const auto tint = [&](double c) {
                return std::pow(scalar(c, .01), path);
            };
            return {tint(f.attenuation_color[0]),
                    tint(f.attenuation_color[1]),
                    tint(f.attenuation_color[2]),
                    scalar(f.transmission, .05, .8)};
        }
        case StaticFinishKind::Brushed:
            return {scalar(f.anisotropy), scalar(f.rotation, -6.283186, 6.283186), 0, 0};
    }
    throw std::invalid_argument("Unknown static finish");
}

inline void glass_parameters(ProgramHandle program, const StaticMaterial& material) {
    if (!material.glass.has_value()) {
        set_uniform(program, "u_glass", glm::vec4(0));
        return;
    }
    const auto& volume = *material.glass;
    set_uniform(program,
                "u_glass",
                Value(volume.transmission),
                Value(volume.ior),
                Value(volume.thickness),
                Value(volume.attenuation_distance));
    set_uniform(
        program, "u_attenuation", glm::vec3(glm::make_vec3(volume.attenuation_color.data())));
    set_uniform(program, "u_roughnessFactor", Value(material.roughness));
}

inline glm::mat3 uv_transform(const StaticTextureBinding& binding) {
    const float cosine = std::cos(Value(binding.rotation)),
                sine = std::sin(Value(binding.rotation));
    const float x = Value(binding.scale[0]), y = Value(binding.scale[1]);
    return {cosine * x,
            sine * x,
            0,
            -sine * y,
            cosine * y,
            0,
            Value(binding.offset[0]),
            Value(binding.offset[1]),
            1};
}

inline bool visible(const RenderView& view, const StaticBounds& bounds) {
    for (const auto& plane : view.frustum_planes()) {
        double distance = plane[3];
        for (unsigned axis = 0; axis < 3; ++axis)
            distance +=
                plane[axis] * (plane[axis] < 0 ? bounds.minimum[axis] : bounds.maximum[axis]);
        if (distance < 0)
            return false;
    }
    return true;
}

// Whether the caller wants to skip this draw because the camera cannot see it.
inline bool culled(const StaticBatch& batch, const StaticDraw& draw, const MeshEntry& mesh) {
    if (!batch.caller || !batch.caller->frustum_cull)
        return false;
    auto bounds = draw.world_bounds;
    if (mesh.has_wind) {
        // The largest sway of windSway() in static_asset.vert, rounded up.
        for (const std::size_t axis : {0U, 2U}) {
            bounds.minimum[axis] -= 0.1;
            bounds.maximum[axis] += 0.1;
        }
    }
    return !visible(batch.view, bounds);
}

inline void grain_parameters(ProgramHandle program,
                             const SurfaceStateModel::DetailParameters& grain) {
    set_uniform(
        program,
        "u_grainDetail",
        glm::vec4(grain.layer, grain.repeats_per_metre, grain.normal_scale, grain.roughness_scale));
    set_uniform(program,
                "u_grainRelief",
                glm::vec4(grain.mip_bias, grain.height_uv, grain.steps, grain.fade));
}

// Within one immutable snapshot the same material object resolves to the same
// maps, samplers and resident mips. Finish LOD, mesh channels and placement
// parameters still belong to each draw, even between identical materials.
template<class Prepared>
void draw_parameters(ProgramHandle program,
                     const StaticDraw& draw,
                     const Prepared& prepared,
                     StaticFinishLod finish,
                     std::uint64_t world_tick,
                     bool same_material = false) {
    const auto& material = *draw.material;
    set_uniform(program, "u_model", glm::mat4(glm::make_mat4(draw.model.data())));
    set_uniform(program, "u_normal", glm::mat3(glm::make_mat3(draw.normal.data())));
    const bool glass = history_class(draw) == HistoryClass::Transparent;
    if (!same_material) {
        set_uniform(program, "u_baseFactor", glm::vec4(glm::make_vec4(material.base_color.data())));
        set_uniform(
            program,
            "u_emissiveFactor",
            glm::vec3(glm::make_vec3(material.emissive.data())) *
                Value(material.emissive_strength * material.glow_intensity * material.glow_pulse));
    }
    if (glass) {
        glass_parameters(program, material);
    } else {
        if (!same_material) {
            const auto first = prepared.library ? prepared.library->first
                                                : prepared.bindings.front().texture->first;
            set_uniform(program, "u_firstMip", static_cast<float>(first));
            // static_asset.frag adds the base tag 1. Reserve 17 for living
            // emission, outside both the response [1,2] and finish [256,+) ranges.
            set_uniform(program,
                        "u_glowResponse",
                        material.living_glow ? 16.f : Value(material.glow_response));
            set_uniform(program, "u_metallicFactor", Value(material.metallic));
            set_uniform(program, "u_roughnessFactor", Value(material.roughness));
        }
        auto layer = prepared.finish;
        layer.x *= finish.layer_scale;
        set_uniform(program, "u_finishKind", static_cast<int>(finish.kind));
        if (!same_material) {
            set_uniform(program, "u_finishF0", Value(material.finish.dielectric_f0));
        }
        set_uniform(program, "u_finishLayer", layer);
        if (!same_material) {
            set_uniform(program, "u_normalScale", Value(material.normal_scale));
            set_uniform(program, "u_occlusionStrength", Value(material.occlusion_strength));
            set_uniform(program, "u_alphaCutoff", Value(material.alpha_cutoff));
            set_uniform(program, "u_mask", material.alpha_mode == StaticAlphaMode::Mask ? 1 : 0);
            set_uniform(program, "u_doubleSided", material.double_sided ? 1 : 0);
            // Library tiles carry RGB normals. Kit BC5 normals store only XY.
            const auto& normal = material.textures[2].texture;
            set_uniform(program,
                        "u_hasNormal",
                        prepared.library                        ? 1
                        : !normal                               ? 0
                        : normal->storage == StaticStorage::Bc5 ? 2
                                                                : 1);
            set_uniform(program,
                        "u_matlibEntry",
                        prepared.library ? static_cast<int>(material.library_entry) + 1 : 0);
            if (prepared.library) {
                set_uniform(program, "u_matlibStrip", material.strip_v[0], material.strip_v[1]);
            }
        }
        const auto& variation = draw.variation;
        set_uniform(program,
                    "u_propVariation",
                    glm::vec3(variation.tint, variation.dirt, variation.edgeWear));
        const auto story = draw.story.At(world_tick);
        set_uniform(
            program, "u_propStory", story.age / 255.f, story.neglect / 255.f, story.burn / 255.f);
        set_uniform(program,
                    "u_propMarks",
                    story.flood_line / 255.f,
                    story.FractureWeight(),
                    story.flags / 255.f,
                    Value(draw.story_origin_y));
        // Every part of one material gets its own share of the grime.
        const auto& state = draw.surface;
        const auto zone = SurfaceStateModel::Modulate(
            SurfaceStateModel::ZoneId(draw.material_id), state.grime, 0, 0);
        set_uniform(program,
                    "u_propState",
                    state.char_fraction,
                    state.ember_glow,
                    1.f - zone.albedo_scale,
                    zone.roughness_gain);
        set_uniform(program, "u_hasWind", prepared.mesh->has_wind);
        set_uniform(program, "u_hasWearBake", prepared.mesh->has_wear ? 1 : 0);
        const auto& wear = material.wear;
        // Library tiles can use world-space tint without a baked wear channel.
        const bool active = wear.enabled && (prepared.mesh->has_wear ||
                                             (prepared.library && wear.macro_amplitude > 0));
        set_uniform(program, "u_wearActive", active ? 1 : 0);
        if (active) {
            set_uniform(program,
                        "u_wearEdge",
                        glm::vec4(Value(wear.edge_gain),
                                  Value(wear.edge_threshold),
                                  Value(wear.grime_gain),
                                  Value(wear.grime_threshold)));
            set_uniform(program,
                        "u_wearLayer",
                        glm::vec4(Value(wear.layer_contrast),
                                  Value(wear.layer_height_influence),
                                  Value(wear.cavity_ao),
                                  Value(wear.macro_amplitude)));
            set_uniform(program,
                        "u_wearSurface",
                        glm::vec4(Value(wear.macro_scale),
                                  Value(wear.layer_roughness),
                                  Value(wear.layer_metallic),
                                  Value(wear.grime_roughness)));
            set_uniform(
                program, "u_wearLayerAlbedo", glm::vec3(glm::make_vec3(wear.layer_albedo.data())));
            set_uniform(
                program, "u_wearGrimeColor", glm::vec3(glm::make_vec3(wear.grime_color.data())));
        }
    }
    if (same_material) {
        return;
    }
    const auto count = glass ? glass_units.size() : sampler_names.size();
    for (size_t i = 0; !prepared.library && i < count; ++i) {
        if (glass && (!glass_units[i] || (glass_units[i] > 2 && !material.glass.has_value())))
            continue;
        set_uniform(program, uv_names[i], uv_transform(material.textures[i]));
    }
}

// What every draw of a batch shares.
inline void view_parameters(const StaticBatch& batch) {
    const auto program = batch.program;
    const auto& view = batch.view;
    set_uniform(program, "u_view", glm::make_mat4(view.view().data()));
    const auto* temporal =
        batch.caller && batch.caller->temporal ? &*batch.caller->temporal : nullptr;
    set_uniform(program,
                "u_projection",
                temporal ? temporal->projection : glm::make_mat4(view.projection().data()));
    set_uniform(program, "u_temporal", temporal != nullptr);
    // The immutable world precedes all moving equipment in submission order.
    set_uniform(program, "u_hasPreviousModel", 0);
    if (temporal) {
        set_uniform(program, "u_prev_view_proj", temporal->previous_view_projection);
        set_uniform(program,
                    "u_inv_screen_size",
                    1.0f / static_cast<float>(view.description().width),
                    1.0f / static_cast<float>(view.description().height));
        // Remove the NDC raster offset in clip space for both perspective and ortho views.
        auto current = temporal->projection;
        for (int column = 0; column < 4; ++column) {
            current[column].x -= temporal->jitter.x * current[column].w;
            current[column].y -= temporal->jitter.y * current[column].w;
        }
        set_uniform(program, "u_current_view_proj", current * glm::make_mat4(view.view().data()));
    }
    const auto wind =
        batch.caller && batch.caller->wind ? *batch.caller->wind : StaticWind{.strength = 0.0f};
    set_uniform(program, "u_time", wind.time);
    set_uniform(program, "u_prevTime", wind.previous_time);
    set_uniform(program, "u_windStrength", wind.strength);
    set_uniform(program, "u_normalView", glm::mat3(glm::make_mat4(view.view().data())));
    const auto specular_aa = batch.caller ? batch.caller->specular_aa : SpecularAntialiasing{};
    set_uniform(program, "u_mipDebug", batch.caller && batch.caller->texture_pool.debug);
    set_uniform(program, "u_specularAaVariance", specular_aa.variance);
    set_uniform(program, "u_specularAaThreshold", specular_aa.threshold);
}

// External inspection hosts request the unmodified authored chain.
inline TexturePoolConfig pool_of(const StaticBatch& batch) {
    return batch.caller ? batch.caller->texture_pool
                        : TexturePoolConfig{.budget = std::uint64_t{2048} * kTextureMiB};
}

// Gpu names the four objects of a backend. Each extends the entry of its kind and frees
// what it owns when it goes. Images and samplers can exchange their handles.
template<class Gpu>
struct Store {
    using MeshObject = typename Gpu::Mesh;
    using TextureObject = typename Gpu::Texture;
    using LibraryObject = typename Gpu::Library;
    using SamplerObject = typename Gpu::Sampler;
    struct Binding {
        TextureObject* texture;
        SamplerObject* sampler;
    };
    struct Prepared {
        glm::vec4 finish{};
        SurfaceStateModel::Grain grain = SurfaceStateModel::Grain::None;
        MeshObject* mesh;
        std::array<Binding, kStaticTextureCount> bindings{};
        LibraryObject* library = nullptr;
        SamplerObject* library_sampler = nullptr;
    };

    TextureObject white;
    std::vector<TextureDemand*> requests;
    TextureResidency residency;
    std::map<std::string, MeshObject> meshes;
    std::map<std::string, TextureObject> textures;
    std::map<std::string, LibraryObject> libraries;
    std::map<SamplerKey, SamplerObject> samplers;
    // Prepared pointers refer to stable map nodes, never to caller storage.
    // Compare snapshot ownership, since revisions can repeat across scenes.
    std::weak_ptr<const StaticDrawSnapshot> generation;
    std::vector<Prepared> prepared;
    std::set<std::string> guessed_grains; // Logged once each.
    std::vector<std::size_t> blended;
    std::size_t blended_indices = 0;

    // Only resident objects need an undo record. Fresh map nodes own even a
    // partially created GPU object and are erased together on any failure.
    template<class Object>
    struct Replacements {
        std::vector<std::pair<Object*, std::unique_ptr<Object>>> saved;

        static void exchange(Object& item, Object& other) {
            item.swap_handles(other);
            if constexpr (!std::is_same_v<Object, SamplerObject>)
                std::swap(item.first, other.first);
        }

        void replace(Object& item, const auto& upload) {
            if (!item.resident) {
                upload(item);
                return;
            }
            auto next = std::make_unique<Object>();
            upload(*next);
            auto& old = saved.emplace_back(&item, std::move(next));
            exchange(item, *old.second);
        }

        void restore() {
            for (auto& [item, old] : saved)
                exchange(*item, *old);
        }
    };

    struct UploadTransaction {
        Store& storage;
        const StaticPreparation batch;
        const bool changed;
        bool committed = false;
        TextureResidency next;
        Replacements<TextureObject> textures;
        Replacements<LibraryObject> libraries;
        Replacements<SamplerObject> samplers;
        std::vector<Prepared> previous;
        std::vector<std::size_t> blended;
        std::size_t indices = 0;

        UploadTransaction(Store& store, StaticPreparation input)
            : storage(store)
            , batch(input)
            , changed(store.generation.lock() != input.snapshot)
            , next(store.residency) {
            if (changed) {
                previous.swap(storage.prepared);
                blended.swap(storage.blended);
                indices = storage.blended_indices;
            }
        }

        UploadTransaction(const UploadTransaction&) = delete;
        UploadTransaction& operator=(const UploadTransaction&) = delete;

        void prepare(bool replay = false) {
            Require(!replay || !changed, "Replay requires resident static textures");
            if (changed)
                storage.prepare(batch.snapshot->draws);
        }

        void upload(Gpu gpu, bool reuse = false) {
            if (!changed && (reuse || !storage.needs_plan(batch.pool)))
                return;
            next = storage.plan(batch, changed);
            if (changed) {
                for (auto& [key, mesh] : storage.meshes) {
                    if (mesh.used && !mesh.resident) {
                        gpu.upload_mesh(mesh);
                        ++batch.stats.uploaded_meshes;
                    }
                }
            }
            const auto images = [&](auto& entries, auto& replacements, unsigned count) {
                for (auto& item : entries) {
                    auto& entry = item.second;
                    if (changed && !entry.used)
                        continue;
                    next.textures += count;
                    if (entry.resident && entry.first == entry.demand.first)
                        continue;
                    replacements.replace(entry, [&](auto& image) {
                        image.source = entry.source;
                        image.first = entry.demand.first;
                        gpu.upload_texture(image);
                    });
                    batch.stats.uploaded_textures += count;
                }
            };
            images(storage.textures, textures, 1);
            images(storage.libraries, libraries, 2);
            for (auto& [key, sampler] : storage.samplers) {
                if (sampler.resident && next.bias == storage.residency.bias)
                    continue;
                const auto [s, t, smaller, larger] = key;
                const StaticSampler descriptor{s, t, smaller, larger};
                samplers.replace(sampler, [&](auto& target) {
                    gpu.upload_sampler(target, descriptor, static_cast<float>(next.bias));
                });
            }
        }

        void commit() {
            storage.residency = batch.stats.residency = next;
            storage.generation = batch.snapshot;
            committed = true;
        }

        ~UploadTransaction() {
            storage.requests.clear();
            if (!committed) {
                textures.restore();
                libraries.restore();
                samplers.restore();
                if (changed) {
                    previous.swap(storage.prepared);
                    blended.swap(storage.blended);
                    storage.blended_indices = indices;
                }
            }
            if (!changed)
                return;
            const auto retire = [this](auto& entries, bool keep_unused = false) {
                for (auto it = entries.begin(); it != entries.end();) {
                    auto& item = it->second;
                    if (committed)
                        item.resident = keep_unused || item.used;
                    item.used = false;
                    if (item.resident)
                        ++it;
                    else
                        it = entries.erase(it);
                }
            };
            retire(storage.meshes);
            retire(storage.textures);
            retire(storage.libraries);
            retire(storage.samplers, true);
        }
    };

    MeshObject* mesh_for(const std::shared_ptr<const StaticMesh>& mesh) {
        Require(mesh && !mesh->identity.empty(), "Missing immutable static mesh identity");
        auto& result = meshes.try_emplace(mesh->identity).first->second;
        if (!result.source) {
            validate_mesh(*mesh);
            result.metres_per_uv = MetresPerUv(*mesh);
            result.source = mesh;
        } else {
            const auto& old = *result.source;
            Require(result.source == mesh ||
                        (old.vertices.size() == mesh->vertices.size() &&
                         old.indices == mesh->indices && old.wear == mesh->wear &&
                         old.wind == mesh->wind &&
                         std::memcmp(old.vertices.data(),
                                     mesh->vertices.data(),
                                     old.vertices.size() * sizeof(StaticVertex)) == 0),
                    "Static mesh identity reused for different bytes");
        }
        result.used = true;
        return &result;
    }

    TextureObject* texture_for(const std::shared_ptr<const StaticTexture>& texture) {
        if (!texture)
            return &white;
        Require(!texture->identity.empty() && !texture->mips.empty(),
                "Missing immutable static texture data");
        auto& result = textures.try_emplace(texture->identity).first->second;
        if (!result.source) {
            validate_texture(*texture);
            auto& demand = result.demand;
            const auto& top = texture->mips.front();
            demand.edge = std::max(top.width, top.height);
            for (const auto& mip : texture->mips)
                demand.bytes[demand.levels++] = mip.rgba8.size();
            result.source = texture;
        } else {
            const auto& old = *result.source;
            Require(old.encoding == texture->encoding && old.storage == texture->storage &&
                        old.mips.size() == texture->mips.size(),
                    "Static texture identity reused with a different format");
            if (result.source != texture)
                for (size_t i = 0; i < old.mips.size(); ++i)
                    Require(old.mips[i].width == texture->mips[i].width &&
                                old.mips[i].height == texture->mips[i].height &&
                                old.mips[i].rgba8 == texture->mips[i].rgba8,
                            "Static texture identity reused for different bytes");
        }
        result.used = true;
        return &result;
    }

    SamplerObject* sampler_for(const StaticSampler& sampler) {
        const SamplerKey key{
            sampler.wrap_s, sampler.wrap_t, sampler.min_filter, sampler.mag_filter};
        const auto wrap = [](auto value) {
            return value == wrap_repeat || value == wrap_clamp || value == wrap_mirror;
        };
        Require(wrap(sampler.wrap_s) && wrap(sampler.wrap_t), "Unsupported static sampler wrap");
        Require(sampler.mag_filter == filter_nearest || sampler.mag_filter == filter_linear,
                "Unsupported static sampler mag filter");
        Require(sampler.min_filter == filter_nearest || sampler.min_filter == filter_linear ||
                    (sampler.min_filter >= filter_nearest_mip_nearest &&
                     sampler.min_filter <= filter_linear_mip_linear),
                "Unsupported static sampler min filter");

        return &samplers.try_emplace(key).first->second;
    }

    LibraryObject* library_for(const StaticMaterial& material) {
        const auto& array = material.library;
        Require(!array->identity.empty() && array->edge >= 4 && array->edge <= 2048 &&
                    std::has_single_bit(array->edge) && array->entries <= 63 &&
                    material.library_entry < array->entries,
                "Invalid static material array");
        const auto pixels = 1ull * array->edge * array->edge * array->entries;
        Require(pixels <= (1u << 24) && array->base_srgb8_alpha8.size() == 4 * pixels &&
                    array->data_rgba8.size() == 8 * pixels,
                "Invalid static material array storage");
        const auto [offset, scale] = material.strip_v;
        Require(offset >= 0 && scale > 0 && offset + scale <= 1, "Invalid material band");
        auto& result = libraries.try_emplace(array->identity).first->second;
        if (!result.source) {
            result.source = array;
            auto& demand = result.demand;
            demand.edge = array->edge;
            for (auto edge = array->edge; edge; edge /= 2)
                demand.bytes[demand.levels++] = 12ull * edge * edge * array->entries;
        } else if (result.source != array)
            Require(result.source->edge == array->edge &&
                        result.source->base_srgb8_alpha8 == array->base_srgb8_alpha8 &&
                        result.source->data_rgba8 == array->data_rgba8,
                    "Library identity reused for different bytes");
        result.used = true;
        return &result;
    }

    TextureResidency plan(const StaticPreparation& batch, bool changed) {
        requests.clear();
        const auto collect = [&](auto& entries) {
            for (auto& [key, entry] : entries) {
                if (!changed || entry.used) {
                    entry.demand.visible = false;
                    entry.demand.hero_held = false;
                    requests.push_back(&entry.demand);
                }
            }
        };
        collect(textures);
        collect(libraries);
        if (requests.empty())
            return {};
        // Off-screen instances can share a map with visible draws. Accumulate
        // all consumers before reducing any immutable resource.
        for (std::size_t i = 0; i < prepared.size(); ++i) {
            const auto& draw = batch.snapshot->draws[i];
            const bool in_view = visible(batch.view, draw.world_bounds);
            const auto touch = [&](PooledTexture& entry) {
                entry.demand.visible |= in_view;
                entry.demand.hero_held |= draw.hero_held;
            };
            const auto& item = prepared[i];
            if (item.library)
                touch(*item.library);
            else
                for (const auto& binding : item.bindings)
                    touch(*binding.texture);
        }
        return PlanTexturePool(
            batch.pool, requests, residency.loading_stopped && residency.dropped);
    }

    // Frustum changes cannot affect a full set below the reclamation threshold.
    bool needs_plan(const TexturePoolConfig& pool) const {
        return pool.small_gpu || residency.dropped || residency.loading_stopped ||
               pool.pinned + residency.bytes >= pool.budget / 2;
    }

    void prepare(std::span<const StaticDraw> draws) {
        prepared.clear();
        blended.clear();
        blended_indices = 0;
        prepared.reserve(draws.size());
        for (const auto& draw : draws) {
            Require(draw.mesh && draw.material, "Missing static mesh/material binding");
            validate_draw(draw);
            if (draw.material->alpha_mode == StaticAlphaMode::Blend) {
                blended.push_back(prepared.size());
                blended_indices += draw.mesh->indices.size();
            }
            auto& item = prepared.emplace_back();
            item.finish = finish_layer(draw.material->finish);
            item.mesh = mesh_for(draw.mesh);
            const auto grain = GrainOf(draw);
            item.grain = grain.grain;
            if (grain.guessed && guessed_grains.insert(draw.material_id).second)
                spdlog::warn("Material '{}' does not author its grain, so it is guessed from the "
                             "id. Re-export it with luminumbra_grain, or set grain in the library.",
                             draw.material_id);
            if (draw.material->library) {
                item.library = library_for(*draw.material);
                item.library_sampler = sampler_for({});
                continue;
            }
            for (size_t i = 0; i < item.bindings.size(); ++i) {
                const auto& binding = draw.material->textures[i];
                item.bindings[i] = {texture_for(binding.texture), sampler_for(binding.sampler)};
            }
        }
    }
};

} // namespace Luminumbra::Rendering::Rhi::StaticScenes
