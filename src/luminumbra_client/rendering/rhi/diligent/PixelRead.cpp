#include "../ReadPixels.h"
#include "PassStorage.h"

#include "GraphicsAccessories.hpp"

#include <glm/gtc/packing.hpp>
#include <glm/vec4.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

struct Layout {
    std::uint32_t channels;
    bool bytes = false;
};
Layout layout_of(PixelFormat format) {
    switch (format) {
        case PixelFormat::RGB8:
            return {3, true};
        case PixelFormat::RGBA8:
            return {4, true};
        case PixelFormat::R32F:
        case PixelFormat::Depth32F:
            return {1};
        case PixelFormat::RGB32F:
            return {3};
        case PixelFormat::RGBA32F:
        case PixelFormat::RGBA32UI:
            return {4};
    }
    return {};
}

template<class T>
T value_at(const std::byte* from, std::uint32_t index) {
    T value;
    std::memcpy(&value, from + index * sizeof(T), sizeof(T));
    return value;
}

// As OpenGL gives a texel: missing colors are zero and a missing alpha is one. Encoded
// colors stay as stored.
glm::vec4 decode(const std::byte* texel, const TextureFormatAttribs& format) {
    if (format.Format == TEX_FORMAT_R11G11B10_FLOAT)
        return {glm::unpackF2x11_1x10(value_at<std::uint32_t>(texel, 0)), 1.0f};
    if (format.Format == TEX_FORMAT_RGB10A2_UNORM)
        return glm::unpackUnorm3x10_1x2(value_at<std::uint32_t>(texel, 0));
    glm::vec4 color{0, 0, 0, 1};
    for (std::uint32_t i = 0; i < format.NumComponents; ++i) {
        auto& channel = color[static_cast<glm::length_t>(i)];
        if (format.ComponentSize == 1)
            channel = static_cast<float>(value_at<std::uint8_t>(texel, i)) / 255.0f;
        else if (format.ComponentSize == 4)
            channel = value_at<float>(texel, i);
        else if (format.ComponentType == COMPONENT_TYPE_FLOAT)
            channel = glm::unpackHalf1x16(value_at<std::uint16_t>(texel, i));
        else
            channel = static_cast<float>(value_at<std::uint16_t>(texel, i)) / 65535.0f;
    }
    return color;
}

bool readable(const TextureFormatAttribs& format, PixelFormat wanted) {
    switch (format.ComponentType) {
        case COMPONENT_TYPE_UINT:
            return wanted == PixelFormat::RGBA32UI && format.ComponentSize == 4;
        case COMPONENT_TYPE_DEPTH:
            return wanted == PixelFormat::Depth32F && format.Format == TEX_FORMAT_D32_FLOAT;
        case COMPONENT_TYPE_FLOAT:
        case COMPONENT_TYPE_UNORM:
        case COMPONENT_TYPE_UNORM_SRGB:
            return wanted != PixelFormat::Depth32F && wanted != PixelFormat::RGBA32UI;
        case COMPONENT_TYPE_COMPOUND:
            return (format.Format == TEX_FORMAT_R11G11B10_FLOAT ||
                    format.Format == TEX_FORMAT_RGB10A2_UNORM) &&
                   wanted != PixelFormat::Depth32F && wanted != PixelFormat::RGBA32UI;
        default:
            return false;
    }
}

void encode(const std::byte* texel,
            const TextureFormatAttribs& format,
            PixelFormat wanted,
            std::byte* to) {
    if (wanted == PixelFormat::RGBA32UI) {
        std::array<std::uint32_t, 4> value{0, 0, 0, 1};
        std::memcpy(value.data(), texel, format.GetElementSize());
        std::memcpy(to, value.data(), sizeof value);
        return;
    }
    const auto color = decode(texel, format);
    const auto layout = layout_of(wanted);
    for (std::uint32_t i = 0; i < layout.channels; ++i) {
        const float channel = color[static_cast<glm::length_t>(i)];
        if (layout.bytes)
            to[i] = static_cast<std::byte>(std::lround(std::clamp(channel, 0.0f, 1.0f) * 255.0f));
        else
            std::memcpy(to + i * sizeof channel, &channel, sizeof channel);
    }
}
} // namespace

bool PassStorage::read(const PixelRead& read) {
    ITexture* image = nullptr;
    std::uint32_t level = 0, layer = 0;
    if (const auto* slice = std::get_if<TextureSlice>(&read.source)) {
        const auto* known = made(slice->texture) ? images_.find(slice->texture) : nullptr;
        image = known ? known->texture.RawPtr() : nullptr;
        level = slice->mip;
        layer = slice->layer;
    } else if (const auto* window = std::get_if<WindowBackBuffer>(&read.source)) {
        image = raster_.window_image();
        // The caller believes in a window of this size. Another one has other contents.
        if (image && (image->GetDesc().Width != window->extent.width ||
                      image->GetDesc().Height != window->extent.height))
            return false;
    } else {
        const auto& wanted = std::get<ColorAttachment>(read.source);
        const auto* target = made(wanted.target) ? images_.find(wanted.target) : nullptr;
        if (target && !wanted.index)
            image = target->color;
        else if (target && wanted.index <= target->more.size())
            image = target->more[wanted.index - 1];
    }
    if (!image)
        return false;
    const auto& desc = image->GetDesc();
    const auto& format = GetTextureFormatAttribs(desc.Format);
    const bool volume = desc.Type == RESOURCE_DIM_TEX_3D;
    if (level >= desc.MipLevels || !readable(format, read.format))
        return false;
    const auto size = GetMipLevelProperties(desc, level);
    const auto& [x, y, extent, row_length] = read.region;
    if (layer >= (volume ? size.Depth : desc.ArraySize) || extent.width > size.LogicalWidth ||
        extent.height > size.LogicalHeight || x > size.LogicalWidth - extent.width ||
        y > size.LogicalHeight - extent.height)
        return false;

    const std::size_t texel = format.GetElementSize();
    const auto pixels = device_.read(*image, texel, level, volume ? 0 : layer);
    const std::size_t plane = std::size_t{size.LogicalWidth} * size.LogicalHeight;
    const std::size_t first = volume ? layer * plane : 0;
    if (pixels.size() < (first + plane) * texel)
        return false;
    const auto layout = layout_of(read.format);
    const std::size_t wide = layout.channels * (layout.bytes ? 1 : sizeof(float));
    const std::size_t stride = row_length ? row_length : extent.width;
    for (std::size_t row = 0; row < extent.height; ++row) {
        for (std::size_t column = 0; column < extent.width; ++column) {
            const auto from = first + (y + row) * size.LogicalWidth + x + column;
            encode(pixels.data() + from * texel,
                   format,
                   read.format,
                   read.destination.data() + (row * stride + column) * wide);
        }
    }
    return true;
}

std::pair<std::uint32_t, std::uint32_t> PassStorage::size(TextureHandle image,
                                                          std::uint32_t level) const {
    const auto* known = made(image) ? images_.find(image) : nullptr;
    if (!known || level >= known->texture->GetDesc().MipLevels)
        return {};
    const auto size = GetMipLevelProperties(known->texture->GetDesc(), level);
    return {size.LogicalWidth, size.LogicalHeight};
}

ImageShape PassStorage::shape(TextureHandle image) const {
    const auto* known = made(image) ? images_.find(image) : nullptr;
    if (!known)
        return {};
    const auto& desc = known->texture->GetDesc();
    const bool volume = desc.Type == RESOURCE_DIM_TEX_3D;
    return {desc.Width,
            desc.Height,
            volume ? desc.Depth : desc.ArraySize,
            GetTextureFormatAttribs(desc.Format).NumComponents,
            volume};
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
