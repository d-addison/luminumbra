// The UI on OpenGL and Vulkan: the renderer behind the menus and the HUD, one command
// after the other, down to what reaches the window.
#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.h"

#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/Dictionary.h>
#include <RmlUi/Core/SystemInterface.h>
#include <RmlUi/Core/Vertex.h>

#include <memory>

namespace {
using namespace VulkanTest;

class QuietSystem final : public Rml::SystemInterface {
public:
    bool LogMessage(Rml::Log::Type, const Rml::String&) override {
        return true;
    }
};

class RhiVulkanUi : public VulkanLockstep {
protected:
    static constexpr int size = 64;
    QuietSystem system;
    Rml::SystemInterface* previous_system = nullptr;

    void SetUp() override {
        VulkanLockstep::SetUp();
        if (HasFatalFailure() || IsSkipped())
            return;
        previous_system = Rml::GetSystemInterface();
        Rml::SetSystemInterface(&system);
        glfwSetWindowSize(glfwGetCurrentContext(), size, size);
        open_window(size, size);
        // Edges, blurs and blends may round to the next of 256 steps.
        image_tolerance = 1.5f / 255;
    }
    void TearDown() override {
        Rml::SetSystemInterface(previous_system);
        VulkanLockstep::TearDown();
    }

    struct Scene {
        RenderInterface_GL3 renderer;
        Rml::CompiledGeometryHandle square = {}, cut = {};
        Rml::TextureHandle checks = {};

        Scene() {
            const auto shape = [&](Rml::Vector2f end, Rml::Vector2f lean) {
                const std::array<Rml::Vertex, 4> corners{{
                    {{0, 0}, {255, 64, 0, 255}, {0, 0}},
                    {{end.x, lean.y}, {0, 255, 64, 255}, {1.5f, 0}},
                    {{end.x + lean.x, end.y}, {0, 32, 128, 128}, {1.5f, 1.5f}},
                    {{lean.x, end.y}, {200, 200, 200, 200}, {0, 1.5f}},
                }};
                const std::array indices{0, 1, 2, 0, 2, 3};
                return renderer.CompileGeometry({corners.data(), corners.size()},
                                                {indices.data(), indices.size()});
            };
            square = shape({24, 20}, {0, 0});
            cut = shape({30, 26}, {9, 5});
            std::array<Rml::byte, 4 * 4 * 4> pixels{};
            for (std::size_t i = 0; i < 16; ++i) {
                const Rml::byte alpha = (i + i / 4) % 2 ? 255 : 96;
                pixels[i * 4] = static_cast<Rml::byte>(alpha * (i % 4) / 4);
                pixels[i * 4 + 1] = static_cast<Rml::byte>(alpha * (i / 4) / 4);
                pixels[i * 4 + 2] = pixels[i * 4 + 3] = alpha;
            }
            checks = renderer.GenerateTexture({pixels.data(), pixels.size()}, {4, 4});
        }
        ~Scene() {
            renderer.ReleaseGeometry(square);
            renderer.ReleaseGeometry(cut);
            renderer.ReleaseTexture(checks);
        }
        void fill(Rml::Vector2f at, bool textured = false) {
            renderer.RenderGeometry(square, at, textured ? checks : Rml::TextureHandle{});
        }
    };

    // Draws one frame of the UI over a filled window.
    void frame(const std::function<void(Scene&)>& paint) {
        lockstep([&] {
            Scene scene;
            ASSERT_TRUE(static_cast<bool>(scene.renderer));
            ASSERT_TRUE(scene.square && scene.cut && scene.checks);
            scene.renderer.SetViewport(size, size);
            scene.renderer.Clear();
            scene.renderer.BeginFrame();
            paint(scene);
            scene.renderer.EndFrame();
        });
        EXPECT_GT(ui_draws(), 0u);
        EXPECT_GT(window_draws(), 0u) << "the frame never reached the window";
    }
};

TEST_F(RhiVulkanUi, ColorTextureAndTransform) {
    frame([](Scene& scene) {
        scene.fill({3, 5});
        scene.fill({20, 18}, true);
        const auto turn = Rml::Matrix4f::Translate(34, 6, 0) * Rml::Matrix4f::RotateZ(0.4f) *
                          Rml::Matrix4f::Scale(1.2f, 0.7f, 1);
        scene.renderer.SetTransform(&turn);
        scene.fill({0, 0}, true);
        scene.renderer.SetTransform(nullptr);
        scene.fill({50, 50}); // Partly outside the window.
    });
}

TEST_F(RhiVulkanUi, ScissorAndClipMasks) {
    frame([](Scene& scene) {
        auto& ui = scene.renderer;
        ui.EnableScissorRegion(true);
        ui.SetScissorRegion(Rml::Rectanglei::FromCorners({6, 9}, {21, 30}));
        scene.fill({2, 6});
        ui.EnableScissorRegion(false);

        ui.EnableClipMask(true);
        using enum Rml::ClipMaskOperation;
        ui.RenderToClipMask(Set, scene.cut, {24, 4});
        ui.RenderToClipMask(Intersect, scene.square, {30, 12});
        scene.fill({26, 6}, true);
        ui.RenderToClipMask(SetInverse, scene.cut, {4, 34});
        scene.fill({2, 36});
        ui.EnableClipMask(false);
        scene.fill({38, 40}, true);
    });
}

TEST_F(RhiVulkanUi, Gradients) {
    frame([](Scene& scene) {
        Rml::ColorStopList stops(3);
        stops[0].color = {255, 0, 0, 255};
        stops[0].position = Rml::NumericValue(0.f, Rml::Unit::NUMBER);
        stops[1].color = {0, 128, 0, 128};
        stops[1].position = Rml::NumericValue(0.4f, Rml::Unit::NUMBER);
        stops[2].color = {0, 0, 255, 255};
        stops[2].position = Rml::NumericValue(1.f, Rml::Unit::NUMBER);
        Rml::Dictionary shared;
        shared["color_stop_list"] = stops;
        shared["repeating"] = true;

        auto linear = shared, radial = shared, conic = shared;
        linear["p0"] = Rml::Vector2f(2, 3);
        linear["p1"] = Rml::Vector2f(15, 12);
        radial["center"] = Rml::Vector2f(10, 9);
        radial["radius"] = Rml::Vector2f(12, 7);
        conic["center"] = Rml::Vector2f(11, 10);
        conic["angle"] = 0.7f;
        float at = 2;
        for (const auto& [name, parameters] : {std::pair{"linear-gradient", &linear},
                                               std::pair{"radial-gradient", &radial},
                                               std::pair{"conic-gradient", &conic}}) {
            const auto shader = scene.renderer.CompileShader(name, *parameters);
            ASSERT_TRUE(shader) << name;
            scene.renderer.RenderShader(shader, scene.square, {at, at}, {});
            scene.renderer.ReleaseShader(shader);
            at += 19;
        }
    });
}

TEST_F(RhiVulkanUi, LayersAndFilters) {
    frame([](Scene& scene) {
        auto& ui = scene.renderer;
        scene.fill({30, 30});
        const auto with = [&](const char* name, Rml::Dictionary parameters, Rml::Vector2f at) {
            SCOPED_TRACE(name);
            const auto layer = ui.PushLayer();
            scene.fill(at, true);
            const auto filter = ui.CompileFilter(name, parameters);
            ASSERT_TRUE(filter);
            ui.CompositeLayers(layer, 0, Rml::BlendMode::Blend, {&filter, 1});
            ui.PopLayer();
            ui.ReleaseFilter(filter);
        };
        with("opacity", {{"value", Rml::Variant(0.4f)}}, {2, 2});
        with("blur", {{"sigma", Rml::Variant(2.5f)}}, {34, 4});
        with("blur", {{"sigma", Rml::Variant(9.f)}}, {20, 20}); // Goes through smaller images.
        with("drop-shadow",
             {{"sigma", Rml::Variant(1.5f)},
              {"color", Rml::Variant(Rml::Colourb(20, 40, 160, 200))},
              {"offset", Rml::Variant(Rml::Vector2f(4, 3))}},
             {4, 34});
        with("hue-rotate", {{"value", Rml::Variant(1.1f)}}, {36, 38});
    });
}

TEST_F(RhiVulkanUi, SavedLayersAndMasks) {
    frame([](Scene& scene) {
        auto& ui = scene.renderer;
        ui.PushLayer();
        scene.fill({4, 6}, true);
        ui.EnableScissorRegion(true);
        ui.SetScissorRegion(Rml::Rectanglei::FromCorners({2, 4}, {26, 24}));
        const auto saved = ui.SaveLayerAsTexture();
        ui.EnableScissorRegion(false);
        ui.PopLayer();
        ASSERT_TRUE(saved);
        ui.RenderGeometry(scene.square, {34, 34}, saved);
        ui.ReleaseTexture(saved);

        ui.PushLayer();
        ui.RenderGeometry(scene.cut, {8, 20}, {});
        const auto mask = ui.SaveLayerAsMaskImage();
        ui.PopLayer();
        ASSERT_TRUE(mask);
        const auto layer = ui.PushLayer();
        scene.fill({10, 22});
        ui.CompositeLayers(layer, 0, Rml::BlendMode::Replace, {&mask, 1});
        ui.PopLayer();
        ui.ReleaseFilter(mask);
    });
}

TEST_F(RhiVulkanUi, AResizedWindowGetsNewLayers) {
    lockstep([&] {
        Scene scene;
        ASSERT_TRUE(static_cast<bool>(scene.renderer));
        for (const int width : {size, 40, 52}) {
            SCOPED_TRACE(width);
            scene.renderer.SetViewport(width, 48, 6, 4);
            scene.renderer.BeginFrame();
            scene.fill({7, 9}, true);
            scene.renderer.EndFrame();
        }
    });
    EXPECT_GE(window_draws(), 3u);
}

} // namespace
