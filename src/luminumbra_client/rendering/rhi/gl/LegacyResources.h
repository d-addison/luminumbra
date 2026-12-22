#pragma once

#include "../../RenderResourceHandles.h"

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
