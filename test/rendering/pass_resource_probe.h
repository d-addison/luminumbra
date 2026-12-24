#pragma once

#include "luminumbra_client/rendering/FrameBufferObject.h"
#include "luminumbra_client/rendering/GBuffer.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/ShadowMap.h"
#include "luminumbra_client/rendering/rhi/DrawResources.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"

// Direct GL fixtures import their own objects at setup. Native readback always
// resolves the exact generation under observation, even after a replacement.
namespace RenderProbe {
using Luminumbra::Rendering::RenderContext;
using Luminumbra::Rendering::RenderResourceRegistry;
namespace Rhi = Luminumbra::Rendering::Rhi;
using Resources = Rhi::Gl::Resources;

inline auto Texture(RenderContext& ctx, std::string_view key, std::uint32_t image) {
    return Resources::import_texture(*ctx.registry, key, image);
}
inline auto Array(RenderResourceRegistry& registry, std::string_view key, std::uint32_t image) {
    return Resources::import_texture(registry, key, image, Rhi::ViewDimension::Array2D);
}
inline auto Target(RenderContext& ctx, std::uint32_t framebuffer) {
    return Resources::import_target(*ctx.registry, "fixture.scene", framebuffer);
}
inline auto Pane(RenderResourceRegistry& registry, std::uint32_t vao) {
    return Resources::import_geometry(registry, "glass.pane", vao);
}
inline auto Quad(RenderContext& ctx, std::uint32_t vao) {
    return Resources::import_geometry(*ctx.registry, "screen_quad", vao);
}
inline auto Depth(RenderContext& ctx, std::uint32_t depth) {
    return Resources::import_depth(*ctx.registry, "fixture.depth", depth);
}
template<class Owner, Rhi::ResourceKind K>
std::uint32_t Name(const Owner& source, Rhi::Handle<K> handle) {
    return Resources::name(source.owner, handle);
}
template<Rhi::ResourceKind K>
std::uint32_t Name(const RenderContext& ctx, Rhi::Handle<K> handle) {
    return Resources::name(ctx.registry, handle);
}
inline auto Framebuffer(const Luminumbra::Rendering::GBuffer& buffer) {
    return Name(buffer, buffer.target);
}
inline auto Framebuffer(const Luminumbra::Rendering::FrameBufferObject& buffer) {
    return Name(buffer, buffer.scene.target);
}
inline auto Framebuffer(const Luminumbra::Rendering::ShadowMap& map) {
    return Name(map, map.targets.depth_target);
}
inline auto DepthImage(const Luminumbra::Rendering::GBuffer& buffer) {
    return Name(buffer, buffer.depth());
}
inline auto DepthImage(const Luminumbra::Rendering::FrameBufferObject& buffer) {
    return Name(buffer, buffer.scene.depth);
}
} // namespace RenderProbe
