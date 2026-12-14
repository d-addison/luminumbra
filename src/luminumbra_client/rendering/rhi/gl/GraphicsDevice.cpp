#include "../GraphicsDevice.h"

#include "../../AttributedGl.h"
#include "../../Shader.h"

#include <limits>
#include <type_traits>

namespace Luminumbra::Rendering::Rhi {
namespace {

// The immediate encoder only exposes the four slots used by the first draws.
// This stays below the GL 4.5 minimum without querying the driver on every draw.
constexpr Capabilities kCapabilities{Backend::Gl, 4, true};

GLenum texture_target(ViewDimension dimension) {
    return dimension == ViewDimension::Volume3D ? GL_TEXTURE_3D : GL_TEXTURE_2D;
}

bool valid_draw(const FullscreenDraw& draw) {
    constexpr auto max_extent = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    if (!draw.shader.IsValid() || !draw.target || draw.quad == 0 || draw.width == 0 ||
        draw.height == 0 || draw.width > max_extent || draw.height > max_extent ||
        draw.textures.size() > kCapabilities.fragment_texture_slots)
        return false;

    const auto* layout = draw.shader.DeclaredLayout();
    if (!layout || layout->samplers.size() != draw.textures.size())
        return false;
    for (std::size_t slot = 0; slot < draw.textures.size(); ++slot) {
        const auto& input = draw.textures[slot];
        const auto& expected = layout->samplers[slot];
        const GLenum type =
            input.dimension == ViewDimension::Volume3D ? GL_SAMPLER_3D : GL_SAMPLER_2D;
        if (input.name != expected.name || type != expected.type ||
            (!input.texture && !input.allow_unbound) ||
            (expected.unit >= 0 && expected.unit != static_cast<int>(slot)))
            return false;
    }
    return true;
}

void upload(const Shader& shader, const Parameter& parameter) {
    std::visit(
        [&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, int>)
                shader.setInt(parameter.name, value);
            else if constexpr (std::is_same_v<T, float>)
                shader.setFloat(parameter.name, value);
            else if constexpr (std::is_same_v<T, Vec2>)
                shader.setVec2(parameter.name, value);
            else if constexpr (std::is_same_v<T, Vec3>)
                shader.setVec3(parameter.name, value);
            else
                shader.setMat4(parameter.name, value);
        },
        parameter.value);
}

class GlDevice final : public Device, private CommandEncoder {
public:
    Capabilities capabilities() const override {
        return kCapabilities;
    }

    CommandEncoder& graphics() override {
        return *this;
    }

private:
    bool draw_fullscreen(const FullscreenDraw& draw) override {
        if (!valid_draw(draw))
            return false;

        glBindFramebuffer(GL_FRAMEBUFFER, draw.target.id);
        glViewport(0, 0, static_cast<GLsizei>(draw.width), static_cast<GLsizei>(draw.height));
        const GLboolean depth = glIsEnabled(GL_DEPTH_TEST);
        glDisable(GL_DEPTH_TEST);
        const GLboolean blend = glIsEnabled(GL_BLEND);
        glEnable(GL_BLEND);
        if (draw.blend == Blend::Additive)
            glBlendFunc(GL_ONE, GL_ONE);
        else
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        draw.shader.use();
        for (std::size_t slot = 0; slot < draw.textures.size(); ++slot) {
            const auto& input = draw.textures[slot];
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(slot));
            glBindTexture(texture_target(input.dimension), input.texture.id);
            draw.shader.setInt(input.name, static_cast<int>(slot));
        }
        for (const auto& parameter : draw.parameters)
            upload(draw.shader, parameter);
        glBindVertexArray(draw.quad);
        AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
        glBindVertexArray(0);

        // Preserve the legacy postconditions, including blend factors, viewport
        // and program. Only the snapshot consumer unbinds its sampled textures.
        if (draw.binding_exit == BindingExit::Unbind) {
            for (std::size_t slot = draw.textures.size(); slot > 0; --slot) {
                glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(slot - 1));
                glBindTexture(texture_target(draw.textures[slot - 1].dimension), 0);
            }
        }
        if (!blend)
            glDisable(GL_BLEND);
        if (depth)
            glEnable(GL_DEPTH_TEST);
        if (draw.binding_exit == BindingExit::Keep)
            glActiveTexture(GL_TEXTURE0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return true;
    }
};
} // namespace

Device& current_device() {
    static GlDevice device;
    return device;
}
} // namespace Luminumbra::Rendering::Rhi
