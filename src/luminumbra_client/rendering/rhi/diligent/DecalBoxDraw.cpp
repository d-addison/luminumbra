#include "../DecalBoxDraw.h"
#include "FullscreenDevice.h"

#include "TextureView.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t box_vertices = 36;
constexpr std::uint32_t instance_block = 0; // The OpenGL binding.
} // namespace

struct FullscreenDevice::DecalSet {
    std::weak_ptr<const DecalBoxImages> source;
    Ref<ITextureView> atlas, receivers;
    Ref<ITextureView> blank; // Zero in alpha too, unlike the image for unbound samplers.
    Ref<ITexture> normals;
};

std::uint32_t
FullscreenDevice::plan_decals(const DecalBoxes& command, Program& program, Steps& steps) {
    const auto& gbuffer = command.gbuffer;
    auto* normal = texture(gbuffer.normal());
    auto* albedo = texture(gbuffer.albedo());
    const auto* position = images_.find(gbuffer.position());
    const auto* depth = images_.find(gbuffer.depth());
    const auto* authored = images_.find(gbuffer.authored());
    if (!normal || !albedo || !position || !depth || (gbuffer.authored() && !authored)) {
        refuse("an image of the scene target is not registered");
        return 0;
    }
    const auto& source = command.storage.images();
    if (!source || !source->width) {
        refuse("the decals have no atlas");
        return 0;
    }

    std::erase_if(decal_sets_, [](const auto& set) { return set->source.expired(); });
    auto known = std::ranges::find_if(
        decal_sets_, [&](const auto& set) { return set->source.lock() == source; });
    if (known == decal_sets_.end()) {
        const auto make = [&](const char* label,
                              Extent size,
                              TEXTURE_FORMAT format,
                              std::span<const std::byte> pixels,
                              Filter filter) {
            Diligent::TextureDesc desc;
            desc.Name = label;
            desc.Type = RESOURCE_DIM_TEX_2D;
            desc.Width = size.width;
            desc.Height = size.height;
            desc.Format = format;
            desc.Usage = USAGE_IMMUTABLE;
            desc.BindFlags = BIND_SHADER_RESOURCE;
            TextureSubResData level{pixels.data(), pixels.size() / size.height};
            const TextureData data{&level, 1};
            Ref<ITexture> image;
            device_.device().CreateTexture(desc, &data, &image);
            Ref<ITextureView> view;
            if (image) {
                TextureViewDesc whole;
                whole.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
                image->CreateView(whole, &view);
            }
            if (view)
                view->SetSampler(images_.sampler(filter, Wrap::Clamp));
            return view;
        };
        auto made = std::make_shared<DecalSet>();
        made->source = source;
        made->atlas = make("Decal atlas",
                           {source->width, source->height},
                           TEX_FORMAT_RGBA8_UNORM,
                           std::as_bytes(std::span(source->rgba)),
                           Filter::Linear);
        made->receivers = make("Decal receivers",
                               {kDecalReceiverTableSize, 1},
                               TEX_FORMAT_R16_UINT,
                               std::as_bytes(std::span(source->receivers)),
                               Filter::Nearest);
        constexpr std::array<std::byte, 4> zero{};
        made->blank =
            make("No authored surface", {1, 1}, TEX_FORMAT_RGBA8_UNORM, zero, Filter::Nearest);
        if (!made->atlas || !made->receivers || !made->blank) {
            refuse("the decal images could not be created");
            return 0;
        }
        known = decal_sets_.insert(decal_sets_.end(), std::move(made));
    }
    auto& set = **known;

    // Decals blend into the normals they also read, so they read a copy of this frame's.
    const auto [width, height] = command.extent;
    const auto format = normal->GetDesc().Format;
    if (!set.normals || set.normals->GetDesc().Width != width ||
        set.normals->GetDesc().Height != height || set.normals->GetDesc().Format != format)
        set.normals = device_.create_target("Decal normal copy", width, height, format);
    if (!copy_image(
            normal, command.extent, set.normals, command.extent, Filter::Nearest, nullptr, steps))
        return 0;
    TextureViewDesc whole;
    whole.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    Ref<ITextureView> normals;
    set.normals->CreateView(whole, &normals);
    if (!normals) {
        refuse("the copied normals cannot be read");
        return 0;
    }
    normals->SetSampler(images_.sampler(Filter::Nearest, Wrap::Clamp));

    Views views(program.source.samplers.size());
    give(program, views, "u_gPosition", position->view);
    give(program, views, "u_gDepth", depth->view);
    give(program, views, "u_normalCopy", normals);
    give(program, views, "u_authoredSurface", authored ? authored->view : set.blank);
    give(program, views, "u_decalAtlas", set.atlas);
    give(program, views, "u_receiverLut", set.receivers);
    if (!set_parameters(program, command.write))
        return 0;

    Step base;
    base.state.first_output = 1; // The shader has no output for the position.
    base.outputs[0] = normal;
    base.outputs[1] = albedo;
    base.extent = command.extent;
    base.count = box_vertices;
    IBuffer* block = nullptr;
    const DecalBoxInstance* uploaded = nullptr;
    bool complete = true;
    const auto draws = for_each_decal_draw(command.instances, [&](auto batch, DecalBoxPass pass) {
        if (batch.data() != uploaded) {
            // The shader declares the whole array, so a short batch is filled up.
            std::vector<DecalBoxInstance> records(kDecalBatchSize);
            std::ranges::copy(batch, records.begin());
            base.owned.clear();
            block = own(
                base, std::as_bytes(std::span(records)), BIND_UNIFORM_BUFFER, "Decal instances");
            uploaded = batch.data();
        }
        auto step = base;
        step.storage = {{instance_block, block}};
        step.instances = static_cast<std::uint32_t>(batch.size());
        auto* blending = step.state.blending.data();
        if (pass == DecalBoxPass::Colour) {
            // Coverage blends the normal and the color. The stored alpha of both, which is
            // the material and the roughness, stays.
            blending[0] = blending[1] = {true,
                                         BLEND_FACTOR_SRC_ALPHA,
                                         BLEND_FACTOR_INV_SRC_ALPHA,
                                         BLEND_FACTOR_ONE,
                                         BLEND_FACTOR_ZERO};
            blending[0].mask = COLOR_MASK_RED | COLOR_MASK_GREEN;
            blending[1].mask = COLOR_MASK_RGB;
        } else {
            // Only the roughness changes. An unsigned blend needs a draw for each sign.
            blending[0].mask = COLOR_MASK_NONE;
            blending[1] = {true,
                           BLEND_FACTOR_ONE,
                           BLEND_FACTOR_ONE,
                           BLEND_FACTOR_ONE,
                           BLEND_FACTOR_ONE,
                           COLOR_MASK_ALPHA,
                           pass == DecalBoxPass::RoughnessPlus ? BLEND_OPERATION_ADD
                                                               : BLEND_OPERATION_REV_SUBTRACT};
        }
        set_uniform(program.handle, "u_decalPass", static_cast<int>(pass));
        complete = block ? prepare(program, views, std::move(step), steps)
                         : refuse("the decal instances could not be uploaded");
        return complete;
    });
    return complete ? draws : 0;
}

std::uint32_t FullscreenDevice::draw_decal_boxes(const DecalBoxes& command) {
    if (command.instances.empty())
        return 0;
    auto* program = lookup(programs_, command.program);
    if (!program) {
        refuse("the decal program is not registered");
        return 0;
    }
    std::uint32_t draws = 0;
    const bool drawn = run(*program, [&](Steps& steps) {
        draws = plan_decals(command, *program, steps);
        return draws != 0;
    });
    return drawn ? draws : 0;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
