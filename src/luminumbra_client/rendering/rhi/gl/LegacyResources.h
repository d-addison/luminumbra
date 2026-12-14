#pragma once

#include "luminumbra/core/Types.h"

// Transitional inputs for GL passes that still bind objects directly. These
// never cross the command encoder boundary. Remove as those passes migrate.
namespace Luminumbra::Rendering {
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
