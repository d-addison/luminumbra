#pragma once

#include "../DebugView.h"

namespace Luminumbra::Rendering::Rhi::Gl {

// Keep the UI bridge independent of the context and the renderer's resource registry.
class InspectorImage {
public:
    InspectorImage() = default;
    InspectorImage(const InspectorImage&) = delete;
    InspectorImage& operator=(const InspectorImage&) = delete;

    InspectorImageView publish(std::uint32_t name) {
        return publish({name, {}}, name != 0);
    }
    // For a device other than OpenGL.
    InspectorImageView publish(TextureHandle image) {
        return publish({0, image}, static_cast<bool>(image));
    }
    void reset() {
        image_.reset();
    }
    static std::uint32_t resolve(const InspectorImageView& view) {
        const auto image = view.image_.lock();
        return image ? image->name : 0;
    }
    static TextureHandle resolve_image(const InspectorImageView& view) {
        const auto image = view.image_.lock();
        return image ? image->image : TextureHandle{};
    }

private:
    using Name = InspectorImageView::Name;
    InspectorImageView publish(const Name& name, bool valid) {
        reset();
        if (valid) {
            image_ = std::make_shared<const Name>(name);
        }
        InspectorImageView view;
        view.image_ = image_;
        return view;
    }
    std::shared_ptr<const Name> image_;
};

// Read one record from a completed gather, preserving the caller's buffer bindings.
[[nodiscard]] bool read_inspector_pixel(std::uint32_t buffer, DebugView::InspectorPixel& pixel);

} // namespace Luminumbra::Rendering::Rhi::Gl
