#pragma once

#include "../DiagnosticCapture.h"
#include "../RenderResourceHandles.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {
struct GBuffer;
struct RenderContext;
class Shader;

namespace Rhi {

namespace Gl {
class InspectorImage;
}
class SceneGeometry;

// A borrow identifies one publication, even when a later frame reuses the same storage.
// Only the image bridge can resolve it. Copies never extend the lifetime of a texture.
class InspectorImageView {
public:
    explicit operator bool() const {
        return !image_.expired();
    }

private:
    friend class Gl::InspectorImage;
    // What OpenGL calls the image, or its handle on another device.
    struct Name {
        std::uint32_t name = 0;
        TextureHandle image;
    };
    std::weak_ptr<const Name> image_;
};

// Render-thread storage for the fullscreen overlay, deferred replay and retained inspector.
// The owner and its context must outlive every active capture and surface scope.
class DebugView {
public:
    DebugView();
    ~DebugView();
    DebugView(const DebugView&) = delete;
    DebugView& operator=(const DebugView&) = delete;

    void init_shader(const std::filesystem::path& root_path);
    void reset_shader();
    void init_buffers();
    void destroy_buffers();
    void execute(const RenderContext& ctx, int view);

    class SurfaceFrame {
    public:
        SurfaceFrame(const RenderContext& ctx, const GBuffer& gbuffer, bool replay = false);
        bool ready() const;
        ~SurfaceFrame();
        SurfaceFrame(const SurfaceFrame&) = delete;
        SurfaceFrame& operator=(const SurfaceFrame&) = delete;

    private:
        DebugView* owner_ = nullptr;
        int exceptions_ = 0;
    };

    static Shader* surface_variant(Shader* base, bool ladder);
    static void unsupported_surface();
    static bool replaying();
    static void replay_depth_policy();
    // What a draw to the target must add while a surface scope is open, on a device where
    // each draw names its own outputs. The plane is the seventh output of the shaders.
    struct SurfaceOutput {
        TargetHandle target;
        TextureHandle plane;
        bool writes = false;   // Otherwise this program leaves the plane alone.
        bool replay = false;   // Nothing but the plane may change.
        bool overdraw = false; // Counts every fragment. Any other replay draws lines.
    };
    static std::optional<SurfaceOutput> surface_output(ProgramHandle program);

    struct InspectorPixel {
        DiagnosticId id{};
        std::array<float, 4> albedo{};
        std::array<float, 4> normal_depth{};
    };
    static_assert(sizeof(InspectorPixel) == 48);
    static std::string join(std::string_view table, const DiagnosticId& id);

    class Frame;
    std::shared_ptr<Frame> begin_frame(const RenderContext& ctx);
    static void end_frame(std::shared_ptr<Frame>& frame, const RenderContext& ctx);
    void invalidate();
    void release_if_disabled();

private:
    struct SurfaceState;
    std::unique_ptr<SurfaceState> m_surface;
    struct Snapshot;
    std::unique_ptr<Snapshot> m_snapshot;
    bool prepare_inspector_storage();
    void finish_frame(const RenderContext& ctx);
    bool retain_images(const RenderContext& ctx);
    bool retain_device_images(const RenderContext& ctx);
    void inspect_snapshot(const RenderContext& ctx);
    void describe_pixel(const InspectorPixel& pixel);
    void draw_without_opengl(const RenderContext& ctx, int view);
    void bind_sources(const RenderContext& ctx, Shader& shader, int view);
    std::unique_ptr<Shader> m_shader;
    std::unique_ptr<Shader> m_contribution_shader;
    std::uint32_t m_vao = 0;
    std::unique_ptr<SceneGeometry> m_triangle; // In place of the empty array without OpenGL.
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
