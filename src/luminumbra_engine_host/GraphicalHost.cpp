// Engine-only graphical host. It opens a window and draws plain terrain with the full
// renderer, and links no game code (see luminumbra_engine_graphical in src/CMakeLists.txt).
//
//   luminumbra_engine_graphical <content-root> <preset.json> <output-dir> [--visible]
//
// Writes empty.ppm (before any terrain exists) and terrain.ppm (after it is streamed and
// uploaded) and prints one line. The window stays hidden unless --visible is given.

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/PixelIo.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/rhi/ReadPixels.h"
#include "luminumbra_client/rendering/rhi/WindowHost.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <cstdio>
#include <cstring>
#include <entt/entt.hpp>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace Rendering = Luminumbra::Rendering;

constexpr int kWidth = 320;
constexpr int kHeight = 180;
constexpr int kMaxFrames = 600;

std::filesystem::path Utf8Path(const char* text) {
    return std::filesystem::path(std::u8string(text, text + std::strlen(text)));
}

template<class Service>
struct Running {
    Service system;
    template<class... Args>
    explicit Running(Args... args) {
        system.startup(args...);
    }
    ~Running() {
        system.shutdown();
    }
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;
};

// The GL objects must go before the window, on every path out.
struct Renderer {
    std::unique_ptr<Rendering::RenderPipeline> pipeline =
        std::make_unique<Rendering::RenderPipeline>();
    explicit Renderer(const std::filesystem::path& root) {
        if (!pipeline->startup(kWidth, kHeight, root))
            throw std::runtime_error("The renderer did not start");
    }
    ~Renderer() {
        pipeline->shutdown();
    }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
};

int Run(const std::filesystem::path& root,
        const std::filesystem::path& preset_path,
        const std::filesystem::path& output,
        bool hidden) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(preset_path, root);
    if (!preset.ok)
        throw std::invalid_argument(preset.errors.empty() ? "Cannot load preset"
                                                          : preset.errors.front());

    Rendering::Rhi::WindowHost window;
    if (!window.initialize() ||
        !window.create({.width = kWidth, .height = kHeight, .hidden = hidden, .unscaled = true}) ||
        !window.load_graphics())
        throw std::runtime_error("Cannot open an OpenGL 4.5 window");

    Running<Luminumbra::JobSystem> jobs(2);
    Running<Luminumbra::Systems::PhysicsSystem> physics;
    entt::registry registry;
    Luminumbra::Systems::SHIELD_WorldSystem world(&jobs.system, nullptr, preset.params, 79);
    Renderer renderer(root);
    auto& pipeline = *renderer.pipeline;
    pipeline.set_time_of_day(0.5f);
    pipeline.set_time_of_day_hold(true);

    Rendering::Camera camera(glm::vec3(8.0f, world.GetTerrainHeightAt(8.0f, 8.0f) + 6.0f, 8.0f),
                             glm::vec3(0.0f, 1.0f, 0.0f),
                             Rendering::YAW,
                             -20.0f);

    const auto draw = [&](const char* capture) {
        window.begin_frame();
        pipeline.render_frame(registry, world, camera, 1.0f / 60.0f);
        std::vector<unsigned char> pixels;
        if (capture && (!Rendering::Rhi::read_backbuffer_rgb8(window, kWidth, kHeight, pixels) ||
                        !Rendering::WritePixelBufferPpm(output / capture, kWidth, kHeight, pixels)))
            throw std::runtime_error(std::string("Cannot save ") + capture);
        if (!window.present())
            throw std::runtime_error("Cannot present a frame");
    };
    draw("empty.ppm");

    const Luminumbra::Vec3 anchor(camera.Position);
    world.update(registry, anchor, &physics.system);
    if (!world.EnsureSurfaceReadyNear(anchor, &physics.system, 3, 1))
        throw std::runtime_error("Terrain did not become ready");
    world.wait_for_streaming_jobs();

    // The first frames adopt meshes under a budget. Stop when nothing waits.
    int frames = 0;
    std::size_t uploads = 0;
    for (std::size_t waiting = 1; waiting != 0 || uploads == 0; ++frames) {
        if (frames == kMaxFrames)
            throw std::runtime_error("Terrain uploads did not finish");
        draw(nullptr);
        const auto& stats = pipeline.get_last_mesh_upload_stats();
        uploads += stats.terrain_budget.adopted;
        waiting = stats.terrain_uploads_deferred;
    }
    draw("terrain.ppm");
    std::printf("engine-graphical ok preset=%s frames=%d uploads=%zu\n",
                preset.preset_content_hash.c_str(),
                frames,
                uploads);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const bool visible = argc == 5 && std::strcmp(argv[4], "--visible") == 0;
    if (argc != 4 && !visible) {
        std::fprintf(stderr,
                     "usage: luminumbra_engine_graphical <content-root> <preset.json> "
                     "<output-dir> [--visible]\n");
        return 2;
    }
    try {
        return Run(Utf8Path(argv[1]), Utf8Path(argv[2]), Utf8Path(argv[3]), !visible);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "engine-graphical failed: %s\n", error.what());
        return 1;
    }
}
