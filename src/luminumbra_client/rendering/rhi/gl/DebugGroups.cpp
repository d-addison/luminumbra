#include "../DebugGroups.h"
#include "../GpuProfiling.h"
#include "../PassResources.h"
#include "LegacyLabels.h"

#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering::Rhi {
namespace {
int& group_depth() {
    static thread_local int depth = 0;
    return depth;
}
} // namespace

int debug_group_depth() {
    return group_depth();
}

bool push_debug_group(const char* label) {
    if (without_opengl())
        return false;
    int& depth = group_depth();
    if (glPushDebugGroup && glPopDebugGroup) {
        glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0u, -1, label);
        ++depth;
        return true;
    }
    return false;
}

void pop_debug_group() {
    if (without_opengl())
        return;
    int& depth = group_depth();
    if (glPopDebugGroup && depth > 0) {
        glPopDebugGroup();
        --depth;
    }
}

namespace Gl {
static bool is_valid_gl_object_name(GLenum identifier, GLuint name) {
    switch (identifier) {
        case GL_BUFFER:
            return glIsBuffer(name) == GL_TRUE;
        case GL_FRAMEBUFFER:
            return glIsFramebuffer(name) == GL_TRUE;
        case GL_PROGRAM:
            return glIsProgram(name) == GL_TRUE;
        case GL_QUERY:
            return glIsQuery(name) == GL_TRUE;
        case GL_RENDERBUFFER:
            return glIsRenderbuffer(name) == GL_TRUE;
        case GL_TEXTURE:
            return glIsTexture(name) == GL_TRUE;
        case GL_VERTEX_ARRAY:
            return glIsVertexArray(name) == GL_TRUE;
        default:
            return true;
    }
}

void label_gl_object(GLenum identifier, GLuint name, const std::string& label) {
    if (name == 0) {
        return;
    }
    if (without_opengl())
        return;
#ifdef GL_VERSION_4_3
    if (glObjectLabel && is_valid_gl_object_name(identifier, name)) {
        glObjectLabel(identifier, name, -1, label.c_str());
    }
#else
    (void)identifier;
    (void)label;
#endif
}

} // namespace Gl

GpuMarkerSink OpenGlMarkerSink() {
    return {push_debug_group,
            pop_debug_group,
            [](RhiResourceKind kind, std::uint64_t id, const std::string& label) {
                if (without_opengl() || !glObjectLabel || id == 0 ||
                    id > (std::numeric_limits<GLuint>::max)())
                    return false;
                GLenum identifier = 0;
                switch (kind) {
                    case RhiResourceKind::Buffer:
                        identifier = GL_BUFFER;
                        break;
                    case RhiResourceKind::Texture:
                        identifier = GL_TEXTURE;
                        break;
                    case RhiResourceKind::Pipeline:
                        identifier = GL_PROGRAM;
                        break;
                    default:
                        return false;
                }
                const auto name = static_cast<GLuint>(id);
                if (!Gl::is_valid_gl_object_name(identifier, name))
                    return false;
                glObjectLabel(identifier, name, -1, label.c_str());
                return true;
            }};
}
} // namespace Luminumbra::Rendering::Rhi

namespace Luminumbra::Rendering::GlDebug {
void LabelGlObject(GLenum identifier, GLuint name, const std::string& label) {
    if (name == 0) {
        return;
    }
    if (Rhi::without_opengl())
        return;
#ifdef GL_VERSION_4_3
    if (glObjectLabel) {
        glObjectLabel(identifier, name, -1, label.c_str());
    }
#else
    (void)identifier;
    (void)label;
#endif
}

} // namespace Luminumbra::Rendering::GlDebug
