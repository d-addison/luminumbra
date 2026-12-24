#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <memory>
#include <string>

namespace Luminumbra::Rendering {
struct ImpostorAtlasTextures;
struct TreeBakeMaterials;
struct Vertex;

namespace Rhi {

// The pipeline still lends its three material arrays by name. Capture the
// borrowed generations once for all the views of this bake.
struct AtlasInputs {
    TextureHandle albedo, normal, surface;
};
AtlasInputs atlas_inputs(RenderResourceRegistry&, const TreeBakeMaterials&);

struct AtlasPart {
    std::span<const Vertex> vertices;
    std::span<const u32> indices;
    int layer, normal_layer;
    bool alpha_test, double_sided;
    // A tree with its branches joined to the trunk has no branch part. This is
    // said explicitly, so an unexpectedly empty part is still refused.
    bool absent = false;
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
};

class BakedAtlas;
namespace Gl {
BakedAtlas bake_atlas(const AtlasBake&, std::string& error);
}

// Own both colors together through coverage, view and switch validation.
// Only a successful runtime bake transfers them to the legacy pipeline.
class BakedAtlas {
public:
    BakedAtlas();
    ~BakedAtlas();
    BakedAtlas(BakedAtlas&&) noexcept;
    BakedAtlas& operator=(BakedAtlas&&) noexcept;
    explicit operator bool() const {
        return colors_ != nullptr;
    }
    [[nodiscard]] bool read_normal_rgb(std::span<u8> pixels, bool include_alpha = false) const;
    void release_to(ImpostorAtlasTextures& result);

private:
    friend BakedAtlas Gl::bake_atlas(const AtlasBake&, std::string&);
    struct Colors;
    std::unique_ptr<Colors> colors_;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
