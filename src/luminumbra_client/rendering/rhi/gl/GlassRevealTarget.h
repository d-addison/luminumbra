#pragma once

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {

// Zero-initialized queries fail closed. This value owns no GL resources; the
// validation and retry decisions can also be used without a current context.
struct GlassRevealDonor {
    bool is_texture = false;
    GLint target = 0;
    GLint width = 0;
    GLint height = 0;
    GLint internal_format = 0;
    GLint min_filter = 0;
    GLint mag_filter = 0;
};

constexpr const char*
GlassRevealDonorMismatch(const GlassRevealDonor& donor, GLint width, GLint height) {
    if (!donor.is_texture) {
        return "not a texture";
    }
    if (donor.target != GL_TEXTURE_2D) {
        return "target";
    }
    if (donor.width != width) {
        return "width";
    }
    if (donor.height != height) {
        return "height";
    }
    if (donor.internal_format != GL_R16F) {
        return "internal format";
    }
    if (donor.min_filter != GL_NEAREST) {
        return "min filter";
    }
    if (donor.mag_filter != GL_NEAREST) {
        return "mag filter";
    }
    return nullptr;
}

// Only a borrowed attachment gets a private retry. Private failure is terminal,
// which bounds framebuffer setup to two attempts and never transfers donor ownership.
constexpr bool RetryGlassRevealAttachment(bool borrowed, bool complete) {
    return borrowed && !complete;
}

} // namespace Luminumbra::Rendering::Rhi::Gl
