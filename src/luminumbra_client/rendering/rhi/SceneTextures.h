#pragma once

#include "../RenderResourceHandles.h"
#include "SkinnedPageStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
struct StaticTexture;
struct RenderContext;
class RenderResourceRegistry;
namespace Rhi {
struct LayeredImage;
class PassResources;
} // namespace Rhi
struct TerrainCullingTestPeer;
struct TextureFileTestPeer;

namespace Rhi {

// One context-thread owner per pipeline. Material parsing and residency
// policy stay with the host. Only the selected base and layer data cross here.
class SceneTextures {
public:
    static constexpr int kStaticModelTextureResolution = 512;
    static constexpr int kStaticModelTextureMips = 10; // down to 1x1

    explicit SceneTextures(RenderResourceRegistry& registry)
        : m_render_registry(registry)
        , m_skinned_pages(registry) {}
    ~SceneTextures();
    SceneTextures(const SceneTextures&) = delete;
    SceneTextures& operator=(const SceneTextures&) = delete;

    struct MaterialTextureLut {
        // Indexed by material ID. A missing layer keeps the base color or flat normal.
        std::array<int, 256> texture_layer{};
        std::array<int, 256> normal_layer{};
        std::array<float, 256> tiling{};
        std::array<float, 256> emissive_intensity{};
        std::array<float, 256> roughness{};
        std::array<bool, 256> roughness_set{};
        std::array<float, 256> metallic{};
        std::array<bool, 256> metallic_set{};
        std::array<float, 256> albedo_scale{};
        std::array<glm::vec3, 256> albedo_tint{};

        MaterialTextureLut() {
            texture_layer.fill(-1);
            normal_layer.fill(-1);
            tiling.fill(4.0f);
            roughness.fill(0.85f);
            albedo_scale.fill(1.0f);
            albedo_tint.fill(glm::vec3(1.0f));
        }
    };

    void init_terrain_textures(const std::filesystem::path& root, unsigned first_mip);
    void init_material_lut(const MaterialTextureLut& materials);
    // Growing respecifies the same GL names, so handles held elsewhere stay valid.
    void init_skinned_texture_array(int set_count = 1);
    void init_static_model_texture_array();
    bool load_skinned_texture_set(const std::filesystem::path& albedo_path,
                                  const std::filesystem::path& normal_path,
                                  int& albedo_layer_out,
                                  int& normal_layer_out);

    struct SkinnedTextureFiles {
        std::filesystem::path albedo;
        std::filesystem::path normal;
        std::filesystem::path surface; // Occlusion, roughness and metal.
    };
    // Plates of 256 pixels share parallel arrays. Other sizes, .ktx2 files and sets with a
    // surface map get their own pages. An empty path means the model has no such map. A file that
    // cannot be used is reported, turns its model into a magenta checker, and makes this false.
    bool load_skinned_texture_sets(const std::vector<SkinnedTextureFiles>& sets);
    // One text for each set that cannot be used.
    const std::vector<std::string>& skinned_errors() const {
        return m_skinned_errors;
    }
    // The same layer selects a set in both the colour and the normal array.
    // Negative for a set with its own page.
    int skinned_set_layer(u32 set) const;
    SkinnedPageStore& skinned_pages() {
        return m_skinned_pages;
    }
    const SkinnedPageStore& skinned_pages() const {
        return m_skinned_pages;
    }

    bool load_static_model_texture_set(const std::filesystem::path& albedo_path,
                                       const std::filesystem::path& normal_path,
                                       const std::filesystem::path& surface_path,
                                       int& albedo_layer_out,
                                       int& normal_layer_out);
    // Uploads three complete 512x512 RGBA mip chains (albedo, normal, surface) into the next
    // free layer and returns it, or -1 when the arrays are full.
    int upload_static_model_layer(const std::array<const unsigned char*, 3>& chains);

    // One kit material with its own size: base colour, normal, and occlusion, roughness and
    // metallic, each with a complete chain. Block-compressed images stay compressed.
    struct ModelPage {
        std::array<TextureHandle, 3> maps{};
        std::array<u32, 3> names{};
        float roughness = 0; // Mean, from the last level.
    };
    ModelPage upload_model_page(const std::array<StaticTexture, 3>& maps);
    void release_model_pages();
    // Part of static_model_texture_bytes(), but not of pinned_bytes().
    std::size_t model_page_bytes() const;

    // The surface of kit ground cover: base colour, normal, and occlusion, roughness, metallic
    // and thickness, each one array with a layer for every page. All pages share one side, level
    // count and storage, or the call throws std::invalid_argument. A second call replaces the
    // first.
    struct CoverArrays {
        std::array<TextureHandle, 3> maps{};
        std::array<u32, 3> names{};
    };
    CoverArrays upload_cover_pages(std::span<const std::array<StaticTexture, 3>> pages);
    void release_cover_pages();
    std::size_t cover_page_bytes() const;

    void update_aether_field(std::span<const float> cells,
                             glm::vec2 origin,
                             int extent,
                             float cell_size);
    void update_aether_field_dual(std::span<const float> energy,
                                  std::span<const float> polarity,
                                  glm::vec2 origin,
                                  int extent,
                                  float cell_size);

    // Linear mean colour of each terrain albedo layer, from its smallest mip.
    const std::vector<glm::vec4>& terrain_layer_means() const {
        return m_terrain_layer_means;
    }
    // Ground colour and height read by prop contact shading.
    static constexpr u32 kGroundPatchUnit = 14;
    bool upload_ground_patch(std::span<const glm::vec4> texels, int side);
    void bind_ground_patch() const;
    bool has_ground_patch() const {
        return m_groundPatch != 0 || m_device.ground;
    }

    void populate_lighting(RenderContext& ctx) const;
    void populate_gbuffer(RenderContext& ctx);
    TextureHandle material_lut() const;
    TextureHandle model_albedo() const;
    TextureHandle model_normal() const;
    TextureHandle model_surface() const;
    void destroy();

    bool has_terrain() const {
        return m_terrainTextureArray != 0 || m_device.terrain;
    }
    bool has_material_lut() const {
        return m_materialLUT != 0 || m_device.materials;
    }
    std::size_t terrain_fallback_layers() const {
        return m_terrain_texture_fallback_layers;
    }
    static std::size_t pinned_bytes(bool include_models, unsigned first_mip, u32 skinned_sets);
    // Albedo and normal pairs in the skinned arrays, one per animal model.
    u32 skinned_set_count() const;
    std::size_t static_model_texture_bytes() const;
    std::size_t texture_count() const;

    // Existing mesh and atlas hosts still consume native array bindings.
    u32 skinned_texture_array() const {
        return m_skinnedTextureArray;
    }
    u32 skinned_normal_array() const {
        return m_skinnedNormalArray;
    }
    int skinned_albedo_layer() const {
        const bool ready = (m_skinnedTextureArray && m_skinnedNormalArray) ||
                           (m_device.skinned && m_device.skin_normals);
        return ready ? 0 : -1;
    }
    int skinned_normal_layer() const {
        return skinned_albedo_layer();
    }
    u32 static_model_texture_array() const {
        return m_staticModelTextureArray;
    }
    u32 static_model_normal_array() const {
        return m_staticModelNormalArray;
    }
    u32 static_model_surface_array() const {
        return m_staticModelSurfaceArray;
    }

private:
    static constexpr int kSkinnedTextureResolution = 256;
    bool upload_skinned_texture(const std::filesystem::path& path, bool normal);
    bool write_skinned_layer(const unsigned char* pixels, u32 layer, bool normal);
    bool finish_skinned_textures();
    static StaticTexture read_skinned_plate(const std::filesystem::path& path, bool color);
    static std::array<std::future<StaticTexture>, 3>
    read_skinned_maps(const SkinnedTextureFiles& files);
    static SkinnedPageStore::Maps
    finish_skinned_maps(const SkinnedTextureFiles& files,
                        std::array<std::future<StaticTexture>, 3>& pending,
                        bool shared,
                        std::string& error);
    static constexpr int kStaticModelTextureLayers = 4;
    static constexpr float kEmissiveLutScale = 8.0f;

    friend struct Rendering::TerrainCullingTestPeer;
    friend struct Rendering::TextureFileTestPeer;
    struct LtexCpuImage {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t channels = 0;
        uint16_t mip_count = 0;
        std::vector<unsigned char> bytes; // full mip chain, level 0 first
    };

    // Reject malformed headers and payloads before publishing the mip chain.
    static bool load_ltex_cpu_image(const std::filesystem::path& path, LtexCpuImage& out);

    // The first level of one terrain plate at the chosen size, or null.
    static const unsigned char*
    load_plate(const std::filesystem::path& path, unsigned first_mip, LtexCpuImage& image);

    // The same images on a device other than OpenGL, which has no names for them.
    struct DeviceTextures {
        TextureHandle terrain, normals, roughness;
        TextureHandle materials, ground, skinned, skin_normals;
        std::array<TextureHandle, 3> models; // Albedo, normal, surface.
    };
    // Gives back what the slot held and makes the image anew.
    bool renew(PassResources& device,
               TextureHandle& slot,
               const char* key,
               const char* label,
               const LayeredImage& image);
    void init_device_terrain(PassResources& device,
                             const std::filesystem::path& root,
                             unsigned first_mip);
    ModelPage upload_device_page(PassResources& device, const std::array<StaticTexture, 3>& maps);
    CoverArrays upload_device_cover(PassResources& device,
                                    std::span<const std::array<StaticTexture, 3>> pages);

    void upload_field(
        std::span<const float> pixels, glm::vec2 origin, int extent, float cell_size, bool dual);
    RenderResourceRegistry& m_render_registry;
    u32 m_terrainTextureArray = 0;
    u32 m_terrainNormalArray = 0;
    u32 m_terrainRoughnessArray = 0;
    int m_terrainRoughnessValid = 0;
    std::size_t m_terrain_texture_fallback_layers = 0;
    std::vector<glm::vec4> m_terrain_layer_means;
    u32 m_groundPatch = 0;
    u32 m_materialLUT = 0;
    u32 m_skinnedTextureArray = 0;
    u32 m_skinnedNormalArray = 0;
    u32 m_skinned_sets = 0; // Set with the array, on either backend.
    SkinnedPageStore m_skinned_pages;
    std::vector<int> m_skinned_layers; // For each set, or empty before any were loaded.
    std::vector<std::string> m_skinned_errors;
    u32 m_staticModelTextureArray = 0;
    u32 m_staticModelNormalArray = 0;
    u32 m_staticModelSurfaceArray = 0;
    int m_staticModelNextLayer = 0;
    struct PageMap {
        u32 name = 0;
        std::size_t bytes = 0;
        TextureHandle image; // In place of the name, away from OpenGL.
    };
    std::deque<PageMap> m_modelPages; // The ledger borrows the address of each name.
    std::deque<PageMap> m_coverPages; // The same, one array for each of the three cover maps.
    DeviceTextures m_device;
    TextureHandle m_field;
    glm::vec2 m_field_origin{0.0f};
    float m_cell_size = 24.0f;
    int m_field_extent = 0;
    bool m_field_active = false;
    bool m_field_dual = false;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
