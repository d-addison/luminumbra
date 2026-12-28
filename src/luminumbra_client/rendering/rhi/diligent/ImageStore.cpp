#include "ImageStore.h"

#include "../../RenderResourceRegistry.h"
#include "../Compute.h"
#include "../PassResources.h"

#include "GraphicsAccessories.hpp"
#include "TextureView.h"

#include <algorithm>
#include <glm/gtc/packing.hpp>
#include <optional>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

TEXTURE_ADDRESS_MODE address(SamplerWrap wrap) {
    switch (wrap) {
        case SamplerWrap::ClampToEdge:
            return TEXTURE_ADDRESS_CLAMP;
        case SamplerWrap::ClampToBorder:
            return TEXTURE_ADDRESS_BORDER;
        case SamplerWrap::MirroredRepeat:
            return TEXTURE_ADDRESS_MIRROR;
        default:
            return TEXTURE_ADDRESS_WRAP; // The OpenGL default.
    }
}

// Vulkan offers only these three border colors on every driver.
bool known_border(const std::array<float, 4>& color) {
    const bool rgb = color[0] == color[1] && color[1] == color[2];
    return rgb && ((color[0] == 0 && (color[3] == 0 || color[3] == 1)) ||
                   (color[0] == 1 && color[3] == 1));
}

std::optional<SamplerDesc> sampler_desc(const Rendering::TextureDesc& desc, std::uint32_t levels) {
    // The OpenGL default minification reads mip levels. Without them the image is
    // incomplete and reads black, which no caller can want.
    if (desc.min_filter == SamplerFilter::Default && levels < 2)
        return std::nullopt;
    if (desc.has_border_color && !known_border(desc.border_color))
        return std::nullopt;
    SamplerDesc result;
    result.Name = desc.debug_label;
    const bool compare = desc.compare != SamplerCompare::Disabled;
    const auto linear = compare ? FILTER_TYPE_COMPARISON_LINEAR : FILTER_TYPE_LINEAR;
    const auto point = compare ? FILTER_TYPE_COMPARISON_POINT : FILTER_TYPE_POINT;
    result.MagFilter = desc.mag_filter == SamplerFilter::Nearest ? point : linear;
    result.MinFilter = desc.min_filter == SamplerFilter::Linear ||
                               desc.min_filter == SamplerFilter::LinearMipmapLinear
                           ? linear
                           : point;
    if (compare && result.MagFilter != result.MinFilter)
        return std::nullopt;
    // Nearest-mipmap-linear is the default. The two plain filters read level zero.
    const bool mipmapped = desc.min_filter == SamplerFilter::LinearMipmapLinear ||
                           desc.min_filter == SamplerFilter::Default;
    result.MipFilter = mipmapped ? linear : point;
    if (!mipmapped)
        result.MaxLOD = 0;
    if (compare)
        result.ComparisonFunc = COMPARISON_FUNC_LESS_EQUAL;
    result.AddressU = address(desc.wrap_s);
    result.AddressV = address(desc.wrap_t);
    result.AddressW = address(desc.wrap_r);
    std::ranges::copy(desc.border_color, result.BorderColor);
    return result;
}
} // namespace

Diligent::TEXTURE_FORMAT vulkan_format(StorageFormat format) {
    switch (format) {
        case StorageFormat::R8Unorm:
            return TEX_FORMAT_R8_UNORM;
        case StorageFormat::RG8Unorm:
            return TEX_FORMAT_RG8_UNORM;
        case StorageFormat::RGB8Unorm:
        case StorageFormat::RGBA8Unorm:
            return TEX_FORMAT_RGBA8_UNORM;
        case StorageFormat::RGB8Srgb:
        case StorageFormat::RGBA8Srgb:
            return TEX_FORMAT_RGBA8_UNORM_SRGB;
        case StorageFormat::RGB10A2Unorm:
            return TEX_FORMAT_RGB10A2_UNORM;
        case StorageFormat::R16F:
            return TEX_FORMAT_R16_FLOAT;
        case StorageFormat::RG16F:
            return TEX_FORMAT_RG16_FLOAT;
        case StorageFormat::RGB16F:
        case StorageFormat::RGBA16F:
            return TEX_FORMAT_RGBA16_FLOAT;
        case StorageFormat::R32F:
            return TEX_FORMAT_R32_FLOAT;
        case StorageFormat::RG32F:
            return TEX_FORMAT_RG32_FLOAT;
        case StorageFormat::RGB32F:
        case StorageFormat::RGBA32F:
            return TEX_FORMAT_RGBA32_FLOAT;
        case StorageFormat::Depth24:
        case StorageFormat::Depth32F:
            return TEX_FORMAT_D32_FLOAT;
        case StorageFormat::Depth24Stencil8:
            return TEX_FORMAT_D32_FLOAT_S8X24_UINT;
        case StorageFormat::BC7Unorm:
            return TEX_FORMAT_BC7_UNORM;
        case StorageFormat::BC5Unorm:
            return TEX_FORMAT_BC5_UNORM;
        case StorageFormat::RGBA32UI:
            return TEX_FORMAT_RGBA32_UINT;
        case StorageFormat::Unknown:
            break;
    }
    return TEX_FORMAT_UNKNOWN;
}

bool lacks_alpha(StorageFormat format) {
    return format == StorageFormat::RGB8Unorm || format == StorageFormat::RGB8Srgb ||
           format == StorageFormat::RGB16F || format == StorageFormat::RGB32F;
}

ImageStore::ImageStore(DeviceVk& device)
    : device_(device) {
    for (std::size_t i = 0; i < samplers_.size(); ++i) {
        SamplerDesc desc;
        desc.Name = "Fullscreen input";
        desc.MinFilter = desc.MagFilter = desc.MipFilter =
            i / 2 == static_cast<std::size_t>(Filter::Linear) ? FILTER_TYPE_LINEAR
                                                              : FILTER_TYPE_POINT;
        desc.AddressU = desc.AddressV = desc.AddressW =
            i % 2 == static_cast<std::size_t>(Wrap::Repeat) ? TEXTURE_ADDRESS_WRAP
                                                            : TEXTURE_ADDRESS_CLAMP;
        device_.device().CreateSampler(desc, &samplers_[i]);
    }
}

Diligent::ISampler* ImageStore::sampler(Filter filter, Wrap wrap) {
    return samplers_[static_cast<std::size_t>(filter) * 2 + static_cast<std::size_t>(wrap)];
}

bool ImageStore::create(TextureHandle handle,
                        const Rendering::TextureDesc& source,
                        std::uint32_t levels) {
    const auto format = vulkan_format(source.format);
    const auto filtering = sampler_desc(source, levels);
    if (!handle || format == TEX_FORMAT_UNKNOWN || !filtering || !source.width || !source.height ||
        !levels)
        return false;
    Diligent::TextureDesc desc;
    desc.Name = source.debug_label;
    desc.Width = source.width;
    desc.Height = source.height;
    desc.Format = format;
    desc.MipLevels = levels;
    desc.Type = RESOURCE_DIM_TEX_2D;
    if (source.depth) {
        desc.Type = RESOURCE_DIM_TEX_3D;
        desc.Depth = source.depth;
    } else if (source.layers > 1) {
        desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
        desc.ArraySize = source.layers;
    }
    desc.Usage = USAGE_DEFAULT;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    const bool depth = GetTextureFormatAttribs(format).IsDepthStencil();
    if (depth)
        desc.BindFlags |= BIND_DEPTH_STENCIL;
    else if (!block_compressed(source.format))
        desc.BindFlags |= BIND_RENDER_TARGET;
    const bool storage = format == TEX_FORMAT_RGBA16_FLOAT || format == TEX_FORMAT_R32_FLOAT ||
                         format == TEX_FORMAT_RGBA32_FLOAT;
    // Vulkan promises storage use of these formats on every driver.
    if (storage)
        desc.BindFlags |= BIND_UNORDERED_ACCESS;
    Image image{handle, {}, {}, false};
    device_.device().CreateTexture(desc, nullptr, &image.texture);
    if (!image.texture)
        return false;

    Ref<ISampler> sampler;
    device_.device().CreateSampler(*filtering, &sampler);
    TextureViewDesc view;
    view.Name = source.debug_label;
    view.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    // OpenGL reads one where a format has no alpha.
    if (lacks_alpha(source.format))
        view.Swizzle.A = TEXTURE_COMPONENT_SWIZZLE_ONE;
    image.texture->CreateView(view, &image.view);
    if (!sampler || !image.view)
        return false;
    image.view->SetSampler(sampler);
    store(images_, std::move(image));
    return true;
}

bool ImageStore::create(TextureHandle handle, const LayeredImage& source, const char* label) {
    auto format = vulkan_format(source.format);
    const bool blocks = block_compressed(source.format);
    if (format == TEX_FORMAT_BC7_UNORM && source.srgb_blocks)
        format = TEX_FORMAT_BC7_UNORM_SRGB;
    if (!handle || format == TEX_FORMAT_UNKNOWN || !source.side || !source.layers ||
        !source.levels || (blocks && !device_.snapshot().adapter.block_compression))
        return false;
    Diligent::TextureDesc desc;
    desc.Name = label;
    desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
    desc.Width = desc.Height = source.side;
    desc.ArraySize = source.layers;
    desc.MipLevels = source.levels;
    desc.Format = format;
    desc.Usage = USAGE_DEFAULT;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    if (!blocks && source.levels > 1) {
        desc.BindFlags |= BIND_RENDER_TARGET;
        desc.MiscFlags = MISC_TEXTURE_FLAG_GENERATE_MIPS;
    }
    Image image{handle, {}, {}, false};
    device_.device().CreateTexture(desc, nullptr, &image.texture);
    if (!image.texture)
        return false;
    // As far as OpenGL goes for the same images.
    constexpr std::uint8_t sharpest = 8;
    SamplerDesc filtering;
    filtering.Name = label;
    filtering.AddressU = filtering.AddressV = filtering.AddressW = TEXTURE_ADDRESS_WRAP;
    filtering.MinFilter = filtering.MagFilter = filtering.MipFilter = FILTER_TYPE_LINEAR;
    const auto offered = device_.device().GetAdapterInfo().Sampler.MaxAnisotropy;
    if (source.anisotropic && offered > 1) {
        filtering.MinFilter = filtering.MagFilter = FILTER_TYPE_ANISOTROPIC;
        filtering.MipFilter = FILTER_TYPE_ANISOTROPIC;
        filtering.MaxAnisotropy = std::min<Uint32>(offered, sharpest);
    }
    Ref<ISampler> sampler;
    device_.device().CreateSampler(filtering, &sampler);
    TextureViewDesc view;
    view.Name = label;
    view.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    image.texture->CreateView(view, &image.view);
    if (!sampler || !image.view)
        return false;
    image.view->SetSampler(sampler);
    store(images_, std::move(image));
    return true;
}

bool ImageStore::create(TextureHandle handle, const ImageDesc& source, const char* label) {
    const bool volume = source.dimension == ViewDimension::Volume3D;
    if (!handle || source.dimension == ViewDimension::Array2D || !source.width || !source.height ||
        !source.depth || !source.levels || (volume ? source.levels != 1 : source.depth != 1))
        return false;
    Diligent::TextureDesc desc;
    desc.Name = label;
    desc.Type = volume ? RESOURCE_DIM_TEX_3D : RESOURCE_DIM_TEX_2D;
    desc.Width = source.width;
    desc.Height = source.height;
    desc.Depth = source.depth;
    desc.MipLevels = source.levels;
    desc.Format =
        source.format == ImageFormat::R32Float ? TEX_FORMAT_R32_FLOAT : TEX_FORMAT_RGBA16_FLOAT;
    desc.Usage = USAGE_DEFAULT;
    desc.BindFlags = BIND_SHADER_RESOURCE | BIND_UNORDERED_ACCESS;
    Image image{handle, {}, {}, true};
    device_.device().CreateTexture(desc, nullptr, &image.texture);
    if (!image.texture)
        return false;
    TextureViewDesc view;
    view.Name = label;
    view.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    image.texture->CreateView(view, &image.view);
    if (!image.view)
        return false;
    // Volumes are read smoothly and pyramids by exact level, as on OpenGL.
    image.view->SetSampler(
        sampler(volume || source.linear ? Filter::Linear : Filter::Nearest, Wrap::Clamp));
    store(images_, std::move(image));
    return true;
}

bool ImageStore::create(DepthHandle handle, const RenderbufferDesc& source, const char* label) {
    const auto format = vulkan_format(source.format);
    if (!handle || !source.width || !source.height || format == TEX_FORMAT_UNKNOWN ||
        !GetTextureFormatAttribs(format).IsDepthStencil())
        return false;
    Diligent::TextureDesc desc;
    desc.Name = label;
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = source.width;
    desc.Height = source.height;
    desc.Format = format;
    desc.Usage = USAGE_DEFAULT;
    desc.BindFlags = BIND_DEPTH_STENCIL;
    Ref<ITexture> texture;
    device_.device().CreateTexture(desc, nullptr, &texture);
    if (!texture)
        return false;
    store(depths_, Depth{handle, std::move(texture)});
    return true;
}

bool ImageStore::upload(TextureHandle handle,
                        std::span<const std::byte> pixels,
                        std::uint32_t level) {
    const auto* image = find(handle);
    if (!image || level >= image->texture->GetDesc().MipLevels)
        return false;
    const auto& desc = image->texture->GetDesc();
    const auto mip = GetMipLevelProperties(desc, level);
    const auto slices = desc.Type == RESOURCE_DIM_TEX_2D_ARRAY ? desc.ArraySize : 1u;
    if (pixels.size() != mip.MipSize * slices)
        return false;
    for (std::uint32_t slice = 0; slice < slices; ++slice)
        if (!upload_layer(handle, level, slice, pixels.subspan(slice * mip.MipSize, mip.MipSize)))
            return false;
    return true;
}

bool ImageStore::upload_layer(TextureHandle handle,
                              std::uint32_t level,
                              std::uint32_t layer,
                              std::span<const std::byte> pixels) {
    const auto* image = find(handle);
    if (!image)
        return false;
    const auto& desc = image->texture->GetDesc();
    const auto layers = desc.Type == RESOURCE_DIM_TEX_2D_ARRAY ? desc.ArraySize : 1u;
    if (level >= desc.MipLevels || layer >= layers)
        return false;
    const auto mip = GetMipLevelProperties(desc, level);
    if (pixels.size() != mip.MipSize)
        return false;
    device_.context().UpdateTexture(image->texture,
                                    level,
                                    layer,
                                    Box(0, mip.LogicalWidth, 0, mip.LogicalHeight, 0, mip.Depth),
                                    {pixels.data(), mip.RowSize, mip.DepthSliceSize},
                                    RESOURCE_STATE_TRANSITION_MODE_NONE,
                                    RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    return true;
}

bool ImageStore::upload_rows(TextureHandle handle,
                             std::uint32_t level,
                             std::uint32_t first,
                             std::span<const std::byte> pixels) {
    const auto* image = find(handle);
    if (!image || level >= image->texture->GetDesc().MipLevels || pixels.empty())
        return false;
    const auto& desc = image->texture->GetDesc();
    const auto mip = GetMipLevelProperties(desc, level);
    const std::uint32_t block = GetTextureFormatAttribs(desc.Format).BlockHeight;
    const auto rows = static_cast<std::uint32_t>(pixels.size() / mip.RowSize) * block;
    if (pixels.size() % mip.RowSize || first % block || first >= mip.LogicalHeight ||
        rows > mip.StorageHeight - first)
        return false;
    device_.context().UpdateTexture(
        image->texture,
        level,
        0,
        Box(0, mip.LogicalWidth, first, std::min(first + rows, mip.LogicalHeight)),
        {pixels.data(), mip.RowSize, pixels.size()},
        RESOURCE_STATE_TRANSITION_MODE_NONE,
        RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    return true;
}

bool ImageStore::fill_levels(TextureHandle handle) {
    const auto* image = find(handle);
    if (!image || !(image->texture->GetDesc().MiscFlags & MISC_TEXTURE_FLAG_GENERATE_MIPS))
        return false;
    device_.context().GenerateMips(image->texture->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE));
    return true;
}

void ImageStore::place(std::uint32_t unit, TextureHandle handle) {
    std::erase_if(placed_, [&](const auto& known) { return known.first == unit; });
    if (handle)
        placed_.emplace_back(unit, handle);
}

Diligent::ITextureView* ImageStore::placed(std::uint32_t unit, ViewDimension dimension) const {
    const auto known =
        std::ranges::find(placed_, unit, &std::pair<std::uint32_t, TextureHandle>::first);
    const auto* image = known == placed_.end() ? nullptr : find(known->second);
    if (!image)
        return nullptr;
    const auto type = image->texture->GetDesc().Type;
    const bool fits = dimension == ViewDimension::Volume3D  ? type == RESOURCE_DIM_TEX_3D
                      : dimension == ViewDimension::Array2D ? type == RESOURCE_DIM_TEX_2D_ARRAY
                                                            : type == RESOURCE_DIM_TEX_2D;
    return fits ? image->view.RawPtr() : nullptr;
}

bool ImageStore::upload_halves(TextureHandle handle, std::span<const float> texels) {
    const auto* image = find(handle);
    if (!image)
        return false;
    const auto& desc = image->texture->GetDesc();
    const auto& format = GetTextureFormatAttribs(desc.Format);
    if (format.ComponentType != COMPONENT_TYPE_FLOAT || format.ComponentSize != 2)
        return false;
    const auto count = std::size_t{desc.Width} * desc.Height * desc.ArraySizeOrDepth();
    const std::size_t stored = format.NumComponents;
    const auto given = texels.size() / count;
    if (texels.size() % count || (given != stored && !(given == 3 && stored == 4)))
        return false;
    std::vector<std::uint16_t> halves(count * stored, glm::packHalf1x16(1.0f));
    for (std::size_t texel = 0; texel < count; ++texel)
        for (std::size_t channel = 0; channel < given; ++channel)
            halves[texel * stored + channel] = glm::packHalf1x16(texels[texel * given + channel]);
    return upload(handle, std::as_bytes(std::span(halves)));
}

bool ImageStore::clear(TextureHandle handle, float value) {
    const auto* image = find(handle);
    if (!image || !image->texture->GetDesc().Is2D() ||
        !(image->texture->GetDesc().BindFlags & BIND_RENDER_TARGET))
        return false;
    const float color[4] = {value, value, value, value};
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    auto* view = image->texture->GetDefaultView(TEXTURE_VIEW_RENDER_TARGET);
    auto& context = device_.context();
    context.SetRenderTargets(1, &view, nullptr, transition);
    context.ClearRenderTarget(view, color, transition);
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    return true;
}

void ImageStore::bind(TextureHandle handle, Diligent::ITexture& texture, Filter filter, Wrap wrap) {
    bind(handle, texture, sampler(filter, wrap));
}

void ImageStore::bind(TextureHandle handle,
                      Diligent::ITexture& texture,
                      Diligent::ISampler* sampler) {
    // A view of its own, because the sampler belongs to the view.
    TextureViewDesc desc;
    desc.Name = "Fullscreen input";
    desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    Image image{handle, Ref<ITexture>(&texture), {}, false};
    texture.CreateView(desc, &image.view);
    if (image.view)
        image.view->SetSampler(sampler);
    store(images_, std::move(image));
}

bool ImageStore::share(TextureHandle handle, TextureHandle known) {
    const auto* image = find(known);
    if (!handle || !image)
        return false;
    auto copy = *image;
    copy.handle = handle;
    store(images_, std::move(copy));
    return true;
}

void ImageStore::bind(TargetHandle handle, Diligent::ITexture* color, Diligent::ITexture* depth) {
    store(targets_, Target{handle, Ref<ITexture>(color), Ref<ITexture>(depth), {}});
}
void ImageStore::bind(TargetHandle handle,
                      std::span<Diligent::ITexture* const> colors,
                      Diligent::ITexture* depth) {
    Target target{
        handle, Ref<ITexture>(colors.empty() ? nullptr : colors[0]), Ref<ITexture>(depth), {}};
    for (std::size_t i = 1; i < colors.size(); ++i)
        target.more.emplace_back(colors[i]);
    store(targets_, std::move(target));
}

void ImageStore::bind(DepthHandle handle, Diligent::ITexture& depth) {
    store(depths_, Depth{handle, Ref<ITexture>(&depth)});
}

void ImageStore::erase(TextureHandle handle) {
    std::erase_if(images_, [&](const Image& known) { return known.handle == handle; });
}
void ImageStore::erase(TargetHandle handle) {
    std::erase_if(targets_, [&](const Target& known) { return known.handle == handle; });
}

void ImageStore::erase(DepthHandle handle) {
    std::erase_if(depths_, [&](const Depth& known) { return known.handle == handle; });
}

Diligent::ITextureView* ImageStore::empty(ViewDimension dimension) {
    std::size_t index = 0;
    Diligent::TextureDesc desc;
    desc.Name = "Unbound input";
    desc.Type = RESOURCE_DIM_TEX_2D;
    if (dimension == ViewDimension::Volume3D) {
        index = 1;
        desc.Type = RESOURCE_DIM_TEX_3D;
    } else if (dimension == ViewDimension::Array2D) {
        index = 2;
        desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
    }
    auto& texture = empty_[index];
    if (!texture) {
        desc.Width = desc.Height = 1;
        desc.Format = TEX_FORMAT_RGBA8_UNORM;
        desc.Usage = USAGE_IMMUTABLE;
        desc.BindFlags = BIND_SHADER_RESOURCE;
        constexpr std::array<std::uint8_t, 4> black{0, 0, 0, 255};
        TextureSubResData level(black.data(), black.size(), black.size());
        const TextureData data(&level, 1);
        device_.device().CreateTexture(desc, &data, &texture);
        if (!texture)
            return nullptr;
        texture->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE)
            ->SetSampler(sampler(Filter::Nearest, Wrap::Clamp));
        // A compute dispatch only moves the images it was given to a readable state.
        const StateTransitionDesc readable(texture,
                                           RESOURCE_STATE_UNKNOWN,
                                           RESOURCE_STATE_SHADER_RESOURCE,
                                           STATE_TRANSITION_FLAG_UPDATE_STATE);
        device_.context().TransitionResourceStates(1, &readable);
    }
    return texture->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
