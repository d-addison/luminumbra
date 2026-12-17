#pragma once

#include <glad/glad.h>

namespace Luminumbra::Rendering {

// Compatibility for static, sky and waterfall callers still supplying native
// values. Migrated passes use Rhi::DepthState directly.
struct PassDepthState {
    GLenum function = GL_LESS;
    GLboolean write_mask = GL_TRUE;
    GLboolean test_enabled = GL_FALSE;

    static PassDepthState QueryExternal();
    void Restore() const noexcept;
};

} // namespace Luminumbra::Rendering
