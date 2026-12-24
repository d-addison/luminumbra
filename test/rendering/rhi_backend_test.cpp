#include "rendering/rhi/RhiBackend.h"
#include "rendering/rhi/Startup.h"

#include <array>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Luminumbra::Rendering::Rhi::Backend;
using Luminumbra::Rendering::Rhi::BackendName;
using Luminumbra::Rendering::Rhi::ParseRhiBackend;

TEST(RhiBackendParse, DefaultsToGlOnNullEmptyOrGarbage) {
    EXPECT_EQ(ParseRhiBackend(nullptr), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend(""), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("   "), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("metal"), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("d3d11"), Backend::Gl);
}

TEST(RhiBackendParse, ParsesCanonicalValues) {
    EXPECT_EQ(ParseRhiBackend("gl"), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("vulkan"), Backend::Vulkan);
}

TEST(RhiBackendParse, IsCaseInsensitiveAndAcceptsAliases) {
    EXPECT_EQ(ParseRhiBackend("GL"), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("OpenGL"), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("VK"), Backend::Vulkan);
    EXPECT_EQ(ParseRhiBackend("Vulkan"), Backend::Vulkan);
    EXPECT_EQ(ParseRhiBackend("D3D12"), Backend::Gl);
}

TEST(RhiBackendParse, BackendNameRoundTrips) {
    for (Backend b : {Backend::Gl, Backend::Vulkan}) {
        EXPECT_EQ(ParseRhiBackend(BackendName(b)), b) << "round-trip failed for " << BackendName(b);
    }
    EXPECT_STREQ(BackendName(Backend::Gl), "gl");
    EXPECT_STREQ(BackendName(Backend::Vulkan), "vulkan");
}

using Luminumbra::Rendering::Rhi::BackendRefusal;
using Luminumbra::Rendering::Rhi::RequestedBackend;

TEST(RhiBackendRequest, TheEnvironmentDecidesOverTheSavedSetting) {
    EXPECT_EQ(RequestedBackend(nullptr, Backend::Gl).backend, Backend::Gl);
    EXPECT_EQ(RequestedBackend("", Backend::Vulkan).backend, Backend::Vulkan);
    EXPECT_EQ(RequestedBackend("vulkan", Backend::Gl).backend, Backend::Vulkan);
    EXPECT_EQ(RequestedBackend("OpenGL", Backend::Vulkan).backend, Backend::Gl);
    EXPECT_TRUE(RequestedBackend("OpenGL", Backend::Vulkan).warning.empty());
}

TEST(RhiBackendRequest, AnUnknownNameIsReportedAndStartsOpenGl) {
    const auto request = RequestedBackend("vulcan", Backend::Vulkan);
    EXPECT_EQ(request.backend, Backend::Gl);
    EXPECT_NE(request.warning.find("vulcan"), std::string::npos);
}

using Luminumbra::Rendering::Rhi::Startup;

// Simulate losing the current binding when submissions stop. Every release
// that touches device resources must reacquire it, even on a failed prefix.
struct StartupProbe {
    std::string_view alternate_fault;
    std::string_view gl_fault;
    std::string_view fault;
    std::vector<Backend> attempts;
    std::string trace;
    bool initialized = false;
    bool window = false;
    bool current = false;
    bool callbacks = false;
    bool submitting = false;
    bool views = false;
    bool pending = false;
    int contexts = 0;
    int reloads = 0;

    void idle() const {
        EXPECT_FALSE(initialized);
        EXPECT_FALSE(window);
        EXPECT_FALSE(current);
        EXPECT_FALSE(callbacks);
        EXPECT_FALSE(submitting);
        EXPECT_FALSE(views);
        EXPECT_FALSE(pending);
    }

    bool step(std::string_view name) {
        trace += name;
        trace += ' ';
        return name != fault;
    }

    void release(std::string_view name) {
        EXPECT_TRUE(window && current) << name;
        EXPECT_FALSE(submitting) << name;
        step(name);
    }

    Startup::Factory factory() {
        Startup::Factory f;
        f.select = [this](Backend adapter) {
            idle();
            attempts.push_back(adapter);
            fault = adapter == Backend::Gl ? gl_fault : alternate_fault;
            return step("select");
        };
        f.initialize = [this] {
            initialized = step("init");
            return initialized;
        };
        f.create_window = [this] {
            EXPECT_TRUE(initialized);
            window = step("window");
            if (window)
                ++contexts;
            current = window;
            return window;
        };
        f.load_graphics = [this] {
            EXPECT_TRUE(current);
            submitting = step("load");
            return submitting;
        };
        f.inspect_adapter = [this] {
            return step("inspect") ? 0 : 2;
        };
        f.create_imgui = [this] {
            return step("context");
        };
        f.start_platform = [this] {
            return step("platform");
        };
        f.start_imgui_renderer = [this] {
            return step("backend");
        };
        f.prepare_session = [this] {
            return step("session") ? 0 : 2;
        };
        f.start_ui = [this] {
            return step("ui");
        };
        f.start_renderer = [this] {
            EXPECT_TRUE(current && submitting);
            ++reloads;
            views = true;
            pending = true;
            return step("renderer") ? 0 : -1;
        };
        f.restore_input = [this] {
            EXPECT_FALSE(callbacks);
            callbacks = true;
            step("input");
        };
        f.start_loading = [this] {
            step("loading");
        };
        f.stop_submissions = [this] {
            EXPECT_TRUE(window);
            submitting = false;
            current = false;
            step("stop");
        };
        f.make_current = [this] {
            EXPECT_TRUE(window);
            current = true;
            step("current");
        };
        f.release_ui = [this] {
            release("-ui");
        };
        f.release_loading = [this] {
            release("-loading");
        };
        f.release_audio = [this] {
            release("-audio");
        };
        f.retire_views = [this] {
            release("-views");
            views = false;
        };
        f.release_menu = [this] {
            EXPECT_FALSE(views);
            release("-menu");
        };
        f.release_preview = [this] {
            EXPECT_FALSE(views);
            release("-preview");
        };
        f.discard_samples = [this] {
            release("discard");
            pending = false;
        };
        f.shutdown_renderer = [this] {
            EXPECT_FALSE(views || pending);
            release("-renderer");
        };
        f.release_tools = [this] {
            step("-tools");
        };
        f.detach_callbacks = [this] {
            release("detach");
            callbacks = false;
        };
        f.stop_imgui_renderer = [this] {
            release("-backend");
        };
        f.stop_platform = [this] {
            release("-platform");
        };
        f.destroy_imgui = [this] {
            release("-imgui");
        };
        f.release_session = [this] {
            release("-session");
        };
        f.destroy_window = [this] {
            EXPECT_FALSE(callbacks || pending || submitting);
            release("-window");
            current = false;
            window = false;
        };
        f.terminate = [this] {
            EXPECT_TRUE(initialized);
            EXPECT_FALSE(window);
            initialized = false;
            step("terminate");
        };
        return f;
    }
};

constexpr std::string_view full_start =
    "select init window load inspect context platform backend session ui renderer input loading ";
constexpr std::string_view full_stop =
    "stop current -ui -loading -audio -views -menu -preview discard -renderer -tools detach "
    "-backend -platform -imgui -session -window terminate ";

// The client wires these two functions the same way.
TEST(RhiMigration, ARefusedVulkanRequestSaysWhyAndStartsOpenGl) {
    StartupProbe probe;
    auto factory = probe.factory();
    const auto select = factory.select;
    factory.select = [&](Backend adapter) {
        return BackendRefusal(adapter).empty() && select(adapter);
    };
    factory.refusal = BackendRefusal;
    Startup startup(std::move(factory));
    const auto result = startup.start(RequestedBackend("vulkan", Backend::Gl).backend);
    EXPECT_EQ(result.requested, Backend::Vulkan);
    EXPECT_EQ(result.effective, Backend::Gl);
    ASSERT_EQ(result.failures.size(), 1u);
    EXPECT_EQ(result.failures.front().adapter, Backend::Vulkan);
    EXPECT_NE(result.failures.front().reason.find("no Vulkan renderer"), std::string::npos);
}

TEST(RhiMigration, FallbackAndTeardown) {
    struct Refusal {
        std::string_view stage;
        std::string_view reason;
        std::string_view cleanup;
        int code = -1;
    };
    constexpr auto failures = std::to_array<Refusal>({
        {"select", "Adapter unavailable", ""},
        {"init", "Window system initialization failed", ""},
        {"window", "Window or context creation failed", "-tools terminate "},
        {"load", "Graphics loader failed", "stop current -tools detach -window terminate "},
        {"inspect", "Adapter refused", "stop current -tools detach -window terminate ", 2},
        {"context",
         "ImGui context creation failed",
         "stop current -tools detach -window terminate "},
        {"platform",
         "ImGui platform initialization failed",
         "stop current -tools detach -imgui -window terminate "},
        {"backend",
         "ImGui renderer initialization failed",
         "stop current -tools detach -platform -imgui -window terminate "},
        {"session",
         "Session setup refused",
         "stop current -tools detach -backend -platform -imgui -window terminate ",
         2},
        {"ui",
         "UI initialization failed",
         "stop current -ui -audio -tools detach -backend -platform -imgui -session -window "
         "terminate "},
        {"renderer",
         "Render pipeline startup failed",
         "stop current -ui -audio -views -menu -preview discard -renderer -tools detach "
         "-backend -platform -imgui -session -window terminate "},
    });
    for (const auto& failure : failures) {
        SCOPED_TRACE(std::string(failure.stage));
        const auto pos = full_start.find(failure.stage);
        ASSERT_NE(pos, std::string::npos);
        const auto refused = std::string(full_start.substr(0, pos + failure.stage.size() + 1)) +
                             std::string(failure.cleanup);

        StartupProbe probe;
        probe.gl_fault = failure.stage;
        Startup startup(probe.factory());
        const auto stopped = startup.start(Backend::Gl);
        EXPECT_EQ(stopped.requested, Backend::Gl);
        EXPECT_FALSE(stopped.effective);
        EXPECT_FALSE(startup.accepts(stopped.generation));
        ASSERT_EQ(stopped.failures.size(), 1u);
        EXPECT_EQ(stopped.failures.front().adapter, Backend::Gl);
        EXPECT_EQ(stopped.failures.front().reason, failure.reason);
        EXPECT_EQ(stopped.failures.front().exit_code, failure.code);
        startup.teardown_client();
        startup.teardown_client();
        EXPECT_EQ(probe.trace, refused);
        probe.idle();

        probe.trace.clear();
        probe.gl_fault = {};
        probe.alternate_fault = failure.stage;
        const auto restored = startup.start(Backend::Vulkan);
        EXPECT_EQ(restored.requested, Backend::Vulkan);
        EXPECT_EQ(restored.effective, Backend::Gl);
        ASSERT_EQ(restored.failures.size(), 1u);
        EXPECT_EQ(restored.failures.front().adapter, Backend::Vulkan);
        EXPECT_EQ(restored.failures.front().reason, failure.reason);
        EXPECT_EQ(probe.attempts, (std::vector{Backend::Gl, Backend::Vulkan, Backend::Gl}));
        EXPECT_EQ(probe.trace, refused + std::string(full_start));
        EXPECT_TRUE(probe.callbacks && probe.submitting);
        EXPECT_TRUE(startup.accepts(restored.generation));
        startup.teardown_client();
        startup.teardown_client();
        EXPECT_FALSE(startup.accepts(restored.generation));
        EXPECT_EQ(probe.trace, refused + std::string(full_start) + std::string(full_stop));
        probe.idle();
    }
}

TEST(RhiMigration, FailedRecoveryRebuildsOnceAndRejectsOldSubmissions) {
    StartupProbe probe;
    Startup startup(probe.factory());
    const auto initial = startup.start(Backend::Vulkan);
    ASSERT_EQ(initial.effective, Backend::Vulkan);
    EXPECT_TRUE(initial.failures.empty());
    ASSERT_TRUE(startup.accepts(initial.generation));
    startup.stop_submissions();
    EXPECT_FALSE(startup.accepts(initial.generation));
    const auto restored = startup.failed_recovery("Device lost");
    EXPECT_EQ(restored.requested, Backend::Vulkan);
    EXPECT_EQ(restored.effective, Backend::Gl);
    ASSERT_EQ(restored.failures.size(), 1u);
    EXPECT_EQ(restored.failures.front().reason, "Device lost");
    EXPECT_EQ(probe.contexts, 2);
    EXPECT_EQ(probe.reloads, 2);
    EXPECT_EQ(probe.trace,
              std::string(full_start) + std::string(full_stop) + std::string(full_start));
    EXPECT_TRUE(probe.callbacks && probe.submitting);
    EXPECT_FALSE(startup.accepts(initial.generation));
    EXPECT_TRUE(startup.accepts(restored.generation));

    const auto stopped = startup.failed_recovery("Replacement lost");
    EXPECT_FALSE(stopped.effective);
    ASSERT_EQ(stopped.failures.size(), 2u);
    EXPECT_EQ(stopped.failures.back().reason, "Replacement lost");
    EXPECT_FALSE(startup.accepts(restored.generation));
    EXPECT_EQ(probe.attempts, (std::vector{Backend::Vulkan, Backend::Gl}));
    probe.idle();

    const auto reentered = startup.start(Backend::Gl);
    EXPECT_TRUE(reentered.failures.empty());
    EXPECT_TRUE(startup.accepts(reentered.generation));
    EXPECT_FALSE(startup.accepts(initial.generation));
    EXPECT_FALSE(startup.accepts(restored.generation));
    std::vector<std::string> milestones;
    startup.teardown_client([&](const std::string& name) { milestones.push_back(name); },
                            [&] { probe.release("finish"); });
    EXPECT_EQ(milestones,
              (std::vector<std::string>{"ui_shutdown",
                                        "loading_visualizer_shutdown",
                                        "audio_shutdown",
                                        "renderer_shutdown",
                                        "imgui_shutdown"}));
    EXPECT_TRUE(probe.trace.ends_with("-imgui finish -window terminate "));
    probe.idle();
}

TEST(RhiMigration, GlRecoveryCanReplaceTheContextOnce) {
    StartupProbe probe;
    Startup startup(probe.factory());
    const auto first = startup.start(Backend::Gl);
    ASSERT_TRUE(startup.accepts(first.generation));
    const auto recovery = startup.failed_recovery("Surface lost");
    ASSERT_EQ(recovery.effective, Backend::Gl);
    EXPECT_FALSE(startup.accepts(first.generation));
    EXPECT_TRUE(startup.accepts(recovery.generation));
    EXPECT_EQ(probe.contexts, 2);
    EXPECT_EQ(probe.reloads, 2);
    EXPECT_TRUE(probe.callbacks && probe.submitting);
    startup.teardown_client();
    probe.idle();
}

TEST(RhiMigration, SecondFailureKeepsBothReasons) {
    for (const bool recovery : {false, true}) {
        StartupProbe probe;
        if (!recovery)
            probe.alternate_fault = "select";
        probe.gl_fault = "backend";
        Startup startup(probe.factory());
        auto result = startup.start(Backend::Vulkan);
        if (recovery) {
            ASSERT_TRUE(result.effective);
            result = startup.failed_recovery("Recovery refused");
        }
        EXPECT_FALSE(result.effective);
        ASSERT_EQ(result.failures.size(), 2u);
        EXPECT_EQ(result.failures.front().adapter, Backend::Vulkan);
        EXPECT_EQ(result.failures.front().reason,
                  recovery ? "Recovery refused" : "Adapter unavailable");
        EXPECT_EQ(result.failures.back().adapter, Backend::Gl);
        EXPECT_EQ(result.failures.back().reason, "ImGui renderer initialization failed");
        EXPECT_EQ(probe.attempts, (std::vector{Backend::Vulkan, Backend::Gl}));
        probe.idle();
    }
}

TEST(RhiMigration, DisabledUiHasNoBackendLifetime) {
    StartupProbe probe;
    auto factory = probe.factory();
    factory.create_imgui = {};
    factory.start_ui = {};
    factory.start_loading = {};
    {
        Startup startup(std::move(factory));
        ASSERT_TRUE(startup.start(Backend::Gl).effective);
    }
    EXPECT_EQ(probe.trace,
              "select init window load inspect session renderer input stop current "
              "-audio -views -menu -preview discard -renderer -tools detach "
              "-session -window terminate ");
    probe.idle();
}

} // namespace
