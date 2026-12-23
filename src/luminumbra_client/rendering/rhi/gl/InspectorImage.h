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
        reset();
        if (name != 0) {
            image_ = std::make_shared<const std::uint32_t>(name);
        }
        InspectorImageView view;
        view.image_ = image_;
        return view;
    }
    void reset() {
        image_.reset();
    }
    static std::uint32_t resolve(const InspectorImageView& view) {
        const auto image = view.image_.lock();
        return image ? *image : 0;
    }

private:
    std::shared_ptr<const std::uint32_t> image_;
};

// Read one record from a completed gather, preserving the caller's buffer bindings.
[[nodiscard]] bool read_inspector_pixel(std::uint32_t buffer, DebugView::InspectorPixel& pixel);

} // namespace Luminumbra::Rendering::Rhi::Gl
