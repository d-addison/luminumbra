#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <memory>
#include <string>

namespace Luminumbra::Rendering {
struct ImpostorAtlasTextures;
struct StaticModelTex;
struct TreeBakeMaterials;
struct Vertex;

namespace Rhi {

// The pipeline still lends its three material arrays by name. Capture the
// borrowed generations once for all the views of this bake.
struct AtlasInputs {
    TextureHandle albedo, normal, surface;
};
AtlasInputs atlas_inputs(RenderResourceRegistry&, const TreeBakeMaterials&);
// The textures a kit gives one part. Zero names give null handles.
AtlasInputs atlas_page(RenderResourceRegistry&, std::size_t part, const std::array<u32, 3>& names);
// The same from whichever device has the maps.
AtlasInputs atlas_page(RenderResourceRegistry&, std::size_t part, const StaticModelTex& maps);

struct AtlasPart {
    std::span<const Vertex> vertices;
    std::span<const u32> indices;
    int layer, normal_layer;
    bool alpha_test, double_sided;
    // A tree with its branches joined to the trunk has no branch part. This is
    // said explicitly, so an unexpectedly empty part is still refused.
    bool absent = false;
    // Null uses the shared arrays of the bake. A kit page brings all three.
    AtlasInputs maps{};
    float transmitted_light = 0; // Share where the vertex share and cutout alpha are 1.
};

// Three indexed parts per view, in order. The caller selects the cameras
// and supplies tightly packed lower-left RGBA8 storage for coverage checks.
struct AtlasBake {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    const RenderResourceRegistry& resources;
    AtlasInputs inputs;
    std::array<AtlasPart, 3> parts;
    int grid, tile;
    std::span<const Mat4> views;
    std::span<u8> rgba;
    // Store the share of transmitted light in place of roughness.
    bool leaf_light = false;
};

// The arrays that a part reads: its own page, or those of the bake.
const AtlasInputs& part_maps(const AtlasBake&, const AtlasPart&);

struct AtlasLayers {
    int albedo = 0, normal = 0, surface = 0;
};
// Whether each part can be drawn from arrays with so many layers.
bool can_bake(const AtlasBake&, const std::array<AtlasLayers, 3>&);

// The GLSL of the bake. Every backend draws with the same text.
struct AtlasShader {
    const char *vertex, *fragment;
};
AtlasShader atlas_shader();

// Own both colors together through coverage, view and switch validation.
// Only a successful runtime bake transfers them to the legacy pipeline.
class BakedAtlas {
public:
    // The two images, as the backend that drew them keeps them.
    struct Images {
        virtual ~Images() = default;
        virtual bool read_normal_rgb(std::span<u8> pixels, bool include_alpha) const = 0;
        virtual void release_to(ImpostorAtlasTextures& result) = 0;
    };
    BakedAtlas();
    explicit BakedAtlas(std::unique_ptr<Images> images);
    ~BakedAtlas();
    BakedAtlas(BakedAtlas&&) noexcept;
    BakedAtlas& operator=(BakedAtlas&&) noexcept;
    explicit operator bool() const {
        return images_ != nullptr;
    }
    [[nodiscard]] bool read_normal_rgb(std::span<u8> pixels, bool include_alpha = false) const;
    void release_to(ImpostorAtlasTextures& result);

private:
    std::unique_ptr<Images> images_;
};
namespace Gl {
BakedAtlas bake_atlas(const AtlasBake&, std::string& error);
}

} // namespace Rhi
} // namespace Luminumbra::Rendering
