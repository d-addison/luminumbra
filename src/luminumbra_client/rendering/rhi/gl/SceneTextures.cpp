#include "../SceneTextures.h"
#include "../../RenderContext.h"
#include "../../TerrainLayers.h"
#include "../../kit/KitTexture.h"
#include "../MaterialMips.h"
#include "../PassResources.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "Resources.h"
#include "core/Log.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <glad/glad.h>
#include <glm/gtc/packing.hpp>
#include <istream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr int kTerrainFallbackTileSize = 32;

std::vector<unsigned char> make_terrain_fallback_texture(int width, int height, int layer) {
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) *
                                      4u);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const bool bright =
                (((x / kTerrainFallbackTileSize) + (y / kTerrainFallbackTileSize) + layer) % 2) ==
                0;
            const size_t index =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
            pixels[index + 0u] = bright ? 255 : 35;
            pixels[index + 1u] = bright ? 0 : 35;
            pixels[index + 2u] = bright ? 220 : 35;
            pixels[index + 3u] = 255;
        }
    }
    return pixels;
}

using Texel = std::array<unsigned char, 4>;
constexpr Texel kFlatNormal{128, 128, 255, 255};

std::vector<glm::vec4> linear_means(std::span<const unsigned char> bytes) {
    // The bytes are stored sRGB values, while shaders see them decoded.
    const auto linear = [](unsigned char byte) {
        const float value = static_cast<float>(byte) / 255.0f;
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    std::vector<glm::vec4> means;
    means.reserve(bytes.size() / 4);
    for (std::size_t at = 0; at < bytes.size(); at += 4)
        means.emplace_back(linear(bytes[at]), linear(bytes[at + 1]), linear(bytes[at + 2]), 1.0f);
    return means;
}

// Linear mean colour per layer of the bound sRGB array, from its 1x1 level.
std::vector<glm::vec4> bound_array_means(int level, int layers) {
    GLint side = 0, depth = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, level, GL_TEXTURE_WIDTH, &side);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, level, GL_TEXTURE_DEPTH, &depth);
    if (side != 1 || layers <= 0 || depth != layers)
        return {};
    std::vector<unsigned char> bytes(static_cast<std::size_t>(layers) * 4);
    glGetTexImage(GL_TEXTURE_2D_ARRAY, level, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    return linear_means(bytes);
}

std::span<const std::byte> texels(const void* data, std::size_t side) {
    return {static_cast<const std::byte*>(data), side * side * sizeof(Texel)};
}

bool fill_layer(PassResources& device, TextureHandle image, u32 side, u32 layer, Texel color) {
    const std::vector<Texel> plane(std::size_t{side} * side, color);
    return device.write(image, 0, layer, texels(plane.data(), side));
}

void upload_layer(int layer, int mip, int side, const void* data) {
    glTexSubImage3D(
        GL_TEXTURE_2D_ARRAY, mip, 0, 0, layer, side, side, 1, GL_RGBA, GL_UNSIGNED_BYTE, data);
}

void fill_layers(int side, int first, int count, Texel color) {
    const auto width = static_cast<std::size_t>(side);
    const std::vector<Texel> plane(width * width, color);
    for (int i = 0; i < count; ++i)
        upload_layer(first + i, 0, side, plane.data());
}

// Mutable storage keeps imported GL names valid when the layer count changes.
void allocate_normals(GLuint name, int side, int layers) {
    for (int mip = 0; side > 0; ++mip, side /= 2) {
        glTexImage3D(GL_TEXTURE_2D_ARRAY,
                     mip,
                     GL_RGBA8,
                     side,
                     side,
                     layers,
                     0,
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     nullptr);
        glClearTexImage(name, mip, GL_RGBA, GL_UNSIGNED_BYTE, kFlatNormal.data());
    }
}

bool flat_normals(PassResources& device, TextureHandle image, u32 side, u32 layer) {
    const std::vector<Texel> plane(std::size_t{side} * side, kFlatNormal);
    for (u32 mip = 0; side > 0; ++mip, side /= 2) {
        if (!device.write(image, mip, layer, texels(plane.data(), side))) {
            return false;
        }
    }
    return true;
}

bool write_normals(
    PassResources* device, TextureHandle image, u32 side, u32 layer, const unsigned char* pixels) {
    const auto write = [&](u32 mip, u32 width, std::span<const std::uint8_t> data) {
        if (device) {
            return device->write(image, mip, layer, std::as_bytes(data));
        }
        upload_layer(
            static_cast<int>(layer), static_cast<int>(mip), static_cast<int>(width), data.data());
        return true;
    };
    const auto base = std::span(pixels, std::size_t{4} * side * side);
    return material_levels(base, side, MaterialMap::Normal, 0, write);
}

void repeat_with_mips() {
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
}

TextureDesc array_description(u32 side, u32 layers, StorageFormat format) {
    TextureDesc desc;
    desc.width = desc.height = side;
    desc.layers = layers;
    desc.format = format;
    return desc;
}
} // namespace

const unsigned char* SceneTextures::load_plate(const std::filesystem::path& path,
                                               unsigned first_mip,
                                               LtexCpuImage& image) {
    if (!load_ltex_cpu_image(path, image) || image.width != kTerrainTextureResolution ||
        image.height != kTerrainTextureResolution || image.channels != 4 ||
        image.mip_count <= first_mip) {
        LUMINUMBRA_CORE_ERROR("Terrain texture: failed to load .ltex layer '{}'", path.string());
        return nullptr;
    }
    constexpr std::size_t top = std::size_t{kTerrainTextureResolution} * kTerrainTextureResolution;
    return image.bytes.data() + (first_mip ? top * sizeof(Texel) : 0);
}

bool SceneTextures::renew(PassResources& device,
                          TextureHandle& slot,
                          const char* key,
                          const char* label,
                          const LayeredImage& image) {
    if (slot)
        (void)m_render_registry.release(slot);
    slot = m_render_registry.create_layers(device, key, image, label);
    return static_cast<bool>(slot);
}

void SceneTextures::init_device_terrain(PassResources& device,
                                        const std::filesystem::path& root,
                                        unsigned first_mip) {
    const u32 side = static_cast<u32>(kTerrainTextureResolution) >> first_mip;
    const auto levels = static_cast<u32>(std::bit_width(side));
    constexpr auto layers = static_cast<u32>(kTerrainLayers.size());
    m_terrain_texture_fallback_layers = 0;
    m_terrain_layer_means.clear();
    m_terrainRoughnessValid = 0;
    // Returns how many plates did not load, or nothing when the device refused.
    const auto load = [&](TextureHandle& slot,
                          const char* key,
                          const char* label,
                          StorageFormat format,
                          const char* TerrainLayerAssets::*plate,
                          auto&& fallback) -> std::optional<std::size_t> {
        if (!renew(device,
                   slot,
                   key,
                   label,
                   {.side = side, .layers = layers, .levels = levels, .format = format}))
            return std::nullopt;
        const bool normal = plate == &TerrainLayerAssets::normal;
        std::size_t missing = 0;
        bool kept = true;
        for (u32 layer = 0; layer < layers; ++layer) {
            LtexCpuImage image;
            const auto* first = load_plate(root / (kTerrainLayers[layer].*plate), first_mip, image);
            if (first) {
                kept &= normal ? write_normals(&device, slot, side, layer, first)
                               : device.write(slot, 0, layer, texels(first, side));
            } else {
                kept &= fallback(slot, layer);
                ++missing;
            }
        }
        if (!kept || (!normal && !device.fill_levels(slot))) {
            return std::nullopt;
        }
        return missing;
    };
    const auto flat = [&](Texel color) {
        return [&device, side, color](TextureHandle image, u32 layer) {
            return fill_layer(device, image, side, layer, color);
        };
    };
    const auto albedo =
        load(m_device.terrain,
             "terrain_albedo",
             "terrain.texture_array",
             StorageFormat::RGBA8Srgb,
             &TerrainLayerAssets::albedo,
             [&](TextureHandle image, u32 layer) {
                 const auto pixels = make_terrain_fallback_texture(
                     static_cast<int>(side), static_cast<int>(side), static_cast<int>(layer));
                 return device.write(image, 0, layer, texels(pixels.data(), side));
             });
    m_terrain_texture_fallback_layers = albedo.value_or(layers);
    std::vector<unsigned char> means(layers * sizeof(Texel));
    if (albedo &&
        device.read(m_device.terrain, levels - 1, std::as_writable_bytes(std::span(means))))
        m_terrain_layer_means = linear_means(means);
    const auto normals = load(
        m_device.normals,
        "terrain_normal",
        "terrain.normal_array",
        StorageFormat::RGBA8Unorm,
        &TerrainLayerAssets::normal,
        [&](TextureHandle image, u32 layer) { return flat_normals(device, image, side, layer); });
    const auto roughness = load(m_device.roughness,
                                "terrain_roughness",
                                "terrain.roughness_array",
                                StorageFormat::RGBA8Unorm,
                                &TerrainLayerAssets::roughness,
                                flat({217, 217, 217, 217}));
    m_terrainRoughnessValid = roughness == std::size_t{0} ? 1 : 0;
    if (!albedo || !normals || !roughness)
        LUMINUMBRA_CORE_ERROR("Terrain texture arrays are incomplete on the device.");
}

void SceneTextures::init_terrain_textures(const std::filesystem::path& root, unsigned first_mip) {
    first_mip = std::min(first_mip, 1u);
    if (auto* device = PassResources::current())
        return init_device_terrain(*device, root, first_mip);
    const Gl::TextureUnpack unpack;
    const auto& assets = kTerrainLayers;
    const int res = static_cast<int>(static_cast<unsigned>(kTerrainTextureResolution) >> first_mip);
    const bool shrink = m_terrainTextureArray && first_mip;
    const int layer_count = static_cast<int>(assets.size());
    m_terrain_texture_fallback_layers = 0;

    // Select the resident base before generating the colour and scalar tails.
    const auto upload_plate = [&](const char* relative, int layer) {
        LtexCpuImage img;
        const auto* plate = load_plate(root / relative, first_mip, img);
        if (plate)
            upload_layer(layer, 0, res, plate);
        return plate != nullptr;
    };

    // All three terrain channels need the same grazing-angle footprint.
    GLfloat terrain_anisotropy = 1.0f;
    const bool terrain_anisotropy_supported =
        GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE;
    if (terrain_anisotropy_supported) {
        GLfloat maximum_anisotropy = 1.0f;
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maximum_anisotropy);
        terrain_anisotropy = std::clamp(maximum_anisotropy, 1.0f, 8.0f);
    }

    // --- Albedo array (sRGB) ---
    if (!m_terrainTextureArray)
        glGenTextures(1, &m_terrainTextureArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainTextureArray);
    if (shrink)
        Gl::clear_array_level(10, GL_SRGB8_ALPHA8);
    Gl::label_gl_object(GL_TEXTURE, m_terrainTextureArray, "terrain.texture_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_SRGB8_ALPHA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    for (int i = 0; i < layer_count; ++i) {
        if (!upload_plate(assets[static_cast<std::size_t>(i)].albedo, i)) {
            const auto fallback = make_terrain_fallback_texture(res, res, i);
            upload_layer(i, 0, res, fallback.data());
            ++m_terrain_texture_fallback_layers;
        }
    }
    repeat_with_mips();
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10); // 1024 -> 1 is 11 levels
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY); // build full mip chain from level 0
    m_terrain_layer_means =
        bound_array_means(std::countr_zero(static_cast<unsigned>(res)), layer_count);

    // --- Normal-map array (linear RGBA8, tangent space) ---
    if (!m_terrainNormalArray)
        glGenTextures(1, &m_terrainNormalArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainNormalArray);
    if (shrink)
        Gl::clear_array_level(10, GL_RGBA8);
    Gl::label_gl_object(GL_TEXTURE, m_terrainNormalArray, "terrain.normal_array");
    allocate_normals(m_terrainNormalArray, res, layer_count);
    for (std::size_t i = 0; i < assets.size(); ++i) {
        LtexCpuImage image;
        if (const auto* plate = load_plate(root / assets[i].normal, first_mip, image)) {
            write_normals(nullptr, {}, static_cast<u32>(res), static_cast<u32>(i), plate);
        }
    }
    repeat_with_mips();
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10);
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }

    // One missing roughness plate switches the shader to the per-material scalar.
    if (!m_terrainRoughnessArray)
        glGenTextures(1, &m_terrainRoughnessArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainRoughnessArray);
    if (shrink)
        Gl::clear_array_level(10, GL_RGBA8);
    Gl::label_gl_object(GL_TEXTURE, m_terrainRoughnessArray, "terrain.roughness_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_RGBA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    m_terrainRoughnessValid = 1;
    for (int i = 0; i < layer_count; ++i) {
        if (!upload_plate(assets[static_cast<std::size_t>(i)].roughness, i)) {
            fill_layers(res, i, 1, {217, 217, 217, 217});
            m_terrainRoughnessValid = 0;
        }
    }
    repeat_with_mips();
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10);
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    auto desc = array_description(
        static_cast<u32>(res), static_cast<u32>(layer_count), StorageFormat::RGBA8Srgb);
    m_render_registry.track_texture_allocation("terrain_albedo", m_terrainTextureArray, desc, 11);
    desc.format = StorageFormat::RGBA8Unorm;
    m_render_registry.track_texture_allocation("terrain_normal", m_terrainNormalArray, desc, 11);
    m_render_registry.track_texture_allocation(
        "terrain_roughness", m_terrainRoughnessArray, desc, 11);

    LUMINUMBRA_CORE_INFO("Terrain texture arrays loaded ({} albedo + {} normal + {} roughness "
                         "layers, {}x{}; roughness_valid={}).",
                         layer_count,
                         layer_count,
                         layer_count,
                         res,
                         res,
                         m_terrainRoughnessValid);
}

void SceneTextures::init_skinned_texture_array(int set_count) {
    constexpr int res = kSkinnedTextureResolution;
    constexpr u32 side = res;
    constexpr auto levels = static_cast<u32>(std::bit_width(side));
    const auto layers = static_cast<u32>(std::max(set_count, 1));
    constexpr Texel skin{120, 150, 90, 255};

    if (auto* device = PassResources::current()) {
        const auto allocate =
            [&](TextureHandle& image, const char* key, const char* label, StorageFormat format) {
                return renew(*device,
                             image,
                             key,
                             label,
                             {.side = side,
                              .layers = layers,
                              .levels = levels,
                              .format = format,
                              .anisotropic = false});
            };
        const auto discard = [&] {
            for (auto* image : {&m_device.skinned, &m_device.skin_normals}) {
                if (*image) {
                    (void)m_render_registry.release(*image);
                    *image = {};
                }
            }
            m_skinned_sets = 0;
        };
        if (!allocate(m_device.skinned,
                      "skinned_array",
                      "skinned.texture_array",
                      StorageFormat::RGBA8Srgb) ||
            !allocate(m_device.skin_normals,
                      "skinned_normal",
                      "skinned.normal_array",
                      StorageFormat::RGBA8Unorm)) {
            discard();
            return;
        }
        for (u32 layer = 0; layer < layers; ++layer) {
            if (!fill_layer(*device, m_device.skinned, side, layer, skin) ||
                !flat_normals(*device, m_device.skin_normals, side, layer)) {
                discard();
                return;
            }
        }
        if (!finish_skinned_textures()) {
            discard();
            return;
        }
        m_skinned_sets = layers;
        return;
    }

    const Gl::TextureUnpack unpack;
    const auto count = static_cast<int>(layers);
    const auto bind = [&](u32& name, const char* label) {
        if (!name) {
            glGenTextures(1, &name);
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, name);
        Gl::label_gl_object(GL_TEXTURE, name, label);
        repeat_with_mips();
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, static_cast<int>(levels - 1));
    };
    bind(m_skinnedNormalArray, "skinned.normal_array");
    allocate_normals(m_skinnedNormalArray, res, count);
    bind(m_skinnedTextureArray, "skinned.texture_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_SRGB8_ALPHA8,
                 res,
                 res,
                 count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    fill_layers(res, 0, count, skin);
    finish_skinned_textures();
    m_render_registry.track_texture_allocation(
        "skinned_array",
        m_skinnedTextureArray,
        array_description(side, layers, StorageFormat::RGBA8Srgb),
        levels);
    m_render_registry.track_texture_allocation(
        "skinned_normal",
        m_skinnedNormalArray,
        array_description(side, layers, StorageFormat::RGBA8Unorm),
        levels);
    m_skinned_sets = layers;
    LUMINUMBRA_CORE_INFO(
        "Skinned texture arrays allocated ({} sets, {}x{}, flat fallback).", layers, res, res);
}

// Normal levels were written with their base. Only colour needs hardware filtering.
bool SceneTextures::finish_skinned_textures() {
    if (auto* device = PassResources::owner(m_device.skinned)) {
        return device->fill_levels(m_device.skinned);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_skinnedTextureArray);
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return true;
}

bool SceneTextures::upload_skinned_texture(const std::filesystem::path& path, bool normal) {
    constexpr int res = kSkinnedTextureResolution;
    LtexCpuImage img;
    if (!load_ltex_cpu_image(path, img) || img.width != static_cast<uint32_t>(res) ||
        img.height != static_cast<uint32_t>(res) || img.channels != 4u) {
        LUMINUMBRA_CORE_ERROR("Skinned texture '{}' is not a {}x{} RGBA .ltex; the model keeps the "
                              "texture that it had.",
                              path.string(),
                              res,
                              res);
        return false;
    }
    return write_skinned_layer(img.bytes.data(), 0, normal);
}

bool SceneTextures::write_skinned_layer(const unsigned char* pixels, u32 layer, bool normal) {
    constexpr u32 side = kSkinnedTextureResolution;
    const auto image = normal ? m_device.skin_normals : m_device.skinned;
    auto* device = PassResources::owner(image);
    std::optional<Gl::TextureUnpack> unpack;
    if (!device) {
        unpack.emplace();
        glBindTexture(GL_TEXTURE_2D_ARRAY, normal ? m_skinnedNormalArray : m_skinnedTextureArray);
    }
    if (normal) {
        return write_normals(device, image, side, layer, pixels);
    }
    if (device) {
        return device->write(image, 0, layer, texels(pixels, side));
    }
    upload_layer(static_cast<int>(layer), 0, kSkinnedTextureResolution, pixels);
    return true;
}

bool SceneTextures::load_skinned_texture_set(const std::filesystem::path& albedo_path,
                                             const std::filesystem::path& normal_path,
                                             int& albedo_layer_out,
                                             int& normal_layer_out) {
    // Keep the current layer if its replacement is missing or mismatched.
    if (m_skinnedTextureArray == 0 && !m_device.skinned) {
        init_skinned_texture_array();
    }
    albedo_layer_out = skinned_albedo_layer();
    normal_layer_out = skinned_normal_layer();
    if (albedo_layer_out < 0)
        return false; // Another device could not make the array.
    const int res = kSkinnedTextureResolution;
    const bool albedo_ok = !albedo_path.empty() && upload_skinned_texture(albedo_path, false);
    if (!normal_path.empty()) {
        upload_skinned_texture(normal_path, true);
    }
    const bool finished = finish_skinned_textures();

    LUMINUMBRA_CORE_INFO("Skinned texture set loaded (albedo {}, {}x{}).",
                         albedo_ok ? "textured" : "fallback",
                         res,
                         res);
    return albedo_ok && finished;
}

void SceneTextures::init_static_model_texture_array() {
    if (m_staticModelTextureArray || m_device.models[0])
        return;
    const int res = kStaticModelTextureResolution;
    const int layers = kStaticModelTextureLayers;
    constexpr auto fallbacks =
        std::to_array<Texel>({{120, 120, 120, 255}, kFlatNormal, {255, 217, 0, 255}});
    if (auto* device = PassResources::current()) {
        constexpr auto keys = std::to_array<const char*>(
            {"static_model_albedo", "static_model_normal", "static_model_surface"});
        constexpr auto labels = std::to_array<const char*>({"static_model.albedo_array",
                                                            "static_model.normal_array",
                                                            "static_model.surface_array"});
        for (std::size_t map = 0; map < keys.size(); ++map) {
            auto& image = m_device.models[map];
            if (!renew(*device,
                       image,
                       keys[map],
                       labels[map],
                       {.side = static_cast<u32>(res),
                        .layers = static_cast<u32>(layers),
                        .levels = kStaticModelTextureMips,
                        .format = map ? StorageFormat::RGBA8Unorm : StorageFormat::RGBA8Srgb}))
                continue;
            for (u32 layer = 0; layer < static_cast<u32>(layers); ++layer) {
                if (map == 1) {
                    flat_normals(*device, image, static_cast<u32>(res), layer);
                } else {
                    fill_layer(*device, image, static_cast<u32>(res), layer, fallbacks[map]);
                }
            }
            if (map != 1) {
                device->fill_levels(image);
            }
        }
        m_staticModelNextLayer = 0;
        return;
    }
    const Gl::TextureUnpack unpack;
    // At grazing angles an isotropic mip averages across the gaps between
    // leaves even when they span several pixels along the row. Keep opacity,
    // normals and surface properties on the same bounded footprint.
    float anisotropy = 1.0f;
    if (GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE) {
        anisotropy = Gl::query_max_texture_anisotropy(8.0f);
    }
    const auto allocate = [&](u32& texture,
                              const char* key,
                              const char* label,
                              StorageFormat format,
                              Texel fallback) {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
        Gl::label_gl_object(GL_TEXTURE, texture, label);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY,
                       kStaticModelTextureMips,
                       Gl::native_format(format).storage,
                       res,
                       res,
                       layers);
        for (int level = 0; level < kStaticModelTextureMips; ++level) {
            glClearTexImage(texture, level, GL_RGBA, GL_UNSIGNED_BYTE, fallback.data());
        }
        repeat_with_mips();
        Gl::set_bound_texture_array_anisotropy(anisotropy);
        m_render_registry.track_texture_allocation(
            key, texture, array_description(res, layers, format), 10);
    };
    allocate(m_staticModelTextureArray,
             "static_model_albedo",
             "static_model.albedo_array",
             StorageFormat::RGBA8Srgb,
             fallbacks[0]);
    allocate(m_staticModelNormalArray,
             "static_model_normal",
             "static_model.normal_array",
             StorageFormat::RGBA8Unorm,
             fallbacks[1]);
    allocate(m_staticModelSurfaceArray,
             "static_model_surface",
             "static_model.surface_array",
             StorageFormat::RGBA8Unorm,
             fallbacks[2]);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    m_staticModelNextLayer = 0;
    LUMINUMBRA_CORE_INFO(
        "Static-model albedo/normal/surface arrays allocated ({} layers each, {}x{}).",
        layers,
        res,
        res);
}

namespace {
constexpr auto kPageMaps = std::to_array<const char*>({"albedo", "normal", "surface"});

std::string page_key(std::size_t page, std::size_t map) {
    return "static_model_page" + std::to_string(page) + "_" + kPageMaps[map];
}

void check_page_map(const StaticTexture& texture, std::size_t map) {
    const bool stored =
        texture.storage == StaticStorage::Bc7 || texture.storage == StaticStorage::Rgba8;
    if (texture.mips.empty() || !stored || (texture.encoding == StaticEncoding::Srgb) != (map == 0))
        throw std::invalid_argument("unsupported model page storage");
}

// Block formats have no separate sRGB entry. Both take one byte per texel.
StorageFormat page_format(const StaticTexture& texture) {
    return texture.storage == StaticStorage::Bc7      ? StorageFormat::BC7Unorm
           : texture.encoding == StaticEncoding::Srgb ? StorageFormat::RGBA8Srgb
                                                      : StorageFormat::RGBA8Unorm;
}
} // namespace

SceneTextures::ModelPage
SceneTextures::upload_device_page(PassResources& device, const std::array<StaticTexture, 3>& maps) {
    ModelPage page;
    const auto index = m_modelPages.size() / maps.size();
    for (std::size_t map = 0; map < maps.size(); ++map) {
        const auto& texture = maps[map];
        check_page_map(texture, map);
        auto& owned = m_modelPages.emplace_back();
        const auto key = page_key(index, map);
        owned.image =
            m_render_registry.create_layers(device,
                                            key,
                                            {.side = texture.mips.front().width,
                                             .levels = static_cast<u32>(texture.mips.size()),
                                             .format = page_format(texture),
                                             .srgb_blocks = map == 0},
                                            key.c_str());
        for (std::size_t level = 0; level < texture.mips.size(); ++level) {
            const auto bytes = std::as_bytes(std::span(texture.mips[level].rgba8));
            if (!owned.image || !device.write(owned.image, static_cast<u32>(level), 0, bytes))
                throw std::runtime_error("the device refused a model page");
            owned.bytes += bytes.size();
        }
        page.maps[map] = owned.image;
    }
    page.roughness = static_cast<float>(Kit::LastTexel(maps[2])[1]) / 255.0f;
    return page;
}

SceneTextures::ModelPage
SceneTextures::upload_model_page(const std::array<StaticTexture, 3>& maps) {
    if (auto* device = PassResources::current())
        return upload_device_page(*device, maps);
    const Gl::TextureUnpack unpack;
    float anisotropy = 1.0f;
    if (GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE)
        anisotropy = Gl::query_max_texture_anisotropy(8.0f);
    ModelPage page;
    const auto index = m_modelPages.size() / maps.size();
    for (std::size_t map = 0; map < maps.size(); ++map) {
        const auto& texture = maps[map];
        const bool blocks = texture.storage == StaticStorage::Bc7;
        const bool srgb = texture.encoding == StaticEncoding::Srgb;
        check_page_map(texture, map);
        auto& owned = m_modelPages.emplace_back();
        glGenTextures(1, &owned.name);
        glBindTexture(GL_TEXTURE_2D_ARRAY, owned.name);
        const auto key = page_key(index, map);
        Gl::label_gl_object(GL_TEXTURE, owned.name, key.c_str());
        for (std::size_t i = 0; i < texture.mips.size(); ++i) {
            const auto& mip = texture.mips[i];
            const auto level = static_cast<GLint>(i);
            const auto w = static_cast<GLsizei>(mip.width);
            const auto h = static_cast<GLsizei>(mip.height);
            if (blocks)
                glCompressedTexImage3D(GL_TEXTURE_2D_ARRAY,
                                       level,
                                       srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                                            : GL_COMPRESSED_RGBA_BPTC_UNORM,
                                       w,
                                       h,
                                       1,
                                       0,
                                       static_cast<GLsizei>(mip.rgba8.size()),
                                       mip.rgba8.data());
            else
                glTexImage3D(GL_TEXTURE_2D_ARRAY,
                             level,
                             srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8,
                             w,
                             h,
                             1,
                             0,
                             GL_RGBA,
                             GL_UNSIGNED_BYTE,
                             mip.rgba8.data());
            owned.bytes += mip.rgba8.size();
        }
        const auto last = static_cast<GLint>(texture.mips.size()) - 1;
        repeat_with_mips();
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, last);
        Gl::set_bound_texture_array_anisotropy(anisotropy);
        if (map == 2) {
            std::array<unsigned char, 4> mean{};
            glGetTexImage(GL_TEXTURE_2D_ARRAY, last, GL_RGBA, GL_UNSIGNED_BYTE, mean.data());
            page.roughness = static_cast<float>(mean[1]) / 255.0f;
        }
        m_render_registry.track_texture_allocation(
            key,
            owned.name,
            array_description(texture.mips.front().width, 1, page_format(texture)),
            static_cast<u32>(texture.mips.size()));
        page.names[map] = owned.name;
        page.maps[map] = Gl::Resources::import_texture(
            m_render_registry, key, owned.name, ViewDimension::Array2D);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return page;
}

namespace {
// Every page must agree with the first, because they become layers of one image.
void check_cover_pages(std::span<const std::array<StaticTexture, 3>> pages) {
    if (pages.empty() || pages.size() > 16)
        throw std::invalid_argument("a cover surface has one to sixteen pages");
    for (const auto& page : pages) {
        for (std::size_t map = 0; map < page.size(); ++map) {
            const auto& first = pages.front()[map];
            const auto& texture = page[map];
            check_page_map(texture, map);
            const bool same = texture.storage == first.storage &&
                              texture.mips.size() == first.mips.size() &&
                              texture.mips.front().width == first.mips.front().width &&
                              texture.mips.front().height == first.mips.front().width;
            if (!same)
                throw std::invalid_argument("cover pages differ in size, levels or storage");
        }
    }
}

std::string cover_key(std::size_t map) {
    return std::string("cover_surface_") + kPageMaps[map];
}
} // namespace

SceneTextures::CoverArrays
SceneTextures::upload_device_cover(PassResources& device,
                                   std::span<const std::array<StaticTexture, 3>> pages) {
    CoverArrays arrays;
    for (std::size_t map = 0; map < 3; ++map) {
        const auto& first = pages.front()[map];
        auto& owned = m_coverPages.emplace_back();
        const auto key = cover_key(map);
        owned.image =
            m_render_registry.create_layers(device,
                                            key,
                                            {.side = first.mips.front().width,
                                             .layers = static_cast<u32>(pages.size()),
                                             .levels = static_cast<u32>(first.mips.size()),
                                             .format = page_format(first),
                                             .srgb_blocks = map == 0},
                                            key.c_str());
        for (std::size_t layer = 0; layer < pages.size(); ++layer) {
            const auto& texture = pages[layer][map];
            for (std::size_t level = 0; level < texture.mips.size(); ++level) {
                const auto bytes = std::as_bytes(std::span(texture.mips[level].rgba8));
                if (!owned.image ||
                    !device.write(
                        owned.image, static_cast<u32>(level), static_cast<u32>(layer), bytes))
                    throw std::runtime_error("the device refused a cover page");
                owned.bytes += bytes.size();
            }
        }
        arrays.maps[map] = owned.image;
    }
    return arrays;
}

SceneTextures::CoverArrays
SceneTextures::upload_cover_pages(std::span<const std::array<StaticTexture, 3>> pages) {
    check_cover_pages(pages);
    release_cover_pages();
    if (auto* device = PassResources::current())
        return upload_device_cover(*device, pages);
    const Gl::TextureUnpack unpack;
    float anisotropy = 1.0f;
    if (GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE)
        anisotropy = Gl::query_max_texture_anisotropy(8.0f);
    CoverArrays arrays;
    for (std::size_t map = 0; map < 3; ++map) {
        const auto& first = pages.front()[map];
        const bool blocks = first.storage == StaticStorage::Bc7;
        const bool srgb = map == 0;
        auto& owned = m_coverPages.emplace_back();
        glGenTextures(1, &owned.name);
        glBindTexture(GL_TEXTURE_2D_ARRAY, owned.name);
        const auto key = cover_key(map);
        Gl::label_gl_object(GL_TEXTURE, owned.name, key.c_str());
        const auto format = page_format(first);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY,
                       static_cast<GLsizei>(first.mips.size()),
                       blocks && srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                                      : Gl::native_format(format).storage,
                       static_cast<GLsizei>(first.mips.front().width),
                       static_cast<GLsizei>(first.mips.front().height),
                       static_cast<GLsizei>(pages.size()));
        for (std::size_t layer = 0; layer < pages.size(); ++layer) {
            const auto& texture = pages[layer][map];
            for (std::size_t i = 0; i < texture.mips.size(); ++i) {
                const auto& mip = texture.mips[i];
                const auto level = static_cast<GLint>(i);
                const auto w = static_cast<GLsizei>(mip.width);
                const auto h = static_cast<GLsizei>(mip.height);
                const auto z = static_cast<GLint>(layer);
                if (blocks)
                    glCompressedTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                                              level,
                                              0,
                                              0,
                                              z,
                                              w,
                                              h,
                                              1,
                                              srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                                                   : GL_COMPRESSED_RGBA_BPTC_UNORM,
                                              static_cast<GLsizei>(mip.rgba8.size()),
                                              mip.rgba8.data());
                else
                    glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                                    level,
                                    0,
                                    0,
                                    z,
                                    w,
                                    h,
                                    1,
                                    GL_RGBA,
                                    GL_UNSIGNED_BYTE,
                                    mip.rgba8.data());
                owned.bytes += mip.rgba8.size();
            }
        }
        repeat_with_mips();
        glTexParameteri(
            GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(first.mips.size()) - 1);
        Gl::set_bound_texture_array_anisotropy(anisotropy);
        m_render_registry.track_texture_allocation(key,
                                                   owned.name,
                                                   array_description(first.mips.front().width,
                                                                     static_cast<u32>(pages.size()),
                                                                     page_format(first)),
                                                   static_cast<u32>(first.mips.size()));
        arrays.names[map] = owned.name;
        arrays.maps[map] = Gl::Resources::import_texture(
            m_render_registry, key, owned.name, ViewDimension::Array2D);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return arrays;
}

void SceneTextures::release_cover_pages() {
    for (auto& map : m_coverPages) {
        if (map.image)
            (void)m_render_registry.release(map.image);
        else
            Gl::Resources::destroy_tracked_texture(m_render_registry, map.name);
    }
    m_coverPages.clear();
}

std::size_t SceneTextures::cover_page_bytes() const {
    std::size_t bytes = 0;
    for (const auto& map : m_coverPages)
        bytes += map.bytes;
    return bytes;
}

void SceneTextures::release_model_pages() {
    for (auto& map : m_modelPages) {
        if (map.image)
            (void)m_render_registry.release(map.image);
        else
            Gl::Resources::destroy_tracked_texture(m_render_registry, map.name);
    }
    m_modelPages.clear();
}

std::size_t SceneTextures::model_page_bytes() const {
    std::size_t bytes = 0;
    for (const auto& map : m_modelPages)
        bytes += map.bytes;
    return bytes;
}

bool SceneTextures::load_static_model_texture_set(const std::filesystem::path& albedo_path,
                                                  const std::filesystem::path& normal_path,
                                                  const std::filesystem::path& surface_path,
                                                  int& albedo_layer_out,
                                                  int& normal_layer_out) {
    if (m_staticModelTextureArray == 0 && !m_device.models[0])
        init_static_model_texture_array();
    const int res = kStaticModelTextureResolution;
    std::array<LtexCpuImage, 3> images;
    const auto paths = std::to_array({albedo_path, normal_path, surface_path});
    for (size_t kind = 0; kind < images.size(); ++kind) {
        auto& img = images[kind];
        if (!load_ltex_cpu_image(paths[kind], img) || img.width != static_cast<uint32_t>(res) ||
            img.height != static_cast<uint32_t>(res) || img.channels != 4u ||
            img.mip_count != kStaticModelTextureMips) {
            LUMINUMBRA_CORE_ERROR("Static-model texture set refused: '{}' requires a complete "
                                  "512x512 RGBA mip chain.",
                                  paths[kind].string());
            return false;
        }
    }
    const int layer = upload_static_model_layer(
        {images[0].bytes.data(), images[1].bytes.data(), images[2].bytes.data()});
    if (layer < 0)
        return false;
    albedo_layer_out = layer;
    normal_layer_out = layer;
    return true;
}

int SceneTextures::upload_static_model_layer(const std::array<const unsigned char*, 3>& chains) {
    if (m_staticModelTextureArray == 0 && !m_device.models[0])
        init_static_model_texture_array();
    if (m_staticModelNextLayer >= kStaticModelTextureLayers)
        return -1;
    if (auto* device = PassResources::owner(m_device.models[0])) {
        const int layer = m_staticModelNextLayer;
        for (std::size_t kind = 0; kind < chains.size(); ++kind) {
            const auto* bytes = chains[kind];
            auto side = static_cast<std::size_t>(kStaticModelTextureResolution);
            for (u32 mip = 0; mip < static_cast<u32>(kStaticModelTextureMips); ++mip) {
                if (!device->write(
                        m_device.models[kind], mip, static_cast<u32>(layer), texels(bytes, side)))
                    return -1;
                bytes += side * side * sizeof(Texel);
                side = std::max<std::size_t>(1, side / 2);
            }
        }
        ++m_staticModelNextLayer;
        return layer;
    }
    // Another device could not make the arrays.
    if (!m_staticModelTextureArray)
        return -1;
    const Gl::TextureUnpack unpack;
    const auto textures = std::to_array(
        {m_staticModelTextureArray, m_staticModelNormalArray, m_staticModelSurfaceArray});
    const int layer = m_staticModelNextLayer;
    for (size_t kind = 0; kind < chains.size(); ++kind) {
        glBindTexture(GL_TEXTURE_2D_ARRAY, textures[kind]);
        size_t offset = 0;
        int size = kStaticModelTextureResolution;
        for (int mip = 0; mip < kStaticModelTextureMips; ++mip) {
            upload_layer(layer, mip, size, chains[kind] + offset);
            offset += static_cast<size_t>(size) * static_cast<size_t>(size) * 4u;
            size = std::max(1, size / 2);
        }
    }
    // Imported mips preserve linear-light color, normal direction and leaf coverage.
    // Regenerating the array mips here would discard that authored data.
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    ++m_staticModelNextLayer;
    return layer;
}

void SceneTextures::init_material_lut(const MaterialTextureLut& materials) {
    // The shader samples row centers at (row + 0.5) / 4. RGBA8 storage
    // normalizes the material properties, layer indices, emission and tint.
    constexpr int width = 256;
    constexpr int height = 4;
    std::array<glm::vec4, width * height> rows{};
    for (std::size_t id = 0; id < width; ++id) {
        // Dielectrics default to zero metallic. The render-only far water
        // sheet must stay matte even if the material table changes.
        float metallic = 0.f;
        if (id == 1)
            metallic = .05f;
        else if (id == 5)
            metallic = .02f;
        else if (id == 6)
            metallic = .1f;
        if (materials.metallic_set[id])
            metallic = materials.metallic[id];
        const float roughness =
            materials.roughness_set[id] ? materials.roughness[id] : (id == 0 ? .8f : .85f);
        rows[id] = id == 200 ? glm::vec4(0.f, 1.f, 1.f, 0.f)
                             : glm::vec4(metallic, roughness, 1.f, id == 6 ? 1.f : 0.f);
        rows[width + id] = TerrainTextureRow(
            materials.texture_layer[id], materials.normal_layer[id], materials.tiling[id]);
        rows[2 * width + id] =
            glm::vec4(glm::clamp(materials.emissive_intensity[id] / kEmissiveLutScale, 0.f, 1.f),
                      glm::clamp(materials.albedo_scale[id], 0.f, 1.f),
                      0.f,
                      0.f);
        rows[3 * width + id] =
            glm::vec4(glm::clamp(materials.albedo_tint[id], glm::vec3(0.f), glm::vec3(1.f)), 0.f);
    }

    TextureDesc desc;
    desc.width = width;
    desc.height = height;
    desc.format = StorageFormat::RGBA8Unorm;
    if (auto* device = PassResources::current()) {
        desc.min_filter = desc.mag_filter = SamplerFilter::Nearest;
        desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToEdge;
        desc.debug_label = "terrain.material_lut";
        if (!m_device.materials)
            m_device.materials = m_render_registry.create_texture("material_lut", desc);
        std::array<u32, width * height> packed{};
        std::ranges::transform(
            rows, packed.begin(), [](const glm::vec4& row) { return glm::packUnorm4x8(row); });
        if (!device->write(m_device.materials, 0, 0, std::as_bytes(std::span(packed))))
            LUMINUMBRA_CORE_ERROR("The device refused the material LUT.");
        return;
    }

    const Gl::TextureUnpack unpack;
    if (!m_materialLUT)
        glGenTextures(1, &m_materialLUT);
    glBindTexture(GL_TEXTURE_2D, m_materialLUT);
    Gl::label_gl_object(GL_TEXTURE, m_materialLUT, "terrain.material_lut");
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_FLOAT, rows.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    m_render_registry.track_texture_allocation("material_lut", m_materialLUT, desc, 1);
    LUMINUMBRA_CORE_INFO("Material LUT initialized ({} materials x {} rows).", width, height);
}

// --- TEXTURE-ARRAY RESIDENCY MANAGER ---

namespace {

constexpr uint32_t kLtexMagic = 0x5845544C; // 'LTEX' little-endian
constexpr uint16_t kLtexVersion = 1;

template<typename T>
bool ReadPod(std::istream& in, T& value) {
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
    return static_cast<bool>(in);
}

} // namespace

bool SceneTextures::load_ltex_cpu_image(const std::filesystem::path& path, LtexCpuImage& out) {
    Filesystem::ContentInput in(path, std::ios::binary);
    if (!in) {
        LUMINUMBRA_CORE_ERROR("Texture residency: could not open.ltex '{}'", path.string());
        return false;
    }

    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t mip_count = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t channels = 0;
    if (!ReadPod(in, magic) || !ReadPod(in, version) || !ReadPod(in, mip_count) ||
        !ReadPod(in, width) || !ReadPod(in, height) || !ReadPod(in, channels)) {
        LUMINUMBRA_CORE_ERROR("Texture residency: truncated.ltex header '{}'", path.string());
        return false;
    }
    if (magic != kLtexMagic) {
        LUMINUMBRA_CORE_ERROR("Texture residency: bad.ltex magic in '{}'", path.string());
        return false;
    }
    if (version != kLtexVersion) {
        LUMINUMBRA_CORE_ERROR(
            "Texture residency: unsupported.ltex version {} in '{}'", version, path.string());
        return false;
    }
    uint16_t max_mips = 1;
    for (uint32_t dimension = std::max(width, height); dimension > 1; dimension /= 2)
        ++max_mips;
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || channels == 0 ||
        channels > 4 || mip_count == 0 || mip_count > max_mips) {
        LUMINUMBRA_CORE_ERROR("Texture residency: invalid.ltex dimensions in '{}'", path.string());
        return false;
    }

    // Compute the total mip-chain byte count (dimensions halve, floored, min 1).
    size_t total_bytes = 0;
    {
        uint32_t w = width;
        uint32_t h = height;
        for (uint16_t level = 0; level < mip_count; ++level) {
            total_bytes += static_cast<size_t>(w) * h * channels;
            w = std::max(1u, w / 2u);
            h = std::max(1u, h / 2u);
        }
    }

    std::error_code size_error;
    const auto file_bytes = Filesystem::capture_content_paths().active()
                                ? in.verified_size()
                                : std::filesystem::file_size(path, size_error);
    constexpr size_t kHeaderBytes = 17;
    if (size_error || total_bytes > 256u * 1024u * 1024u ||
        file_bytes != kHeaderBytes + total_bytes) {
        LUMINUMBRA_CORE_ERROR("Texture residency: invalid.ltex byte count in '{}'", path.string());
        return false;
    }

    out.width = width;
    out.height = height;
    out.channels = channels;
    out.mip_count = mip_count;
    out.bytes.resize(total_bytes);
    in.read(reinterpret_cast<char*>(out.bytes.data()), static_cast<std::streamsize>(total_bytes));
    if (!in) {
        LUMINUMBRA_CORE_ERROR("Texture residency: truncated.ltex mip data '{}'", path.string());
        return false;
    }
    return true;
}

u32 SceneTextures::skinned_set_count() const {
    return std::max(m_skinned_sets, 1u);
}

std::size_t SceneTextures::pinned_bytes(bool include_models, unsigned first_mip, u32 skinned_sets) {
    // All pinned arrays use four bytes per texel, including the sRGB arrays.
    const auto bytes = [](u32 side, u32 layers) {
        return RenderResourceRegistry::texture_allocation_bytes(
            array_description(side, layers, StorageFormat::RGBA8Unorm), 32);
    };
    const auto terrain = static_cast<u32>(kTerrainTextureResolution) >> std::min(first_mip, 1u);
    const auto models =
        include_models ? 3 * bytes(kStaticModelTextureResolution, kStaticModelTextureLayers) : 0;
    return 3 * bytes(terrain, static_cast<u32>(kTerrainLayers.size())) + models +
           2 * bytes(kSkinnedTextureResolution, skinned_sets) + 256 * 4 * 4;
}

std::size_t SceneTextures::static_model_texture_bytes() const {
    std::size_t bytes = model_page_bytes();
    const auto model_array = array_description(
        kStaticModelTextureResolution, kStaticModelTextureLayers, StorageFormat::RGBA8Unorm);
    for (const GLuint texture :
         {m_staticModelTextureArray, m_staticModelNormalArray, m_staticModelSurfaceArray}) {
        if (texture) {
            bytes += RenderResourceRegistry::texture_allocation_bytes(model_array, 10);
        }
    }
    for (const auto image : m_device.models)
        if (image)
            bytes += RenderResourceRegistry::texture_allocation_bytes(model_array, 10);
    return bytes;
}

std::size_t SceneTextures::texture_count() const {
    const auto arrays = std::to_array({m_terrainTextureArray,
                                       m_terrainNormalArray,
                                       m_terrainRoughnessArray,
                                       m_materialLUT,
                                       m_groundPatch,
                                       m_skinnedTextureArray,
                                       m_skinnedNormalArray,
                                       m_staticModelTextureArray,
                                       m_staticModelNormalArray,
                                       m_staticModelSurfaceArray});
    const auto images = std::to_array({m_device.terrain,
                                       m_device.normals,
                                       m_device.roughness,
                                       m_device.materials,
                                       m_device.ground,
                                       m_device.skinned,
                                       m_device.skin_normals,
                                       m_device.models[0],
                                       m_device.models[1],
                                       m_device.models[2],
                                       m_field});
    return static_cast<std::size_t>(
               std::ranges::count_if(arrays, [](u32 id) { return id != 0; }) +
               std::ranges::count_if(images, [](TextureHandle image) { return bool(image); })) +
           m_modelPages.size();
}

TextureHandle SceneTextures::model_albedo() const {
    if (m_device.models[0])
        return m_device.models[0];
    return Gl::Resources::import_texture(m_render_registry,
                                         "static_model_albedo",
                                         m_staticModelTextureArray,
                                         ViewDimension::Array2D);
}
TextureHandle SceneTextures::model_normal() const {
    if (m_device.models[1])
        return m_device.models[1];
    return Gl::Resources::import_texture(
        m_render_registry, "static_model_normal", m_staticModelNormalArray, ViewDimension::Array2D);
}
TextureHandle SceneTextures::model_surface() const {
    if (m_device.models[2])
        return m_device.models[2];
    return Gl::Resources::import_texture(m_render_registry,
                                         "static_model_surface",
                                         m_staticModelSurfaceArray,
                                         ViewDimension::Array2D);
}

void SceneTextures::populate_gbuffer(RenderContext& ctx) {
    ctx.registry = &m_render_registry;
    ctx.scene_textures = this;
    ctx.terrain_roughness_valid = m_terrainRoughnessValid;
    ctx.skinned_albedo_layer = skinned_albedo_layer();
    ctx.skinned_normal_layer = skinned_normal_layer();
    // Each image stands alone: a scene may have models without ground.
    const auto pick = [&](TextureHandle image, const char* key, const u32& name) {
        return image ? image
                     : Gl::Resources::import_texture(
                           m_render_registry, key, name, ViewDimension::Array2D);
    };
    ctx.material_lut = material_lut();
    ctx.terrain_textures = pick(m_device.terrain, "terrain_textures", m_terrainTextureArray);
    ctx.terrain_normals = pick(m_device.normals, "terrain_normals", m_terrainNormalArray);
    ctx.terrain_roughness = pick(m_device.roughness, "terrain_roughness", m_terrainRoughnessArray);
    ctx.skinned_textures = pick(m_device.skinned, "skinned_textures", m_skinnedTextureArray);
    ctx.skinned_normals = pick(m_device.skin_normals, "skinned_normals", m_skinnedNormalArray);
}

TextureHandle SceneTextures::material_lut() const {
    if (m_device.materials)
        return m_device.materials;
    return Gl::Resources::import_texture(m_render_registry, "material_lut", m_materialLUT);
}

void SceneTextures::populate_lighting(RenderContext& ctx) const {
    ctx.registry = &m_render_registry;
    ctx.terrain_textures = m_device.terrain ? m_device.terrain
                                            : Gl::Resources::import_texture(m_render_registry,
                                                                            "terrain_textures",
                                                                            m_terrainTextureArray,
                                                                            ViewDimension::Array2D);
    ctx.material_lut = material_lut();
    ctx.emissive_lut_scale = kEmissiveLutScale;
    ctx.aether_field = m_field;
    ctx.aether_active = m_field_active;
    ctx.aether_polarity_active = m_field_active && m_field_dual;
    ctx.aether_extent = m_field_extent;
    ctx.aether_cell_size = m_cell_size;
    ctx.aether_world_origin = m_field_origin;
}

void SceneTextures::update_aether_field(std::span<const float> cells,
                                        glm::vec2 origin,
                                        int extent,
                                        float cell_size) {
    const auto side = static_cast<std::size_t>(extent);
    if (extent <= 0 || cells.size() != side * side) {
        m_field_active = false;
        return;
    }
    upload_field(cells, origin, extent, cell_size, false);
}

void SceneTextures::update_aether_field_dual(std::span<const float> energy,
                                             std::span<const float> polarity,
                                             glm::vec2 origin,
                                             int extent,
                                             float cell_size) {
    const auto side = static_cast<std::size_t>(extent);
    if (extent <= 0 || energy.size() != side * side || polarity.size() != energy.size()) {
        m_field_active = false;
        return;
    }
    std::vector<float> interleaved(energy.size() * 2);
    for (std::size_t i = 0; i < energy.size(); ++i) {
        interleaved[2 * i] = energy[i];
        interleaved[2 * i + 1] = polarity[i];
    }
    upload_field(interleaved, origin, extent, cell_size, true);
}

void SceneTextures::upload_field(
    std::span<const float> pixels, glm::vec2 origin, int extent, float cell_size, bool dual) {
    // A change of channel count also invalidates the previous sampled generation.
    if (!m_field || m_field_extent != extent || m_field_dual != dual) {
        m_field_active = false;
        if (m_field)
            (void)m_render_registry.release(m_field);
        TextureDesc desc;
        desc.width = desc.height = static_cast<u32>(extent);
        desc.format = dual ? StorageFormat::RG32F : StorageFormat::R32F;
        desc.min_filter = desc.mag_filter = SamplerFilter::Linear;
        desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToEdge;
        desc.expected_layout = "sampled";
        desc.debug_label = "render_pipeline.aetherfieldtexture";
        m_field = m_render_registry.create_texture("aether_field", desc);
        if (!m_field)
            return;
        m_field_extent = extent;
        m_field_dual = dual;
    }
    if (auto* device = PassResources::owner(m_field)) {
        if (!device->write(m_field, 0, 0, std::as_bytes(pixels))) {
            m_field_active = false;
            return;
        }
    } else {
        const Gl::TextureUnpack unpack;
        const GLenum format = dual ? GL_RG : GL_RED;
        glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(m_render_registry, m_field));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, extent, extent, format, GL_FLOAT, pixels.data());
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    m_field_origin = origin;
    m_cell_size = cell_size;
    m_field_active = true;
}

void Gl::Resources::destroy_tracked_texture(RenderResourceRegistry& registry, u32& id) {
    // The ledger borrows the address of the owner's name, including across mip changes.
    std::erase_if(registry.m_tracked_allocations,
                  [&id](const auto& entry) { return entry.second.gl_id == &id; });
    if (id) {
        registry.m_imports->retire_aliases(TextureHandle{}, id);
        glDeleteTextures(1, &id);
        id = 0;
    }
}

bool SceneTextures::upload_ground_patch(std::span<const glm::vec4> texels, int side) {
    if (side <= 0 ||
        texels.size() != static_cast<std::size_t>(side) * static_cast<std::size_t>(side))
        return false;
    if (auto* device = PassResources::current()) {
        if (!m_device.ground) {
            TextureDesc desc;
            desc.width = desc.height = static_cast<u32>(side);
            desc.format = StorageFormat::RGBA32F;
            desc.min_filter = desc.mag_filter = SamplerFilter::Linear;
            desc.debug_label = "props.ground_patch";
            m_device.ground = m_render_registry.create_texture("ground_patch", desc);
        }
        return device->write(m_device.ground, 0, 0, std::as_bytes(texels));
    }
    if (m_groundPatch == 0) {
        glCreateTextures(GL_TEXTURE_2D, 1, &m_groundPatch);
        if (m_groundPatch == 0)
            return false;
        Gl::label_gl_object(GL_TEXTURE, m_groundPatch, "props.ground_patch");
        glTextureStorage2D(m_groundPatch, 1, GL_RGBA32F, side, side);
        glTextureParameteri(m_groundPatch, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTextureParameteri(m_groundPatch, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTextureParameteri(m_groundPatch, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTextureParameteri(m_groundPatch, GL_TEXTURE_WRAP_T, GL_REPEAT);
    }
    glTextureSubImage2D(m_groundPatch, 0, 0, 0, side, side, GL_RGBA, GL_FLOAT, texels.data());
    return true;
}

void SceneTextures::bind_ground_patch() const {
    if (auto* device = PassResources::owner(m_device.ground)) {
        device->place(kGroundPatchUnit, m_device.ground);
        return;
    }
    glBindTextureUnit(kGroundPatchUnit, m_groundPatch);
    glBindSampler(kGroundPatchUnit, 0);
}

void SceneTextures::destroy() {
    m_skinned_pages.clear();
    m_skinned_layers.clear();
    release_model_pages();
    release_cover_pages();
    if (m_groundPatch != 0)
        glDeleteTextures(1, &m_groundPatch);
    m_groundPatch = 0;
    m_terrain_layer_means.clear();
    for (auto* texture : {&m_terrainTextureArray,
                          &m_terrainNormalArray,
                          &m_terrainRoughnessArray,
                          &m_materialLUT,
                          &m_skinnedTextureArray,
                          &m_skinnedNormalArray,
                          &m_staticModelTextureArray,
                          &m_staticModelNormalArray,
                          &m_staticModelSurfaceArray})
        Gl::Resources::destroy_tracked_texture(m_render_registry, *texture);
    for (const auto image : {m_device.terrain,
                             m_device.normals,
                             m_device.roughness,
                             m_device.materials,
                             m_device.ground,
                             m_device.skinned,
                             m_device.skin_normals,
                             m_device.models[0],
                             m_device.models[1],
                             m_device.models[2]})
        if (image)
            (void)m_render_registry.release(image);
    m_device = {};
    if (m_field)
        (void)m_render_registry.release(m_field);
    m_field = {};
    m_field_active = false;
    m_field_dual = false;
    m_field_extent = 0;
    m_field_origin = glm::vec2(0);
    m_cell_size = 24.0f;
    m_staticModelNextLayer = 0;
    m_skinned_sets = 0;
    m_terrainRoughnessValid = 0;
    m_terrain_texture_fallback_layers = 0;
}

SceneTextures::~SceneTextures() {
    destroy();
}

} // namespace Luminumbra::Rendering::Rhi
