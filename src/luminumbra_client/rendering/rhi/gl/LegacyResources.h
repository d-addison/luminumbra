#pragma once

#include "../../RenderResourceHandles.h"

#include <glm/glm.hpp>
#include <span>
#include <vector>

// Transitional inputs for GL passes that still bind objects directly. These
// never cross the command encoder boundary. Remove as those passes migrate.
namespace Luminumbra::Rendering {
// Direct GL diagnostics still compare reflected shapes with native type codes.
enum class SamplerType;
bool operator==(SamplerType type, u32 legacy_type);

namespace Rhi::Gl {
u32 program_name(ProgramHandle program);
u32 query_name(TimestampHandle query);
u32 available_video_memory_kib();
void clear_array_level(int level, u32 format);
// Linear mean colour per layer of the bound sRGB array, from its 1x1 level.
std::vector<glm::vec4> bound_array_means(int level, int layers);

// Ground colour and height read by prop contact shading. Owns unit 14.
class GroundPatchTexture {
public:
    static constexpr u32 unit = 14;
    GroundPatchTexture() = default;
    ~GroundPatchTexture();
    GroundPatchTexture(const GroundPatchTexture&) = delete;
    GroundPatchTexture& operator=(const GroundPatchTexture&) = delete;
    bool upload(std::span<const glm::vec4> texels, int side);
    void bind() const;
    void reset();
    explicit operator bool() const {
        return name_ != 0;
    }

private:
    u32 name_ = 0;
};
float query_max_texture_anisotropy(float cap);
void set_bound_texture_array_anisotropy(float anisotropy);
} // namespace Rhi::Gl

struct TextureHandle {
    u32 id = 0;
    explicit operator bool() const {
        return id != 0;
    }
    bool operator==(const TextureHandle&) const = default;
};

struct FboHandle {
    u32 id = 0;
    bool valid = false;
    explicit operator bool() const {
        return valid;
    }
    bool operator==(const FboHandle&) const = default;
};

struct RenderbufferHandle {
    u32 id = 0;
    explicit operator bool() const {
        return id != 0;
    }
    bool operator==(const RenderbufferHandle&) const = default;
};

inline TextureHandle adopt_texture(u32 id) {
    return {id};
}
inline FboHandle adopt_fbo(u32 id) {
    return {id, true};
}
inline FboHandle default_framebuffer() {
    return adopt_fbo(0);
}
} // namespace Luminumbra::Rendering
