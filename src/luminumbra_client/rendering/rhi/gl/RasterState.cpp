#include "../RasterState.h"
#include "../../passes/PassDepthState.h"
#include "../PassResources.h"

#include <algorithm>
#include <array>

namespace Luminumbra::Rendering {

PassDepthState PassDepthState::QueryExternal() {
    // What the client sets at the start of a frame. Without OpenGL nothing ever changes it.
    if (Rhi::without_opengl())
        return {GL_GREATER, GL_TRUE, GL_TRUE};
    GLint function = 0;
    GLboolean mask = GL_FALSE;
    glGetIntegerv(GL_DEPTH_FUNC, &function);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &mask);
    return {static_cast<GLenum>(function), mask, glIsEnabled(GL_DEPTH_TEST)};
}

void PassDepthState::Restore() const noexcept {
    if (Rhi::without_opengl())
        return;
    glDepthFunc(function);
    glDepthMask(write_mask);
    if (test_enabled)
        glEnable(GL_DEPTH_TEST);
    else
        glDisable(GL_DEPTH_TEST);
}

namespace Rhi {
namespace {
constexpr auto comparisons = std::to_array<GLenum>(
    {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS});
constexpr std::array<GLenum, 2> origins{GL_LOWER_LEFT, GL_UPPER_LEFT};
constexpr std::array<GLenum, 2> modes{GL_NEGATIVE_ONE_TO_ONE, GL_ZERO_TO_ONE};
constexpr std::array<GLenum, 3> faces{GL_FRONT, GL_BACK, GL_FRONT_AND_BACK};

template<class T>
T decode(const auto& values, GLenum value) {
    return static_cast<T>(std::ranges::find(values, value) - values.begin());
}
template<class T>
T query(GLenum key, const auto& values) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return decode<T>(values, static_cast<GLenum>(value));
}
DepthState decode_depth(const PassDepthState& depth) {
    return {decode<DepthCompare>(comparisons, depth.function),
            depth.write_mask != GL_FALSE,
            depth.test_enabled != GL_FALSE};
}
} // namespace

DepthState DepthState::QueryExternal() {
    return decode_depth(PassDepthState::QueryExternal());
}

void DepthState::Restore() const noexcept {
    const auto index = static_cast<std::size_t>(function);
    if (index < comparisons.size())
        PassDepthState{comparisons[index], write_mask, test_enabled}.Restore();
}

RasterState RasterState::QueryExternal() {
    return QueryWithKnownDepth(PassDepthState::QueryExternal());
}

RasterState RasterState::QueryWithKnownDepth(const PassDepthState& known) {
    RasterState state;
    if (without_opengl()) {
        state.clip_origin = ClipOrigin::LowerLeft;
        state.clip_depth = ClipDepth::ZeroToOne;
        state.clear_depth = 0;
        state.cull_face = CullFace::Back;
        state.depth = decode_depth(known);
        state.cull_enabled = true;
        return state;
    }
    state.clip_origin = query<ClipOrigin>(GL_CLIP_ORIGIN, origins);
    state.clip_depth = query<ClipDepth>(GL_CLIP_DEPTH_MODE, modes);
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &state.clear_depth);
    state.cull_face = query<CullFace>(GL_CULL_FACE_MODE, faces);
    state.depth = decode_depth(known);
    state.cull_enabled = glIsEnabled(GL_CULL_FACE) != GL_FALSE;
    return state;
}

bool RasterState::valid() const noexcept {
    return static_cast<std::size_t>(depth.function) < comparisons.size() &&
           static_cast<std::size_t>(clip_origin) < origins.size() &&
           static_cast<std::size_t>(clip_depth) < modes.size() &&
           static_cast<std::size_t>(cull_face) < faces.size() && clear_depth >= 0 &&
           clear_depth <= 1;
}

void RasterState::Restore() const noexcept {
    if (!valid() || without_opengl())
        return;
    glClipControl(origins[static_cast<std::size_t>(clip_origin)],
                  modes[static_cast<std::size_t>(clip_depth)]);
    glClearDepth(clear_depth);
    depth.Restore();
    glCullFace(faces[static_cast<std::size_t>(cull_face)]);
    if (cull_enabled)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
}
} // namespace Rhi
} // namespace Luminumbra::Rendering
