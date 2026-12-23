#pragma once

#include "../DrawHistory.h"
#include "luminumbra/core/Types.h"

#include <filesystem>
#include <memory>
#include <span>

namespace Luminumbra::Rendering {
class Camera;

namespace Rhi {

struct LoadingInstance {
    Mat4 transform;
    Vec4 color;
};

// The loading host owns the current framebuffer and reversed depth convention.
class LoadingDraw {
public:
    static constexpr HistoryClass history_class = HistoryClass::Other;

    LoadingDraw();
    ~LoadingDraw();
    [[nodiscard]] bool startup(const std::filesystem::path& root_path);
    void shutdown();
    [[nodiscard]] bool upload(std::span<const LoadingInstance> instances);
    void draw(const Camera&, float time) const;

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
