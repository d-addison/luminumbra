#pragma once

#include "../DrawHistory.h"
#include "Program.h"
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

// Straight lines between numbered corners, once for each instance. The program reads the corner
// at location 0 and the instance at locations 1 to 5, and has its parameters already.
struct LineDraw {
    static constexpr HistoryClass history_class = HistoryClass::Other;
    ProgramHandle program;
    std::span<const Vec3> corners;
    std::span<const u32> lines; // Two for each line.
    std::span<const LoadingInstance> instances;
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
