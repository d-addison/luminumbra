#pragma once

#include "../../RenderResourceHandles.h"
#include "DeviceVk.h"

#include "Sampler.h"

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
struct RenderbufferDesc;
struct TextureDesc;
namespace Rhi {
struct ImageDesc;
struct LayeredImage;
} // namespace Rhi
} // namespace Luminumbra::Rendering

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

enum class Filter {
    Nearest,
    Linear
};

// What a read outside the image returns. Repeat is the OpenGL default.
enum class Wrap {
    Clamp,
    Repeat
};

// Finds the entry with this handle. An empty handle finds nothing.
template<class Entries, class Handle>
auto* lookup(Entries& entries, Handle handle) {
    auto* found = handle ? entries.data() : entries.data() + entries.size();
    while (found != entries.data() + entries.size() && !(found->handle == handle))
        ++found;
    return found == entries.data() + entries.size() ? nullptr : found;
}
template<class Entries, class Entry>
void store(Entries& entries, Entry entry) {
    if (auto* known = lookup(entries, entry.handle))
        *known = std::move(entry);
    else
        entries.push_back(std::move(entry));
}

// The Vulkan format that holds every value of an OpenGL one. Three-channel
// formats gain an alpha, and every depth format becomes 32-bit float, because
// neither is sure to exist on a Vulkan driver. Unknown when there is none.
Diligent::TEXTURE_FORMAT vulkan_format(StorageFormat format);
bool lacks_alpha(StorageFormat format);

// The Vulkan image and target that stand for each OpenGL handle.
class ImageStore {
public:
    template<class T>
    using Ref = Diligent::RefCntAutoPtr<T>;
    struct Image {
        TextureHandle handle;
        Ref<Diligent::ITexture> texture;
        Ref<Diligent::ITextureView> view; // Carries the sampler.
        bool storage = false;             // Compute may write it.
    };
    struct Target {
        TargetHandle handle;
        Ref<Diligent::ITexture> color, depth;      // Either may be absent.
        std::vector<Ref<Diligent::ITexture>> more; // The color images after the first.
    };

    struct Depth {
        DepthHandle handle;
        Ref<Diligent::ITexture> texture;
    };

    explicit ImageStore(DeviceVk& device);

    // An empty image that the same description would give on OpenGL. False if the
    // format, or a filter that needs levels the image lacks, has no equivalent.
    bool create(TextureHandle handle, const Rendering::TextureDesc& desc, std::uint32_t levels = 1);
    bool create(TextureHandle handle, const LayeredImage& desc, const char* label);
    // What a compute pass writes. The levels start undefined, as on OpenGL.
    bool create(TextureHandle handle, const ImageDesc& desc, const char* label);
    // Depth that nothing samples.
    bool create(DepthHandle handle, const RenderbufferDesc& desc, const char* label);
    bool upload(TextureHandle handle, std::span<const std::byte> pixels, std::uint32_t level = 0);
    bool upload_layer(TextureHandle handle,
                      std::uint32_t level,
                      std::uint32_t layer,
                      std::span<const std::byte> pixels);
    // Whole rows of blocks of the first layer, from the given texel row on.
    bool upload_rows(TextureHandle handle,
                     std::uint32_t level,
                     std::uint32_t first,
                     std::span<const std::byte> pixels);
    bool fill_levels(TextureHandle handle);
    // What a draw reads from a unit that it names no image for. Null when nothing fits.
    void place(std::uint32_t unit, TextureHandle handle);
    Diligent::ITextureView* placed(std::uint32_t unit, ViewDimension dimension) const;
    // Level zero of an image with 16-bit float channels. Three channels gain an alpha of one
    // where the image stores four.
    bool upload_halves(TextureHandle handle, std::span<const float> texels);
    // Every channel of every layer. Only for a flat color image that targets can hold.
    bool clear(TextureHandle handle, float value);
    void bind(TextureHandle handle, Diligent::ITexture& texture, Filter filter, Wrap wrap);
    // With a sampler that no description here can name.
    void bind(TextureHandle handle, Diligent::ITexture& texture, Diligent::ISampler* sampler);
    void bind(TargetHandle handle, Diligent::ITexture* color, Diligent::ITexture* depth);
    void bind(DepthHandle handle, Diligent::ITexture& depth);
    // Forgets the handle. Commands already recorded keep the image alive.
    void erase(TextureHandle handle);
    void erase(TargetHandle handle);
    void erase(DepthHandle handle);
    // Every color image, in the order of the outputs.
    void bind(TargetHandle handle,
              std::span<Diligent::ITexture* const> colors,
              Diligent::ITexture* depth);
    // Two handles may name one OpenGL image. Gives the second the image of the first.
    bool share(TextureHandle handle, TextureHandle known);

    const Image* find(TextureHandle handle) const {
        return lookup(images_, handle);
    }
    const Target* find(TargetHandle handle) const {
        return lookup(targets_, handle);
    }
    const Depth* find(DepthHandle handle) const {
        return lookup(depths_, handle);
    }
    // An unbound OpenGL sampler reads opaque black. Vulkan needs a real image.
    Diligent::ITextureView* empty(ViewDimension dimension);
    Diligent::ISampler* sampler(Filter filter, Wrap wrap);

private:
    DeviceVk& device_;
    std::vector<Image> images_;
    std::vector<std::pair<std::uint32_t, TextureHandle>> placed_;
    std::vector<Target> targets_;
    std::vector<Depth> depths_;
    std::array<Ref<Diligent::ISampler>, 4> samplers_; // By filter, then wrap.
    std::array<Ref<Diligent::ITexture>, 3> empty_;    // By dimension: 2D, 3D, 2D array.
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
