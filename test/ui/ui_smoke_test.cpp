#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/PixelIo.h"
#include "gtest/gtest.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <SOIL2/SOIL2.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include "app/AuthoringTools.h"
#include "core/PresentationClock.h"
#include "core/SystemConfig.h"
#include "debug/widgets/DeveloperWidgetUi.h"
#include "rendering/rhi/ImGuiBackend.h"
#include <RmlUi/Core/FontEngineInterface.h>
#include <RmlUi/Core/FontMetrics.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <imgui.h>
#include <imgui_internal.h>
#include <ios>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "app/GameScreens.h"
#include "app/RuntimeStateRecorder.h"
#include "audio/MiniaudioManager.h"
#include "audio/NullAudioManager.h"
#include "core/FilesystemPath.h"
#include "luminumbra_common/core/FramePacing.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/KnobLayer.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/Camera.h"
#include "rendering/WorldLoadingVisualizer.h"
#include "ui/PhotographicArt.h"
#include "ui/Rml_UIManager.h"
#include "ui/UiLayout.h"
#include "ui/components/common/Button.h"
#include "ui/components/common/Input.h"
#include "ui/components/common/Panel.h"
#include "ui/components/game/WorldList.h"
#include "ui/core/UIComponent.h"
#include "ui/core/UIHotReload.h"
#include "ui/core/UIStateManager.h"
#include "world/WorldEntry.h"
#include "world/WorldPresentation.h"
#include "world/WorldgenOverride.h"

namespace fs = std::filesystem;

namespace {

class UserPresetPersistence : public testing::Test {
private:
    fs::path m_directory;

protected:
    const fs::path& Directory() const {
        return m_directory;
    }
    void SetUp() override {
        m_directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("user_preset_write_");
    }
    void TearDown() override {
        Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
            false);
        std::error_code error;
        fs::remove_all(m_directory, error);
    }
    static std::string Read(const fs::path& path) {
        const std::ifstream input(path, std::ios::binary);
        std::ostringstream bytes;
        bytes << input.rdbuf();
        return bytes.str();
    }
    static void Write(const fs::path& path, const std::string& bytes) {
        ASSERT_TRUE(Luminumbra::Persistence::WorldSaveService::write_file_durably(path, bytes));
    }
    void ExpectNoStaging() const {
        for (const auto& entry : fs::recursive_directory_iterator(m_directory))
            EXPECT_EQ(Luminumbra::Filesystem::GenericUtf8PathString(entry.path().filename())
                          .find(".tmp."),
                      std::string::npos);
    }
};

TEST_F(UserPresetPersistence, NativeWatcherPathsReachFilesystemAndEmitUtf8) {
    const auto directory = Directory() / fs::path(u8"ui-\u4e16\u754c");
    fs::create_directory(directory);
    const auto document = directory / fs::path(u8"page-\u03a9.rml");
    ASSERT_NO_FATAL_FAILURE(Write(document, "initial"));
    ASSERT_NO_FATAL_FAILURE(Write(directory / fs::path(u8"other.\u4e16\u754c"), "ignored"));
    Luminumbra::Client::UI::UIHotReload watcher;
    watcher.SetEnabled(true);
    std::vector<std::string> changed;
    watcher.SetReloadCallback([&](const std::string& path) { changed.push_back(path); });
    watcher.WatchDirectory(directory, "rml");
    const auto stamp = fs::last_write_time(document);
    fs::last_write_time(document, stamp + std::chrono::seconds(2));
    // One watcher interval, independent of timestamp resolution and renderer state.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    watcher.Update();
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed.front(), Luminumbra::Filesystem::GenericUtf8PathString(document));
    watcher.StopWatching(document);
    watcher.ClearAllWatches();
    changed.clear();
    watcher.WatchFile(directory / "absent");
    watcher.WatchDirectory(directory / "absent", "rml");
    watcher.Update();
    EXPECT_TRUE(changed.empty());
}

TEST_F(UserPresetPersistence, InterruptedRenamePreservesSourceAndDestinationThenRetries) {
    const auto source = Directory() / "user_source.json";
    const auto destination = Directory() / "user_destination.json";
    for (const bool same_name : {false, true}) {
        SCOPED_TRACE(same_name);
        ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Source","unknown":17})"));
        ASSERT_NO_FATAL_FAILURE(Write(destination, R"({"name":"Existing destination"})"));
        const auto source_bytes = Read(source);
        const auto destination_bytes = Read(destination);
        const auto target = same_name ? source : Directory() / "new_destination.json";
        Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
            true);
        const bool renamed = Luminumbra::Client::RenameUserPreset(source, target, "Renamed");
        Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
            false);
        EXPECT_FALSE(renamed);
        EXPECT_EQ(Read(source), source_bytes);
        EXPECT_EQ(Read(destination), destination_bytes);
        ExpectNoStaging();
        ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, target, "Renamed"));
        EXPECT_EQ(nlohmann::json::parse(Read(target)).at("name"), "Renamed");
        EXPECT_EQ(nlohmann::json::parse(Read(target)).at("unknown"), 17);
        EXPECT_EQ(fs::exists(source), same_name);
        ExpectNoStaging();
    }
}

TEST_F(UserPresetPersistence, OccupiedDestinationRefusesExactBytesAndThenRetries) {
    const auto source = Directory() / "user_source.json";
    const auto destination = Directory() / "user_destination.json";
    const std::string source_bytes = "{ \"name\": \"Source\", \"unknown\": 17 }\n";
    const std::string occupied_bytes = "{ \"name\": \"Occupied\" }\r\n";
    ASSERT_NO_FATAL_FAILURE(Write(source, source_bytes));
    ASSERT_NO_FATAL_FAILURE(Write(destination, occupied_bytes));
    for (int attempt = 0; attempt < 2; ++attempt) {
        EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
        EXPECT_EQ(Read(source), source_bytes);
        EXPECT_EQ(Read(destination), occupied_bytes);
        ExpectNoStaging();
    }
    ASSERT_TRUE(fs::remove(destination));
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    EXPECT_FALSE(fs::exists(source));
    EXPECT_EQ(nlohmann::json::parse(Read(destination)).at("unknown"), 17);
    ExpectNoStaging();
}

TEST_F(UserPresetPersistence, InvalidSourceAndPublicationFailurePreserveExistingFiles) {
    const auto source = Directory() / "user_source.json";
    const auto destination = Directory() / "user_destination.json";
    ASSERT_NO_FATAL_FAILURE(Write(destination, R"({"name":"Existing destination"})"));
    const auto before = Read(destination);
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    fs::create_directory(source);
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    EXPECT_EQ(Read(destination), before);
    fs::remove(source);
    for (const auto* bytes : {"", "{", "[]", "null", "{}trailing"}) {
        SCOPED_TRACE(bytes);
        ASSERT_NO_FATAL_FAILURE(Write(source, bytes));
        EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
        EXPECT_EQ(Read(source), bytes);
        EXPECT_EQ(Read(destination), before);
    }
    ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Source"})"));
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, destination, std::string(1, '\xff')));
    EXPECT_EQ(nlohmann::json::parse(Read(source)).at("name"), "Source");
    EXPECT_EQ(Read(destination), before);
    const auto blocked = Directory() / "blocked.json";
    fs::create_directory(blocked);
    ASSERT_NO_FATAL_FAILURE(Write(blocked / "keep", "occupied"));
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, blocked, "Renamed"));
    EXPECT_EQ(nlohmann::json::parse(Read(source)).at("name"), "Source");
    EXPECT_EQ(Read(blocked / "keep"), "occupied");
    ExpectNoStaging();
    fs::remove_all(blocked);
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, blocked, ""));
    EXPECT_EQ(nlohmann::json::parse(Read(blocked)).at("name"), "Custom");
    EXPECT_FALSE(fs::exists(source));
}

TEST_F(UserPresetPersistence, RenameAdmitsInputAndOutputBeforePublication) {
    using namespace Luminumbra::Persistence;
    const auto source = Directory() / "user_source.json";
    const auto destination = Directory() / "user_destination.json";
    const auto nested = [](std::size_t depth) {
        return R"({"extension":)" + std::string(depth - 1, '[') + "0" +
               std::string(depth - 1, ']') + "}";
    };
    ASSERT_NO_FATAL_FAILURE(Write(source, nested(SavedInputLimits::kJsonNestingDepth)));
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, destination, "Accepted"));
    EXPECT_FALSE(fs::exists(source));
    const auto before = Read(destination);
    auto oversized = std::string("{}");
    oversized.resize(SavedInputLimits::kPresetBytes + 1, ' ');
    for (const auto& bytes : {nested(SavedInputLimits::kJsonNestingDepth + 1), oversized}) {
        ASSERT_NO_FATAL_FAILURE(Write(source, bytes));
        EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, source, "Refused"));
        EXPECT_EQ(Read(source), bytes);
        EXPECT_EQ(Read(destination), before);
        ExpectNoStaging();
    }
    const auto overhead = nlohmann::json{{"name", ""}}.dump(2).size();
    ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Original"})"));
    std::string display_name(SavedInputLimits::kPresetBytes - overhead, 'x');
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, source, display_name));
    EXPECT_EQ(Read(source).size(), SavedInputLimits::kPresetBytes);
    const auto accepted = Read(source);
    display_name += 'x';
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, source, display_name));
    display_name.resize(SavedInputLimits::kPresetBytes + 1, 'x');
    EXPECT_FALSE(Luminumbra::Client::RenameUserPreset(source, source, display_name));
    EXPECT_EQ(Read(source), accepted);
    EXPECT_EQ(Read(destination), before);
    ExpectNoStaging();
}

TEST_F(UserPresetPersistence, AliasedDestinationKeepsThePublishedPreset) {
    const auto source = Directory() / "user_source.json";
    ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Source","unknown":17})"));
    const auto destination = Directory() / "." / source.filename();
    ASSERT_NE(source, destination);
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    EXPECT_EQ(nlohmann::json::parse(Read(source)).at("name"), "Renamed");
    EXPECT_EQ(nlohmann::json::parse(Read(destination)).at("unknown"), 17);
    const auto hard_link = Directory() / "user_hard_link.json";
    fs::create_hard_link(source, hard_link);
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, hard_link, "Separate entry"));
    EXPECT_FALSE(fs::exists(source));
    EXPECT_EQ(nlohmann::json::parse(Read(hard_link)).at("name"), "Separate entry");
#ifdef _WIN32
    ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Source"})"));
    const auto case_variant = Directory() / "USER_SOURCE.JSON";
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, case_variant, "Case variant"));
    EXPECT_EQ(nlohmann::json::parse(Read(case_variant)).at("name"), "Case variant");
#endif
    ExpectNoStaging();
}

#ifndef _WIN32
TEST_F(UserPresetPersistence, HardLinkSourceRemovalFailureRestoresAliasAndRetries) {
    const auto source = Directory() / "source.json";
    const auto destination = Directory() / "alias.json";
    const std::string original = R"({"name":"Original","unknown":17})";
    ASSERT_NO_FATAL_FAILURE(Write(source, original));
    fs::create_hard_link(source, destination);
    const int descriptor = ::open(source.c_str(), O_RDONLY);
    ASSERT_GE(descriptor, 0);
    const auto held_source = fs::path("/dev/fd") / std::to_string(descriptor);
    const bool renamed = Luminumbra::Client::RenameUserPreset(held_source, destination, "Renamed");
    EXPECT_EQ(::close(descriptor), 0);
    EXPECT_FALSE(renamed);
    EXPECT_EQ(Read(source), original);
    EXPECT_EQ(Read(destination), original);
    EXPECT_TRUE(fs::equivalent(source, destination));
    ExpectNoStaging();
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    EXPECT_FALSE(fs::exists(source));
    EXPECT_EQ(nlohmann::json::parse(Read(destination)).at("name"), "Renamed");
    ExpectNoStaging();
}
#endif

TEST_F(UserPresetPersistence, SourceRemovalFailureKeepsBothCompletePresets) {
    const auto source = Directory() / "original/user_source.json";
    const auto destination = Directory() / "user_destination.json";
    ASSERT_NO_FATAL_FAILURE(Write(source, R"({"name":"Source"})"));
#ifdef _WIN32
    // An open CRT read handle denies deletion on Windows.
    std::ifstream held_source(source, std::ios::binary);
    ASSERT_TRUE(held_source);
    const auto removal_source = source;
#else
    // Descriptor entries can be read but not unlinked, even by a privileged runner.
    const int descriptor = ::open(source.c_str(), O_RDONLY);
    ASSERT_GE(descriptor, 0);
    const auto removal_source = fs::path("/dev/fd") / std::to_string(descriptor);
#endif
    const bool renamed =
        Luminumbra::Client::RenameUserPreset(removal_source, destination, "Renamed");
#ifdef _WIN32
    held_source.close();
    EXPECT_FALSE(held_source.fail());
#else
    EXPECT_EQ(::close(descriptor), 0);
#endif
    EXPECT_FALSE(renamed);
    EXPECT_EQ(nlohmann::json::parse(Read(source)).at("name"), "Source");
    EXPECT_FALSE(fs::exists(destination));
    ExpectNoStaging();
    ASSERT_TRUE(Luminumbra::Client::RenameUserPreset(source, destination, "Renamed"));
    EXPECT_FALSE(fs::exists(source));
}

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

#ifndef LUMINUMBRA_TEST_ARTIFACT_DIR
#define LUMINUMBRA_TEST_ARTIFACT_DIR "."
#endif

class HiddenGlContext {
public:
    explicit HiddenGlContext(int width = 800, int height = 600) {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;

        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

        m_window = glfwCreateWindow(width, height, "ui_smoke_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed";
            return;
        }

        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }

        m_ready = true;
    }

    ~HiddenGlContext() {
        if (m_window) {
            glfwDestroyWindow(m_window);
        }
        if (m_glfw_initialized) {
            glfwTerminate();
        }
    }

    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }
    GLFWwindow* window() const {
        return m_window;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

fs::path SourceRoot() {
    return fs::weakly_canonical(fs::path(LUMINUMBRA_SOURCE_ROOT));
}

fs::path ArtifactRoot() {
    return fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "ui";
}

std::string ReadTextFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    std::stringstream stream;
    stream << file.rdbuf();
    return stream.str();
}

std::vector<std::string> ExtractLinkedStylesheets(const std::string& rml) {
    std::vector<std::string> links;
    const std::regex stylesheet_regex(R"(<link[^>]*href\s*=\s*\"([^\"]+)\"[^>]*/?>)",
                                      std::regex::icase);
    for (std::sregex_iterator it(rml.begin(), rml.end(), stylesheet_regex), end; it != end; ++it) {
        links.push_back((*it)[1].str());
    }
    return links;
}

void WriteUiArtifact(const fs::path& path,
                     int loaded_documents,
                     int required_elements_checked,
                     int linked_stylesheets_checked,
                     int navigation_edges_checked) {
    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.ui_smoke.v1\",\n";
    output << "  \"loaded_documents\": " << loaded_documents << ",\n";
    output << "  \"required_elements_checked\": " << required_elements_checked << ",\n";
    output << "  \"linked_stylesheets_checked\": " << linked_stylesheets_checked << ",\n";
    output << "  \"navigation_edges_checked\": " << navigation_edges_checked << ",\n";
    output << "  \"event_bindings_checked\": [\"new_world_btn\", \"load_world_btn\", \"quit_btn\", "
              "\"back_btn\", \"create_btn\"],\n";
    output << "  \"passed\": true\n";
    output << "}\n";
}

bool CaptureUiPng(const std::function<void()>& draw,
                  GLFWwindow* window,
                  const fs::path& output_path) {
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    if (width < 1 || height < 1)
        return false;

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, width, height);
    glClearColor(0.025f, 0.035f, 0.055f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    draw();
    glFinish();

    std::vector<unsigned char> pixels(static_cast<std::size_t>(width * height * 4));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    const std::size_t row_bytes = static_cast<std::size_t>(width * 4);
    std::vector<unsigned char> row(row_bytes);
    for (int y = 0; y < height / 2; ++y) {
        unsigned char* top = pixels.data() + static_cast<std::size_t>(y) * row_bytes;
        unsigned char* bottom =
            pixels.data() + static_cast<std::size_t>(height - 1 - y) * row_bytes;
        std::copy(top, top + row_bytes, row.data());
        std::copy(bottom, bottom + row_bytes, top);
        std::copy(row.data(), row.data() + row_bytes, bottom);
    }
    fs::create_directories(output_path.parent_path());
    return SOIL_save_image(
               output_path.string().c_str(), SOIL_SAVE_TYPE_PNG, width, height, 4, pixels.data()) !=
           0;
}

void WriteUiScreenshotArtifact(const fs::path& path,
                               const std::vector<std::pair<std::string, fs::path>>& captures) {
    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.ui_screenshots.v1\",\n";
    output << "  \"capture_window\": {\"width\": 800, \"height\": 600, \"visible\": false},\n";
    output << "  \"screenshot_count\": " << captures.size() << ",\n";
    output << "  \"screenshots\": [\n";
    for (std::size_t i = 0; i < captures.size(); ++i) {
        output << "    {\"view\": \"" << captures[i].first << "\", \"file\": \""
               << captures[i].second.filename().string() << "\", \"status\": \"captured\"}"
               << (i + 1 == captures.size() ? "\n" : ",\n");
    }
    output << "  ],\n";
    output << "  \"passed\": true\n";
    output << "}\n";
}

Rml::ElementDocument* FindDocumentByElementId(Rml::Context* context, const char* element_id) {
    if (!context) {
        return nullptr;
    }
    for (int i = 0; i < context->GetNumDocuments(); ++i) {
        Rml::ElementDocument* candidate = context->GetDocument(i);
        if (candidate && candidate->GetElementById(element_id)) {
            return candidate;
        }
    }
    return nullptr;
}

void AwaitWorldCatalog(Luminumbra::Client::Rml_UIManager& ui) {
    auto* document = FindDocumentByElementId(ui.GetContext(), "world_selection");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (document && document->HasAttribute("data-worlds-pending") &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ui.Update();
    }
    if (document) {
        EXPECT_FALSE(document->HasAttribute("data-worlds-pending"));
    }
}

Rml::ElementDocument* LoadDocumentAndFind(Luminumbra::Client::Rml_UIManager& ui,
                                          const char* path,
                                          const char* required_id) {
    ui.RequestLoadDocument(path);
    ui.Update();
    AwaitWorldCatalog(ui);
    return FindDocumentByElementId(ui.GetContext(), required_id);
}

void ClickAndUpdate(Luminumbra::Client::Rml_UIManager& ui, Rml::Element* element) {
    ASSERT_NE(element, nullptr);
    element->Click();
    ui.Update();
    AwaitWorldCatalog(ui);
}

void SetControlValue(Rml::ElementDocument* document, const char* id, const std::string& value) {
    ASSERT_NE(document, nullptr);
    Rml::Element* element = document->GetElementById(id);
    ASSERT_NE(element, nullptr) << id;
    auto* control = dynamic_cast<Rml::ElementFormControl*>(element);
    ASSERT_NE(control, nullptr) << id;
    control->SetValue(value);
    EXPECT_EQ(control->GetValue(), value);
}

Rml::Element* FirstWorldListItem(Rml::ElementDocument* document) {
    if (!document) {
        return nullptr;
    }
    Rml::ElementList items;
    document->GetElementsByClassName(items, "list-item");
    return items.empty() ? nullptr : items.front();
}

void WriteUiInteractionArtifact(const fs::path& path,
                                int navigation_clicks_checked,
                                int form_fields_checked,
                                const std::string& created_name,
                                const std::string& created_seed,
                                const std::string& created_type,
                                const std::string& loaded_world_id,
                                bool quit_requested) {
    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.ui_interactions.v1\",\n";
    output << "  \"navigation_clicks_checked\": " << navigation_clicks_checked << ",\n";
    output << "  \"form_fields_checked\": " << form_fields_checked << ",\n";
    output << "  \"create_world_callback\": {\n";
    output << "    \"called\": true,\n";
    output << "    \"name\": \"" << created_name << "\",\n";
    output << "    \"seed\": \"" << created_seed << "\",\n";
    output << "    \"type\": \"" << created_type << "\"\n";
    output << "  },\n";
    output << "  \"load_world_callback\": {\n";
    output << "    \"called\": true,\n";
    output << "    \"world_id\": \"" << loaded_world_id << "\"\n";
    output << "  },\n";
    output << "  \"quit_requested\": " << (quit_requested ? "true" : "false") << ",\n";
    output << "  \"passed\": true\n";
    output << "}\n";
}

} // namespace

class ScopedUiShutdown {
public:
    explicit ScopedUiShutdown(Luminumbra::Client::Rml_UIManager& ui)
        : m_ui(ui) {}
    ~ScopedUiShutdown() {
        m_ui.Shutdown();
    }
    ScopedUiShutdown(const ScopedUiShutdown&) = delete;
    ScopedUiShutdown& operator=(const ScopedUiShutdown&) = delete;

private:
    Luminumbra::Client::Rml_UIManager& m_ui;
};

TEST(UiSmokeTest, EngineOnlyMountedScreensDispatchAndRestoreOrigin) {
    using namespace Luminumbra::Client;
    const Luminumbra::TestSupport::ScopedTempFile temporary("ui-panel-", ".rml");
    const auto root = temporary.Path().parent_path();
    {
        std::ofstream panel(root / "panel.rml");
        panel << R"(<rml><head><title>Tools</title>
            <link type="text/rcss" href="panel.rcss"/></head>
            <body id="tools_body"><button id="open" data-screen="details">Open</button>
            <button id="apply_settings_btn" data-ui-action="inspect" data-value="sample">
            Inspect</button></body></rml>)";
        std::ofstream style(root / "panel.rcss");
        style << "#tools_body { color: #123456; }";
        std::ofstream details(root / "details.rml");
        details << R"(<rml><head><title>Details</title></head>
            <body id="details_body"><input type="text" id="query"/></body></rml>)";
        ASSERT_TRUE(panel && style && details);
    }
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RmlUiManager ui(SourceRoot().string());
    EXPECT_TRUE(ui.Screens().List().empty());
    EXPECT_EQ(ui.SettingsAccess().read("missing"), UI::Value(false));
    ASSERT_TRUE(ui.Documents().RegisterMount("tools", root));
    Debug::WidgetDef panel;
    panel.id = "home";
    panel.first_focus = "open";
    panel.elements = {"open", "apply_settings_btn"};
    ASSERT_TRUE(ui.Documents().RegisterScreen(std::move(panel), "tools", "panel.rml"));
    LumUiScreenDesc details{};
    details.struct_size = sizeof(details);
    details.id = {"details", 7};
    details.mount = {"tools", 5};
    details.document = {"details.rml", 11};
    details.first_focus = {"query", 5};
    const auto registrar = ui.Documents().Registrar();
    ASSERT_EQ(registrar.register_screen(registrar.host, &details), LUM_STATUS_OK);
    ui.Init(gl.window(), nullptr);
    const ScopedUiShutdown shutdown(ui);
    ASSERT_NE(ui.GetContext(), nullptr);
    ui.RequestLoadDocument("main_menu.rml");
    ui.Update();
    EXPECT_EQ(ui.document_generation(), 0u);
    auto* body = LoadDocumentAndFind(ui, "home", "tools_body");
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->GetComputedValues().color().green, 0x34);
    ASSERT_NE(ui.HostedElement("open"), nullptr);
    EXPECT_EQ(ui.GetContext()->GetFocusElement(), ui.HostedElement("open"));
    constexpr UI::ActionKey<UI::ButtonCallback> inspect{"inspect"};
    int calls = 0;
    ASSERT_TRUE(ui.Actions().Register(inspect, [&](const UI::ButtonEvent& event) {
        EXPECT_EQ(event.screen, "home");
        EXPECT_EQ(event.element, "apply_settings_btn");
        EXPECT_EQ(event.value, "sample");
        ++calls;
    }));
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, ui.HostedElement("apply_settings_btn")));
    EXPECT_EQ(calls, 1);
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, ui.HostedElement("open")));
    EXPECT_TRUE(ui.HasTextInputFocus());
    EXPECT_EQ(ui.HostedElement("open"), nullptr);
    RmlUiManager::KeyCallback(gl.window(), GLFW_KEY_ESCAPE, 0, GLFW_PRESS, 0);
    ui.Update();
    ASSERT_NE(ui.HostedElement("open"), nullptr);
    EXPECT_EQ(ui.GetContext()->GetFocusElement(), ui.HostedElement("open"));
    EXPECT_FALSE(ui.HasTextInputFocus());
    ASSERT_TRUE(ui.Actions().Remove(inspect));
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, ui.HostedElement("apply_settings_btn")));
    EXPECT_EQ(calls, 1);
    ASSERT_TRUE(ui.Actions().Register(inspect, [&](const UI::ButtonEvent&) { ++calls; }));
    ui.ReloadActiveDocument();
    ui.Update();
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, ui.HostedElement("apply_settings_btn")));
    EXPECT_EQ(calls, 2);
    ui.Shutdown();
    EXPECT_TRUE(ui.Screens().List().empty());
    EXPECT_FALSE(ui.Actions().Find(inspect));
    EXPECT_FALSE(ui.Back());
}

TEST(UiSmokeTest, CapturesMaintainedMenuScreenshots) {
    // Compare the same transition tick independently of shader startup and host speed.
    struct RestoreClock {
        ~RestoreClock() {
            Luminumbra::Client::presentation_clock().use_wall_clock();
        }
    } restore_clock;
    Luminumbra::Client::presentation_clock().set_capture_tick(0, 60);
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path source_root = SourceRoot();
    const fs::path capture_root = ArtifactRoot() / "screenshots";
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    const ScopedUiShutdown shutdown(ui);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct CaptureSpec {
        const char* view;
        const char* document;
        const char* required_id;
    };
    const std::vector<CaptureSpec> specs = {
        {"main_menu", "main_menu.rml", "main_menu"},
        {"world_creation", "world_creation.rml", "world_creation"},
        {"world_selection", "world_selection.rml", "world_selection"},
        {"play_together", "play_together.rml", "play_together"},
        {"container", "container.rml", "container"},
        {"settings_display", "settings.rml", "page_display"},
        {"settings_graphics", "settings.rml", "page_graphics"},
        {"settings_controls", "settings.rml", "page_controls"},
        {"settings_audio", "settings.rml", "page_audio"},
        {"settings_accessibility", "settings.rml", "page_accessibility"},
        {"pause", "pause.rml", "pause"},
    };
    std::vector<std::pair<std::string, fs::path>> captures;
    for (const CaptureSpec& spec : specs) {
        auto* document = LoadDocumentAndFind(ui, spec.document, spec.required_id);
        ASSERT_NE(document, nullptr) << spec.document;
        const std::string view = spec.view;
        if (view.starts_with("settings_")) {
            auto* tab = document->GetElementById("tab_" + view.substr(9));
            ASSERT_NE(tab, nullptr);
            tab->Click();
        }
        ui.Update();
        const fs::path output = capture_root / (std::string(spec.view) + ".png");
        ASSERT_TRUE(CaptureUiPng([&] { ui.Render(); }, context.window(), output))
            << output.string();
        ASSERT_GT(fs::file_size(output), 128u);
        int width = 0, height = 0;
        glfwGetFramebufferSize(context.window(), &width, &height);
        const auto layout = Luminumbra::Client::UI::CollectUiLayout(
            ui.GetContext(), nullptr, spec.view, width, height);
        const auto required =
            std::find_if(layout.rml_elements.begin(),
                         layout.rml_elements.end(),
                         [&](const auto& element) { return element.id == spec.required_id; });
        ASSERT_NE(required, layout.rml_elements.end()) << spec.view;
        EXPECT_GT(required->rect.w, 0);
        EXPECT_GT(required->rect.h, 0);
        EXPECT_GE(required->rect.x, 0);
        EXPECT_GE(required->rect.y, 0);
        EXPECT_LE(required->rect.x + required->rect.w, width);
        if (auto* body = document->GetElementById("settings_body")) {
            // Settings pages may be taller than their panel. The panel must stay on
            // screen and scroll far enough to show the end of the page.
            const float top = body->GetAbsoluteOffset(Rml::BoxArea::Border).y;
            EXPECT_GE(top, 0) << spec.view;
            EXPECT_LE(top + body->GetOffsetHeight(), height) << spec.view;
            auto* page = document->GetElementById(spec.required_id);
            ASSERT_NE(page, nullptr);
            const float before = body->GetScrollTop();
            body->SetScrollTop(body->GetScrollHeight());
            EXPECT_LE(page->GetAbsoluteOffset(Rml::BoxArea::Border).y + page->GetOffsetHeight(),
                      top + body->GetOffsetHeight() + 1)
                << spec.view;
            body->SetScrollTop(before);
        } else {
            EXPECT_LE(required->rect.y + required->rect.h, height) << spec.view;
        }
        if (std::string(spec.view) == "world_creation") {
            const auto input =
                std::find_if(layout.rml_elements.begin(),
                             layout.rml_elements.end(),
                             [](const auto& element) { return element.id == "world_name"; });
            ASSERT_NE(input, layout.rml_elements.end());
            EXPECT_EQ(input->text, "New World");
        }
        const auto bytes = Luminumbra::Client::UI::SerializeUiLayout(layout);
        ui.Render();
        EXPECT_EQ(bytes,
                  Luminumbra::Client::UI::SerializeUiLayout(Luminumbra::Client::UI::CollectUiLayout(
                      ui.GetContext(), nullptr, spec.view, width, height)));
        auto sidecar = output;
        sidecar.replace_extension(".layout.json");
        ASSERT_TRUE(Luminumbra::Rendering::WriteCaptureText(sidecar, bytes));
        EXPECT_EQ(ReadTextFile(sidecar), bytes);
        captures.emplace_back(spec.view, output);
    }
    WriteUiScreenshotArtifact(ArtifactRoot() / "ui_screenshots.json", captures);
}

class ScopedLayoutImGuiContext {
public:
    explicit ScopedLayoutImGuiContext(bool backend = false)
        : m_previous(ImGui::GetCurrentContext())
        , m_context(ImGui::CreateContext()) {
        ImGui::SetCurrentContext(m_context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(800, 600);
        io.DisplayFramebufferScale = ImVec2(2, 1.5f);
        io.DeltaTime = 1.0f / 60.0f;
        if (backend)
            return;
        unsigned char* pixels = nullptr;
        int width = 0, height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    }
    ~ScopedLayoutImGuiContext() {
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_previous);
    }
    ScopedLayoutImGuiContext(const ScopedLayoutImGuiContext&) = delete;
    ScopedLayoutImGuiContext& operator=(const ScopedLayoutImGuiContext&) = delete;

private:
    ImGuiContext* m_previous;
    ImGuiContext* m_context;
};

TEST(UiLayoutCollection, NullContextsAndInvalidFramebufferNeedNoGl) {
    using namespace Luminumbra::Client::UI;
    const auto empty = CollectUiLayout(nullptr, nullptr, "empty", 800, 600);
    EXPECT_EQ(empty.screen, "empty");
    EXPECT_EQ(empty.width, 800);
    EXPECT_EQ(empty.height, 600);
    EXPECT_TRUE(empty.rml_elements.empty());
    EXPECT_TRUE(empty.imgui_windows.empty());
    for (const int dimension : {0, -1}) {
        EXPECT_THROW(CollectUiLayout(nullptr, nullptr, "empty", dimension, 600),
                     std::invalid_argument);
        EXPECT_THROW(CollectUiLayout(nullptr, nullptr, "empty", 800, dimension),
                     std::invalid_argument);
    }
    EXPECT_THROW(
        CollectUiLayout(nullptr, nullptr, std::string(kUiLayoutMaxStringBytes + 1, 'x'), 800, 600),
        std::length_error);
}

void CaptureDeveloper(HiddenGlContext& gl,
                      const fs::path& root,
                      const Luminumbra::Client::UI::Theme& theme,
                      const std::function<void()>& backdrop,
                      float scale = 1.0f,
                      bool loading = false) {
    using namespace Luminumbra::Client;
    int width = 0, height = 0;
    glfwGetFramebufferSize(gl.window(), &width, &height);
    ScopedLayoutImGuiContext context(true);
    auto& io = ImGui::GetIO();
    io.DisplaySize = {static_cast<float>(width), static_cast<float>(height)};
    io.DisplayFramebufferScale = {1, 1};
    ASSERT_TRUE(Luminumbra::Rendering::Rhi::ImGuiBackend::initialize());
    Debug::ApplyDeveloperTheme(theme, SourceRoot().string() + "/");
    ImGui::GetStyle().FontScaleMain = scale;
    const std::string view = loading ? "loading" : "developer";
    App::AuthoringTools host(SourceRoot(), luminumbra::core::SystemConfig::Defaults());
    App::DeveloperWidgetServices services;
    services["system.config"] = host.Systems();
    services["render.environment"] = host.Environment({});
    Debug::DeveloperConsole console;
    const auto dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("ui_developer_");
    auto profile = luminumbra::core::SystemConfig::Defaults();
    Debug::DeveloperHost adapter;
    adapter.save = [&] {
        for (auto id : {"system.config", "render.environment"}) {
            if (const auto layout = console.Widgets().Layout(id))
                profile.user().developer.layouts[id] = *layout;
        }
        return profile.SaveUserOverlay(dir / "profile.json");
    };
    console.Initialize(std::move(adapter), App::RegisterDeveloperWidgets(services));
    console.SetOpen(true);
    console.SetLayout({14, 14, io.DisplaySize.x * 0.59f, io.DisplaySize.y - 28, true});
    for (auto id : {"system.config", "render.environment"}) {
        EXPECT_TRUE(console.Widgets().SetVisible(id, true));
        EXPECT_TRUE(console.Widgets().SetLayout(id, {0, 0, 320, 400, true, "right"}));
    }
    Debug::DeveloperFrameAdapter frame;
    frame.draw = [&](const auto& def, const auto& contents) {
        Debug::DrawDeveloperWidget(console.Widgets(), frame, def, contents);
    };
    float frameHeight = 0;
    for (int i = 0; i < 3; ++i) {
        Luminumbra::Rendering::Rhi::ImGuiBackend::new_frame();
        ImGui::NewFrame();
        frameHeight = ImGui::GetFrameHeight();
        if (loading)
            DrawLoadingOverlay("Preparing terrain", 0.625f, 5, 8, "Stages complete");
        else
            console.Draw(frame);
        ImGui::Render();
    }
    const auto layout =
        UI::CollectUiLayout(nullptr, ImGui::GetCurrentContext(), view, width, height);
    std::vector<double> offsets;
    for (const auto& window : layout.imgui_windows) {
        if (window.title.find("###system.config") != std::string::npos ||
            window.title.find("###render.environment") != std::string::npos) {
            EXPECT_NEAR(window.rect.h, io.DisplaySize.y * 0.5f, 1);
            EXPECT_NEAR(window.rect.x, io.DisplaySize.x * 0.62f, 1);
            offsets.push_back(window.rect.y);
        }
    }
    EXPECT_EQ(offsets.size(), loading ? 0u : 2u);
    if (offsets.size() == 2) {
        EXPECT_NEAR(std::abs(offsets[0] - offsets[1]), io.DisplaySize.y * 0.5f, 1);
    }
    const auto output = root / (view + ".png");
    EXPECT_TRUE(CaptureUiPng(
        [&] {
            backdrop();
            Luminumbra::Rendering::Rhi::ImGuiBackend::render(ImGui::GetDrawData());
        },
        gl.window(),
        output));
    auto sidecar = output;
    sidecar.replace_extension(".layout.json");
    auto data = nlohmann::json::parse(UI::SerializeUiLayout(layout));
    const auto& style = ImGui::GetStyle();
    ImGuiStyle stock;
    ImGui::StyleColorsDark(&stock);
    data["text_scale"] = scale;
    data["imgui_frame_height"] = frameHeight;
    const auto role = [&](ImGuiCol slot) {
        const auto c = style.Colors[slot];
        return std::array<float, 4>{c.x * 255, c.y * 255, c.z * 255, c.w * 255};
    };
    data["imgui_text"] = role(ImGuiCol_Text);
    data["imgui_muted"] = role(ImGuiCol_TextDisabled);
    data["imgui_panel"] = role(ImGuiCol_WindowBg);
    data["imgui_hover"] = role(ImGuiCol_ButtonHovered);
    data["imgui_active"] = role(ImGuiCol_ButtonActive);
    ASSERT_NE(io.FontDefault, nullptr);
    data["imgui_font_size"] = io.FontDefault->LegacySize * scale;
    bool themed = std::string(io.FontDefault->GetDebugName()).find("Lora") != std::string::npos;
    for (int i = 0; i < ImGuiCol_COUNT; ++i)
        themed = themed && ImGui::ColorConvertFloat4ToU32(style.Colors[i]) !=
                               ImGui::ColorConvertFloat4ToU32(stock.Colors[i]);
    EXPECT_TRUE(themed);
    if (themed)
        data["imgui_skin"] = theme.id;
    EXPECT_TRUE(Luminumbra::Rendering::WriteCaptureText(sidecar, data.dump()));
    console.Shutdown();
    Luminumbra::Rendering::Rhi::ImGuiBackend::shutdown();
    std::error_code error;
    fs::remove_all(dir, error);
}

TEST(UiSmokeTest, CapturesDeveloperContainerWithTiledModules) {
    HiddenGlContext gl(1280, 800);
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    CaptureDeveloper(gl, ArtifactRoot() / "screenshots", {}, [] {});
}

// Keep review metrics local to these sidecars. The public layout schema and
// production capture limits remain unchanged. Mirror the collector's DOM order.
void MeasureMockup(Rml::Element& element,
                   nlohmann::json& nodes,
                   std::size_t& index,
                   const Luminumbra::Client::UI::Theme& theme,
                   bool scrolling = false) {
    if (!element.IsVisible())
        return;
    auto& node = nodes.at(index++);
    ASSERT_EQ(node.at("tag"), element.GetTagName());
    const auto& style = element.GetComputedValues();
    const auto& tag = element.GetTagName();
    node["scroll_y"] = scrolling;
    const auto rgba = [](Rml::Colourb c) {
        return std::array<unsigned, 4>{c.red, c.green, c.blue, c.alpha};
    };
    node["bg"] = rgba(style.background_color());
    node["fg"] = rgba(style.color());
    node["classes"] = element.GetClassNames();
    if (tag == "#text" && element.GetFontFaceHandle()) {
        const auto& metrics =
            Rml::GetFontEngineInterface()->GetFontMetrics(element.GetFontFaceHandle());
        const auto text = node.at("text").get<std::string>();
        node["advance"] = Rml::ElementUtilities::GetStringWidth(&element, text);
        // Reflow with RmlUi's own line breaker. A paragraph's unwrapped
        // advance can extend past the viewport even when every line fits.
        auto* parent = element.GetParentNode();
        auto* run = dynamic_cast<Rml::ElementText*>(&element);
        if (run && parent && parent->GetBox().GetSize(Rml::BoxArea::Content).x > 0) {
            const float width = parent->GetBox().GetSize(Rml::BoxArea::Content).x;
            for (int offset = 0; offset < static_cast<int>(text.size());) {
                Rml::String line;
                int count = 0;
                float advance = 0;
                const bool last =
                    run->GenerateLine(line, count, advance, offset, width, 0, true, true, false);
                node["lines"].push_back(advance);
                if (last || count <= 0)
                    break;
                offset += count;
            }
        }
        node["line_height"] = element.GetLineHeight();
        node["ascent"] = metrics.ascent;
        node["descent"] = metrics.descent;
    }
    if (style.tab_index() == Rml::Style::TabIndex::Auto || tag == "button" || tag == "select" ||
        tag == "input" || tag == "a" || tag == "textarea") {
        node["interactive"] = true;
        node["disabled"] = element.HasAttribute("disabled");
        node["content_width"] = element.GetClientWidth();
        node["scroll_width"] = element.GetScrollWidth();
        const auto themed = [&](Rml::Colourb color) {
            char rgb[8]{};
            std::snprintf(rgb,
                          sizeof(rgb),
                          "#%02x%02x%02x",
                          static_cast<unsigned>(color.red),
                          static_cast<unsigned>(color.green),
                          static_cast<unsigned>(color.blue));
            return color.alpha && std::any_of(theme.colors.begin(),
                                              theme.colors.end(),
                                              [&](const auto& pair) { return pair.second == rgb; });
        };
        bool skin = themed(style.background_color()) ||
                    (style.border_bottom_width() > 0.f && themed(style.border_bottom_color()));
        const auto part = [&](const char* part_name) {
            const auto* parent = &element;
            if (std::string_view(part_name) == "sliderprogress") {
                // RmlUi places the filled segment inside the rail.
                for (int i = 0; i < element.GetNumChildren(true); ++i)
                    if (element.GetChild(i)->GetTagName() == "slidertrack")
                        parent = element.GetChild(i);
            }
            for (int i = 0; i < parent->GetNumChildren(true); ++i) {
                const auto* child = parent->GetChild(i);
                if (child->GetTagName() == part_name) {
                    const auto& values = child->GetComputedValues();
                    return themed(values.background_color()) ||
                           (values.border_bottom_width() > 0.f &&
                            themed(values.border_bottom_color()));
                }
            }
            return false;
        };
        if (element.GetAttribute<Rml::String>("type", "") == "range")
            skin = part("sliderbar") && part("slidertrack") && part("sliderprogress");
        if (tag == "select")
            skin = skin && part("selectarrow") && part("selectbox");
        if (skin && themed(style.color()))
            node["skin"] = theme.id;
    }
    scrolling = scrolling || ((style.overflow_y() == Rml::Style::Overflow::Auto ||
                               style.overflow_y() == Rml::Style::Overflow::Scroll) &&
                              element.GetScrollHeight() > element.GetClientHeight());
    for (int i = 0; i < element.GetNumChildren(true); ++i)
        MeasureMockup(*element.GetChild(i), nodes, index, theme, scrolling);
}

void CaptureTheme(const std::string& theme, int width, int height, float scale = 0) {
    using namespace Luminumbra::Client;
    HiddenGlContext gl(width, height);
    ASSERT_TRUE(gl.ready()) << gl.error();
    const bool matrix = scale > 0;
    const auto size = std::to_string(width) + "x" + std::to_string(height);
    const auto root = matrix ? ArtifactRoot() / "theme-c" / (scale > 1 ? "large" : "default") / size
                             : ArtifactRoot() / "mockups" / theme;
    if (!matrix)
        scale = 1;
    int w = 0, h = 0;
    auto* pixels = SOIL_load_image(
        (ArtifactRoot() / "preview.png").string().c_str(), &w, &h, nullptr, SOIL_LOAD_RGBA);
    ASSERT_NE(pixels, nullptr) << "Run WorldgenPreviewTest.DISABLED_MenuPlate first";
    GLuint texture = 0, fbo = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    SOIL_free_image_data(pixels);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_READ_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    const auto backdrop = [&] {
        const int crop = std::max(0, (w - h * width / height) / 2);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glBlitFramebuffer(
            crop, h, w - crop, 0, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    };
    Rml_UIManager ui(SourceRoot().string() + "/");
    SettingsBridge bridge;
    bridge.GetTextScale = [scale] {
        return scale;
    };
    bridge.GetThemeId = [theme] {
        return theme;
    };
    bridge.GetGraphics = [] {
        return BuildGraphicsSettingsDisplay({}, {}, "");
    };
    ui.SetSettingsBridge(std::move(bridge));
    ui.SetSavedWorldList([] {
        Luminumbra::Persistence::SavedWorldCatalog catalog;
        for (const auto& [name, type, seed] :
             {std::tuple{"After the rain", "Temperate forest", "4242"},
              std::tuple{"The outer isles", "Archipelago", "0891"},
              std::tuple{"A winter crossing", "Mountains", "1197"}}) {
            Luminumbra::Persistence::SavedWorld world;
            world.metadata.worldId = seed;
            world.metadata.name = name;
            world.metadata.worldType = type;
            world.metadata.seed = seed;
            world.metadata.creationTime = 1763200800;
            world.payloads_verified = true;
            catalog.worlds.push_back(world);
        }
        return catalog;
    });
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(gl.window(), nullptr);
    const ScopedUiShutdown shutdown(ui);
    ASSERT_NE(ui.GetContext(), nullptr);
    ASSERT_EQ(ui.CurrentTheme().id, theme);
    const bool full = width == 1280;
    std::uint64_t tick = 0;
    std::vector<std::string> views{"main_menu",
                                   "world_selection",
                                   "world_creation",
                                   "settings_graphics",
                                   "settings_accessibility",
                                   "settings_display",
                                   "settings_audio",
                                   "settings_controls",
                                   "pause",
                                   "hud"};
    if (matrix)
        views.insert(views.end(), {"preview", "progress", "overwrite", "delete", "toast", "error"});
    for (const auto& view : views) {
        SCOPED_TRACE(view);
        auto page = view.starts_with("settings_") ? "settings" : view;
        if (view == "preview" || view == "progress" || view == "overwrite" || view == "delete")
            page = "world_creation";
        if (view == "toast")
            page = "settings";
        if (view == "error")
            page = "main_menu";
        presentation_clock().set_capture_tick(tick, 60);
        auto* doc = LoadDocumentAndFind(ui, (page + ".rml").c_str(), page.c_str());
        ASSERT_NE(doc, nullptr);
        if (view == "hud" && matrix)
            doc->GetElementById("farming_panel")->SetClass("hidden", false);
        if (view == "preview") {
            ClickAndUpdate(ui, doc->GetElementById("pw_rain"));
            ClickAndUpdate(ui, doc->GetElementById("customize_toggle"));
            doc->QuerySelector(".form-container")->SetScrollTop(440.0f);
        }
        if (view == "progress") {
            ClickAndUpdate(ui, doc->GetElementById("customize_toggle"));
            doc->QuerySelector(".form-container")->SetScrollTop(0);
            doc->GetElementById("creation_progress")->SetClass("hidden", false);
            doc->GetElementById("progress_bar")->SetProperty("width", "62%");
        }
        if (view == "overwrite" || view == "delete") {
            doc->GetElementById("creation_progress")->SetClass("hidden", true);
            doc->GetElementById("preset_overwrite_modal")->SetClass("hidden", view != "overwrite");
            doc->GetElementById("preset_delete_modal")->SetClass("hidden", view != "delete");
            doc->GetElementById("preset_" + view + "_name")->SetInnerRML("Northern valleys");
        }
        if (view == "toast")
            ui.ShowMessage("Settings saved.");
        if (view == "error")
            ui.ShowMessage("Could not save this world. Check available disk space and try again.");
        if (view.starts_with("settings_")) {
            auto* tab = doc->GetElementById("tab_" + view.substr(9));
            ASSERT_NE(tab, nullptr);
            tab->Focus();
            ClickAndUpdate(ui, tab);
        }
        if (page == "world_selection") {
            auto* item = FirstWorldListItem(doc);
            ASSERT_NE(item, nullptr);
            item->Focus();
            ClickAndUpdate(ui, item);
        }
        tick += 90;
        presentation_clock().set_capture_tick(tick, 60);
        ui.Update();
        ui.Update();
        const auto name = view + (matrix || full ? "" : "-" + size);
        if (matrix || full || view == "main_menu") {
            ASSERT_TRUE(CaptureUiPng(
                [&] {
                    backdrop();
                    ui.Render();
                },
                gl.window(),
                root / (name + ".png")));
        } else {
            // RmlUi places the selected option text during Render.
            ui.Render();
        }
        auto data = nlohmann::json::parse(UI::SerializeUiLayout(
            UI::CollectUiLayout(ui.GetContext(), nullptr, view, width, height)));
        data["text_scale"] = scale;
        auto& nodes = data.at("rml_elements");
        std::size_t index = 0;
        for (int i = 0; i < ui.GetContext()->GetNumDocuments(); ++i)
            MeasureMockup(*ui.GetContext()->GetDocument(i), nodes, index, ui.CurrentTheme());
        ASSERT_EQ(index, nodes.size());
        ASSERT_TRUE(
            Luminumbra::Rendering::WriteCaptureText(root / (name + ".layout.json"), data.dump()));
    }
    if (full || matrix)
        CaptureDeveloper(gl, root, ui.CurrentTheme(), backdrop, scale);
    if (matrix)
        CaptureDeveloper(gl, root, ui.CurrentTheme(), backdrop, scale, true);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &texture);
}

TEST(UiSmokeTest, ThemeSwitchPreservesDocumentAndChangesComputedPalette) {
    using namespace Luminumbra::Client;
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(gl.window(), nullptr);
    const ScopedUiShutdown shutdown(ui);
    auto* doc = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(doc, nullptr);
    auto* button = doc->GetElementById("new_world_btn");
    ASSERT_NE(button, nullptr);
    const auto version = ReadTextFile(SourceRoot() / "VERSION");
    EXPECT_EQ(doc->GetElementById("version_label")->GetInnerRML(),
              version.substr(0, version.find_first_of("\r\n")));
    EXPECT_EQ(ui.CurrentTheme().id, "C");
    std::set<int> colors;
    for (const std::string id : {"B", "C", "A"}) {
        ASSERT_TRUE(ui.SetThemeId(id));
        ui.Update();
        EXPECT_EQ(ui.GetContext()->GetDocument("main_menu"), doc);
        EXPECT_TRUE(ui.GetContext()->IsThemeActive(id));
        colors.insert(doc->GetComputedValues().color().green);
        auto* title = doc->QuerySelector("h1");
        ASSERT_NE(title, nullptr);
        EXPECT_LT(Rml::ElementUtilities::GetStringWidth(title, "luminumbra"), 730);
    }
    EXPECT_EQ(colors.size(), 3u);
    EXPECT_FALSE(ui.SetThemeId("unknown"));
    EXPECT_EQ(ui.CurrentTheme().id, "A");
    button->Click();
    ui.Update();
    EXPECT_TRUE(ui.GetContext()->GetDocument("world_creation")->IsClassSet("screen-enter"));
    ASSERT_TRUE(ui.Back());
    ui.Update();
    EXPECT_TRUE(ui.GetContext()->GetDocument("main_menu")->IsClassSet("screen-return"));
}

// The in-game display and its edit screen, with saved settings held by the test.
class HudScreens {
public:
    HudScreens(GLFWwindow* window, float text_scale)
        : ui(SourceRoot().string() + "/")
        , shutdown(ui) {
        Luminumbra::Client::SettingsBridge bridge;
        bridge.hud = &hud;
        bridge.GetTextScale = [text_scale] {
            return text_scale;
        };
        bridge.Save = [this] {
            ++saves;
            return true;
        };
        ui.SetSettingsBridge(std::move(bridge));
        EXPECT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
        Luminumbra::Client::UI::HudElement warning{"warning", "Warning", {0, 1, 0, 80}, {300, 40}};
        warning.essential = true;
        EXPECT_TRUE(ui.Documents().Hud().Register(warning));
        for (int i = 0; i < 8; ++i)
            EXPECT_TRUE(ui.Documents().Hud().Register(
                {"extra" + std::to_string(i), "Extra", {-1, 0, 28, 0}, {120, 40}}));
        ui.Init(window, nullptr);
    }
    void Key(int key) {
        Luminumbra::Client::Rml_UIManager::KeyCallback(nullptr, key, 0, GLFW_PRESS, 0);
        Luminumbra::Client::Rml_UIManager::KeyCallback(nullptr, key, 0, GLFW_RELEASE, 0);
        ui.Update();
    }
    std::string Focus() {
        const auto* element = ui.GetContext()->GetFocusElement();
        return element ? element->GetId() : "";
    }

    luminumbra::core::HudSettings hud;
    int saves = 0;
    Luminumbra::Client::Rml_UIManager ui;
    ScopedUiShutdown shutdown;
};

TEST(UiSmokeTest, EditDisplayWorksByKeyboardWithLargeTextOnASmallScreen) {
    HiddenGlContext gl(1280, 720);
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    HudScreens screens(gl.window(), 1.5f);
    auto& ui = screens.ui;
    auto& hud = screens.hud;
    ASSERT_NE(LoadDocumentAndFind(ui, "settings.rml", "settings"), nullptr);
    ClickAndUpdate(ui,
                   ui.GetContext()->GetDocument("settings")->GetElementById("edit_display_btn"));
    auto* doc = ui.GetContext()->GetDocument("hud_layout");
    ASSERT_NE(doc, nullptr);
    ui.Update();
    EXPECT_EQ(screens.Focus(), "hud_scale");

    // The panel starts on the left, over the first element, so it moves to the right.
    auto* panel = doc->GetElementById("hud_panel");
    ASSERT_NE(panel, nullptr);
    EXPECT_TRUE(panel->IsClassSet("right"));
    const float top = panel->GetAbsoluteOffset(Rml::BoxArea::Border).y;
    const float bottom = top + panel->GetOffsetHeight();
    EXPECT_GE(top, 0.0f);
    EXPECT_LE(bottom, 720.0f);
    EXPECT_LE(panel->GetAbsoluteOffset(Rml::BoxArea::Border).x + panel->GetOffsetWidth(), 1280.0f);

    // Every control is reachable with the arrows and scrolls into the panel.
    std::set<std::string> reached;
    for (int i = 0; i < 40 && reached.insert(screens.Focus()).second; ++i) {
        auto* focused = ui.GetContext()->GetFocusElement();
        ASSERT_NE(focused, nullptr);
        const float y = focused->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        EXPECT_GE(y, top - 1.0f) << screens.Focus();
        EXPECT_LE(y + focused->GetOffsetHeight(), bottom + 1.0f) << screens.Focus();
        screens.Key(GLFW_KEY_DOWN);
    }
    for (const auto& element : ui.Documents().Hud().List()) {
        EXPECT_TRUE(reached.contains("hud_row_" + element.id)) << element.id;
        EXPECT_NE(doc->GetElementById("hud_box_" + element.id), nullptr) << element.id;
    }
    for (const char* id : {"hud_size", "hud_opacity", "hud_visible", "hud_reset", "back_btn"})
        EXPECT_TRUE(reached.contains(id)) << id;

    // Enter selects, Enter again picks up, arrows move, Escape puts down.
    auto* row = doc->GetElementById("hud_row_version");
    ASSERT_NE(row, nullptr);
    row->Focus();
    screens.Key(GLFW_KEY_ENTER);
    EXPECT_TRUE(row->IsClassSet("selected"));
    EXPECT_FALSE(row->IsClassSet("grabbed"));
    EXPECT_FALSE(panel->IsClassSet("right")) << "the version was under the panel";
    EXPECT_TRUE(hud.elements.empty());
    auto* box = doc->GetElementById("hud_box_version");
    const float x = box->GetAbsoluteOffset(Rml::BoxArea::Border).x;
    screens.Key(GLFW_KEY_ENTER);
    EXPECT_TRUE(row->IsClassSet("grabbed"));
    screens.Key(GLFW_KEY_LEFT);
    EXPECT_NEAR(box->GetAbsoluteOffset(Rml::BoxArea::Border).x, x - 8.0f, 1.0f);
    ASSERT_TRUE(hud.elements.contains("version"));
    screens.Key(GLFW_KEY_ESCAPE);
    EXPECT_FALSE(row->IsClassSet("grabbed"));
    EXPECT_NE(ui.GetContext()->GetDocument("hud_layout"), nullptr);

    // Hidden elements stay in the list and can come back.
    const auto text = [&](const char* id) {
        return doc->GetElementById(id)->GetInnerRML();
    };
    ClickAndUpdate(ui, doc->GetElementById("hud_visible"));
    EXPECT_FALSE(hud.elements.at("version").visible);
    EXPECT_EQ(text("hud_state_version"), "Hidden");
    EXPECT_EQ(text("hud_visible"), "Show");
    ClickAndUpdate(ui, doc->GetElementById("hud_reset"));
    EXPECT_FALSE(hud.elements.contains("version"));
    EXPECT_EQ(text("hud_state_version"), "Shown");

    // A warning is never hidden and never nearly invisible.
    ClickAndUpdate(ui, doc->GetElementById("hud_row_warning"));
    EXPECT_TRUE(doc->GetElementById("hud_visible")->HasAttribute("disabled"));
    EXPECT_EQ(text("hud_state_warning"), "Always shown");
    ClickAndUpdate(ui, doc->GetElementById("hud_visible"));
    EXPECT_FALSE(hud.elements.contains("warning"));
    const auto low = doc->GetElementById("hud_opacity")->GetAttribute<float>("min", 0.0f);
    EXPECT_NEAR(low, Luminumbra::Client::UI::kMinEssentialOpacity, 0.001f);

    screens.Key(GLFW_KEY_ESCAPE);
    EXPECT_EQ(screens.saves, 1);
    EXPECT_NE(ui.GetContext()->GetDocument("settings"), nullptr);
}

TEST(UiSmokeTest, EditDisplayDragsSizesAndResetsWithTheMouse) {
    for (const auto& [width, height] :
         {std::pair{1920, 1080}, std::pair{3440, 1440}, std::pair{3840, 2160}}) {
        SCOPED_TRACE(width);
        HiddenGlContext gl(width, height);
        if (!gl.ready())
            GTEST_SKIP() << gl.error();
        HudScreens screens(gl.window(), 1.0f);
        auto& ui = screens.ui;
        auto& hud = screens.hud;
        auto* doc = LoadDocumentAndFind(ui, "hud_layout.rml", "hud_layout");
        ASSERT_NE(doc, nullptr);
        ui.Update();
        auto* context = ui.GetContext();
        auto* box = doc->GetElementById("hud_box_farming_panel");
        ASSERT_NE(box, nullptr);
        ClickAndUpdate(ui, doc->GetElementById("hud_row_farming_panel"));
        const auto from = box->GetAbsoluteOffset(Rml::BoxArea::Border);
        const int x = static_cast<int>(from.x + box->GetOffsetWidth() / 2);
        const int y = static_cast<int>(from.y + box->GetOffsetHeight() / 2);
        context->ProcessMouseMove(x, y, 0);
        context->ProcessMouseButtonDown(0, 0);
        context->ProcessMouseMove(x - 50, y + 50, 0);
        context->ProcessMouseMove(x - 200, y + 300, 0);
        context->ProcessMouseButtonUp(0, 0);
        ui.Update();
        EXPECT_NEAR(box->GetAbsoluteOffset(Rml::BoxArea::Border).x, from.x - 200, 1.5f);
        EXPECT_NEAR(box->GetAbsoluteOffset(Rml::BoxArea::Border).y, from.y + 300, 1.5f);
        context->ProcessMouseMove(x, y, 0);
        ui.Update();
        EXPECT_NEAR(box->GetAbsoluteOffset(Rml::BoxArea::Border).x, from.x - 200, 1.5f)
            << "released";

        const auto slide = [&](const char* id, const char* value) {
            auto* slider = dynamic_cast<Rml::ElementFormControl*>(doc->GetElementById(id));
            ASSERT_NE(slider, nullptr) << id;
            slider->SetValue(value);
            slider->DispatchEvent(Rml::EventId::Change, {});
            ui.Update();
        };
        const float before = box->GetOffsetWidth();
        slide("hud_size", "1.5");
        slide("hud_opacity", "0.5");
        EXPECT_NEAR(hud.elements.at("farming_panel").scale, 1.5f, 0.001f);
        EXPECT_NEAR(hud.elements.at("farming_panel").opacity, 0.5f, 0.001f);
        EXPECT_NEAR(box->GetOffsetWidth(), before * 1.5f, 2.0f);
        slide("hud_scale", "1.2");
        EXPECT_NEAR(hud.scale, 1.2f, 0.001f);
        EXPECT_TRUE(
            CaptureUiPng([&] { ui.Render(); },
                         gl.window(),
                         ArtifactRoot() / ("edit_display_" + std::to_string(width) + ".png")));
        ClickAndUpdate(ui, doc->GetElementById("hud_reset_all"));
        EXPECT_EQ(hud, luminumbra::core::HudSettings{});
        EXPECT_NEAR(box->GetAbsoluteOffset(Rml::BoxArea::Border).x, from.x, 1.5f);
    }
}

TEST(UiSmokeTest, InGameDisplayFollowsSavedLayoutWithoutChangingMenus) {
    HiddenGlContext gl(1280, 720);
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    HudScreens screens(gl.window(), 1.0f);
    auto& ui = screens.ui;
    auto& hud = screens.hud;
    auto* doc = LoadDocumentAndFind(ui, "hud.rml", "hud");
    ASSERT_NE(doc, nullptr);
    ui.Update();
    auto* version = doc->GetElementById("version");
    ASSERT_NE(version, nullptr);
    const auto right = [&] {
        return 1280.0f - version->GetAbsoluteOffset(Rml::BoxArea::Border).x -
               version->GetOffsetWidth();
    };
    const float density = ui.GetContext()->GetDensityIndependentPixelRatio();
    EXPECT_NEAR(right(), 28 * density, 1.5f);
    EXPECT_NEAR(version->GetAbsoluteOffset(Rml::BoxArea::Border).y, 24 * density, 1.5f);

    hud.scale = 1.5f; // Applies on the next frame, without a reload.
    ui.Update();
    ui.Update();
    EXPECT_FLOAT_EQ(ui.GetContext()->GetDensityIndependentPixelRatio(), density * 1.5f);
    EXPECT_NEAR(right(), 28 * density * 1.5f, 1.5f);
    hud.elements["version"].visible = false;
    ui.Update();
    EXPECT_FALSE(version->IsVisible());
    hud.elements["version"].visible = true;
    ui.Update();
    EXPECT_TRUE(version->IsVisible());

    ASSERT_NE(LoadDocumentAndFind(ui, "pause.rml", "pause"), nullptr);
    EXPECT_FLOAT_EQ(ui.GetContext()->GetDensityIndependentPixelRatio(), density);
}

TEST(UiSmokeTest, TheUnfinishedWorldNoticeStaysUntilItIsWithdrawn) {
    for (const auto& [width, height] : {std::pair{1920, 1080}, std::pair{3440, 1440}}) {
        HiddenGlContext gl(width, height);
        if (!gl.ready())
            GTEST_SKIP() << gl.error();
        HudScreens screens(gl.window(), 1.0f);
        auto& ui = screens.ui;
        auto* doc = LoadDocumentAndFind(ui, "hud.rml", "hud");
        ASSERT_NE(doc, nullptr);
        auto* note = doc->GetElementById("notification");
        auto* text = doc->GetElementById("notification_text");
        Luminumbra::Client::presentation_clock().set_capture_tick(0, 60);
        ui.SetStandingMessage(Luminumbra::Client::LateWorldNotice::kText);
        ui.Update();
        ui.Update();
        EXPECT_TRUE(note->IsVisible());
        EXPECT_EQ(text->GetInnerRML(), Luminumbra::Client::LateWorldNotice::kText);
        EXPECT_GE(note->GetAbsoluteOffset(Rml::BoxArea::Border).x, 0.0f);
        EXPECT_LE(note->GetAbsoluteOffset(Rml::BoxArea::Border).x + note->GetOffsetWidth(),
                  static_cast<float>(width));
        // The message covers neither the version box nor the farming panel below it.
        auto* farming = doc->GetElementById("farming_panel");
        ASSERT_NE(farming, nullptr);
        farming->SetClass("hidden", false);
        ui.Update();
        const auto note_at = note->GetAbsoluteOffset(Rml::BoxArea::Border);
        for (const auto* id : {"version", "farming_panel"}) {
            auto* other = doc->GetElementById(id);
            ASSERT_NE(other, nullptr) << id;
            ASSERT_TRUE(other->IsVisible()) << id;
            const auto other_at = other->GetAbsoluteOffset(Rml::BoxArea::Border);
            EXPECT_GT(other->GetOffsetWidth(), 0.0f) << id;
            EXPECT_TRUE(note_at.x + note->GetOffsetWidth() <= other_at.x ||
                        other_at.x + other->GetOffsetWidth() <= note_at.x ||
                        note_at.y + note->GetOffsetHeight() <= other_at.y ||
                        other_at.y + other->GetOffsetHeight() <= note_at.y)
                << id << " at width " << width;
        }
        farming->SetClass("hidden", true);
        ui.Update();
        ASSERT_TRUE(
            CaptureUiPng([&] { ui.Render(); },
                         gl.window(),
                         ArtifactRoot() / ("late_world_" + std::to_string(width) + ".png")));

        // Another message takes the element for its own lifetime, then the notice returns.
        ui.ShowMessage("Settings saved");
        ui.Update();
        EXPECT_EQ(text->GetInnerRML(), "Settings saved");
        Luminumbra::Client::presentation_clock().set_capture_tick(
            3600, 60); // well past any message lifetime
        ui.Update();
        EXPECT_TRUE(note->IsVisible());
        EXPECT_EQ(text->GetInnerRML(), Luminumbra::Client::LateWorldNotice::kText);

        ui.SetStandingMessage("");
        ui.Update();
        EXPECT_FALSE(note->IsVisible());
        Luminumbra::Client::presentation_clock().use_wall_clock();
    }
}

TEST(UiSmokeTest, AccessibilityThemeMotionCheckpointAndToastLifetime) {
    using namespace Luminumbra::Client;
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    auto config = luminumbra::core::SystemConfig::Defaults();
    auto& user = config.user();
    user.theme_id = "A";
    SettingsBridge bridge;
    bridge.GetThemeId = [&] {
        return user.theme_id;
    };
    bridge.SetThemeId = [&](const auto& id) {
        user.theme_id = id;
    };
    bridge.GetReducedMotion = [&] {
        return user.reduced_motion;
    };
    bridge.SetReducedMotion = [&](bool value) {
        user.reduced_motion = value;
    };
    bridge.Save = [] {
        return true;
    };
    ui.SetSettingsBridge(std::move(bridge));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(gl.window(), nullptr);
    const ScopedUiShutdown shutdown(ui);
    auto* menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(menu, nullptr);
    EXPECT_EQ(ui.CurrentTheme().id, "A");
    ClickAndUpdate(ui, menu->GetElementById("settings_btn"));
    auto* doc = ui.GetContext()->GetDocument("settings");
    ASSERT_NE(doc, nullptr);
    ClickAndUpdate(ui, doc->GetElementById("tab_accessibility"));
    const auto change = [&](const char* id, const char* value) {
        SetControlValue(doc, id, value);
        auto* element = doc->GetElementById(id);
        ASSERT_NE(element, nullptr);
        element->DispatchEvent(Rml::EventId::Change, {});
        ui.Update();
    };
    change("setting_theme_id", "B");
    EXPECT_EQ(ui.CurrentTheme().id, "B");
    EXPECT_EQ(user.theme_id, "B");
    change("setting_reduced_motion", "on");
    EXPECT_TRUE(user.reduced_motion);
    EXPECT_TRUE(doc->IsClassSet("reduced-motion"));
    EXPECT_FALSE(doc->QuerySelector(".motes")->IsVisible());
    ClickAndUpdate(ui, doc->GetElementById("apply_settings_btn"));
    ClickAndUpdate(ui, doc->GetElementById("settings_defaults"));
    EXPECT_EQ(user.theme_id, "C");
    EXPECT_FALSE(user.reduced_motion);
    ClickAndUpdate(ui, doc->GetElementById("settings_revert"));
    EXPECT_EQ(user.theme_id, "B");
    EXPECT_TRUE(user.reduced_motion);
    ASSERT_TRUE(ui.Back());
    ui.Update();
    menu = ui.GetContext()->GetDocument("main_menu");
    ASSERT_NE(menu, nullptr);
    EXPECT_FALSE(menu->IsClassSet("screen-return"));
    presentation_clock().set_capture_tick(0, 60);
    ui.ShowMessage("Settings saved");
    ui.Update();
    EXPECT_TRUE(menu->GetElementById("notification")->IsVisible());
    presentation_clock().set_capture_tick(480, 60);
    ui.Update();
    EXPECT_FALSE(menu->GetElementById("notification")->IsVisible());
    presentation_clock().use_wall_clock();
}

class ThemeCReview : public testing::TestWithParam<std::pair<int, int>> {};
TEST_P(ThemeCReview, DISABLED_Capture) {
    const auto [w, h] = GetParam();
    for (float scale : {1.0f, 1.5f}) {
        SCOPED_TRACE(scale);
        CaptureTheme("C", w, h, scale);
    }
    Luminumbra::Client::presentation_clock().use_wall_clock();
}
INSTANTIATE_TEST_SUITE_P(Ui,
                         ThemeCReview,
                         testing::Values(std::pair{800, 600},
                                         std::pair{1280, 720},
                                         std::pair{1920, 1080},
                                         std::pair{2560, 1440},
                                         std::pair{3440, 1440},
                                         std::pair{3840, 2160}));

TEST(UiSmokeTest, DISABLED_ThemeMockups) {
    for (const std::string theme : {"A", "B", "C"}) {
        SCOPED_TRACE(theme);
        CaptureTheme(theme, 1280, 720);
        CaptureTheme(theme, 800, 600);
        CaptureTheme(theme, 2560, 1440);
    }
    Luminumbra::Client::presentation_clock().use_wall_clock();
}

TEST(UiLayoutCollection, ImGuiWindowsUseDisplayOrderAndFramebufferScaleWithoutGl) {
    const ScopedLayoutImGuiContext context;
    ImGui::NewFrame();
    // Create the tooltip first: its layer must still paint after ordinary windows.
    ImGui::BeginTooltip();
    ImGui::TextUnformatted("layout tooltip");
    ImGui::EndTooltip();
    ImGui::SetNextWindowPos(ImVec2(10, 20), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(200, 100), ImGuiCond_Always);
    ImGui::Begin("layout_first", nullptr, ImGuiWindowFlags_NoSavedSettings);
    ImGui::BeginChild("layout_child", ImVec2(80, 40));
    ImGui::EndChild();
    ImGui::End();
    ImGui::SetNextWindowPos(ImVec2(40, 60), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(150, 90), ImGuiCond_Always);
    ImGui::SetNextWindowCollapsed(true, ImGuiCond_Always);
    ImGui::Begin("layout_second", nullptr, ImGuiWindowFlags_NoSavedSettings);
    ImGui::End();
    ImGui::Render();
    using namespace Luminumbra::Client::UI;
    const auto layout = CollectUiLayout(nullptr, ImGui::GetCurrentContext(), "imgui", 1600, 900);
    const auto find = [&](const std::string& title) {
        return std::find_if(layout.imgui_windows.begin(),
                            layout.imgui_windows.end(),
                            [&](const auto& window) { return window.title == title; });
    };
    const auto first = find("layout_first");
    const auto second = find("layout_second");
    const auto child = std::find_if(
        layout.imgui_windows.begin(), layout.imgui_windows.end(), [](const auto& window) {
            return window.title.find("layout_child") != std::string::npos;
        });
    const auto tooltip =
        std::find_if(layout.imgui_windows.begin(),
                     layout.imgui_windows.end(),
                     [](const auto& window) { return window.title.starts_with("##Tooltip"); });
    ASSERT_NE(first, layout.imgui_windows.end());
    ASSERT_NE(second, layout.imgui_windows.end());
    ASSERT_NE(child, layout.imgui_windows.end());
    ASSERT_NE(tooltip, layout.imgui_windows.end());
    EXPECT_LT(first, second);
    EXPECT_LT(first, child);
    EXPECT_LT(child, second);
    EXPECT_LT(second, tooltip);
    EXPECT_DOUBLE_EQ(first->rect.x, 20);
    EXPECT_DOUBLE_EQ(first->rect.y, 30);
    EXPECT_DOUBLE_EQ(first->rect.w, 400);
    EXPECT_DOUBLE_EQ(first->rect.h, 150);
    EXPECT_FALSE(first->collapsed);
    EXPECT_TRUE(first->visible);
    EXPECT_TRUE(second->collapsed);
    EXPECT_TRUE(second->visible);
    EXPECT_EQ(SerializeUiLayout(layout),
              SerializeUiLayout(
                  CollectUiLayout(nullptr, ImGui::GetCurrentContext(), "imgui", 1600, 900)));
    // Unsubmitted windows remain in the current context and must not be filtered out.
    ImGui::NewFrame();
    ImGui::Render();
    EXPECT_EQ(CollectUiLayout(nullptr, ImGui::GetCurrentContext(), "imgui", 1600, 900)
                  .imgui_windows.size(),
              layout.imgui_windows.size());
}

TEST(UiLayoutCollection, ImGuiNavigationAndHiddenWindowsUseCurrentContextStateWithoutGl) {
    const ScopedLayoutImGuiContext context;
    ImGui::NewFrame();
    for (const auto* title : {"layout_back", "layout_front"}) {
        ImGui::SetNextWindowSize(ImVec2(200, 100), ImGuiCond_Always);
        ImGui::Begin(title, nullptr, ImGuiWindowFlags_NoSavedSettings);
        ImGui::End();
    }
    ImGui::Render();
    auto* imgui = ImGui::GetCurrentContext();
    auto* back = ImGui::FindWindowByName("layout_back");
    auto* front = ImGui::FindWindowByName("layout_front");
    ASSERT_NE(back, nullptr);
    ASSERT_NE(front, nullptr);
    using namespace Luminumbra::Client::UI;
    const auto ordered_before =
        [](const UiLayout& layout, const std::string& left, const std::string& right) {
            const auto find = [&](const std::string& title) {
                return std::find_if(layout.imgui_windows.begin(),
                                    layout.imgui_windows.end(),
                                    [&](const auto& window) { return window.title == title; });
            };
            const auto first = find(left);
            const auto second = find(right);
            return first != layout.imgui_windows.end() && second != layout.imgui_windows.end() &&
                   first < second;
        };
    imgui->NavWindowingTarget = back;
    EXPECT_TRUE(ordered_before(
        CollectUiLayout(nullptr, imgui, "nav", 1600, 900), "layout_front", "layout_back"));
    imgui->NavWindowingListWindow = front;
    EXPECT_TRUE(ordered_before(
        CollectUiLayout(nullptr, imgui, "nav", 1600, 900), "layout_back", "layout_front"));
    imgui->NavWindowingListWindow = nullptr;
    back->Flags |= ImGuiWindowFlags_NoBringToFrontOnFocus;
    EXPECT_TRUE(ordered_before(
        CollectUiLayout(nullptr, imgui, "nav", 1600, 900), "layout_back", "layout_front"));
    front->Hidden = true;
    const auto hidden = CollectUiLayout(nullptr, imgui, "hidden", 1600, 900);
    const auto retained =
        std::find_if(hidden.imgui_windows.begin(),
                     hidden.imgui_windows.end(),
                     [](const auto& window) { return window.title == "layout_front"; });
    ASSERT_NE(retained, hidden.imgui_windows.end());
    EXPECT_FALSE(retained->visible);
    imgui->NavWindowingTarget = nullptr;
    front->Hidden = false;
}

void AppendHiddenLayoutText(Rml::ElementDocument& document) {
    auto* direct_text = document.GetElementById("direct_text");
    ASSERT_NE(direct_text, nullptr);
    for (const auto& [property, value] :
         {std::pair{"visibility", "hidden"}, std::pair{"display", "none"}}) {
        for (const bool non_dom : {false, true}) {
            auto omitted_text = document.CreateTextNode("omitted");
            ASSERT_NE(omitted_text, nullptr);
            omitted_text->SetId(std::string(property) + (non_dom ? "_generated" : "_dom"));
            ASSERT_TRUE(omitted_text->SetProperty(property, value));
            direct_text->AppendChild(std::move(omitted_text), !non_dom);
        }
    }
}

void ExpectLocalVisibilityOverrides(Rml::ElementDocument& document,
                                    Rml::ElementDocument& hidden_document) {
    // IsVisible() is local. RmlUi's stacking traversal still prunes at the ancestor.
    for (const auto* id : {"hidden_child", "visible_override", "nested_override"}) {
        auto* overridden = document.GetElementById(id);
        ASSERT_NE(overridden, nullptr);
        EXPECT_TRUE(overridden->IsVisible()) << id;
        EXPECT_FALSE(overridden->IsVisible(true)) << id;
    }
    auto* hidden_document_child = hidden_document.GetElementById("hidden_document_child");
    ASSERT_NE(hidden_document_child, nullptr);
    EXPECT_TRUE(hidden_document_child->IsVisible());
    EXPECT_FALSE(hidden_document_child->IsVisible(true));
}

void ExpectLayoutVisibilityRecords(const Luminumbra::Client::UI::UiLayout& layout) {
    const auto find = [&](const std::string& id) {
        return std::find_if(layout.rml_elements.begin(),
                            layout.rml_elements.end(),
                            [&](const auto& element) { return element.id == id; });
    };
    const auto recorded_direct_text = find("direct_text");
    ASSERT_NE(recorded_direct_text, layout.rml_elements.end());
    EXPECT_EQ(recorded_direct_text->text, "kept");
    const auto transparent = find("transparent");
    const auto opaque_override = find("opaque_override");
    const auto zero_size = find("zero_size");
    ASSERT_NE(transparent, layout.rml_elements.end());
    ASSERT_NE(opaque_override, layout.rml_elements.end());
    ASSERT_NE(zero_size, layout.rml_elements.end());
    EXPECT_EQ(opaque_override->parent,
              std::optional<std::size_t>(
                  static_cast<std::size_t>(transparent - layout.rml_elements.begin())));
    EXPECT_EQ(opaque_override->depth, transparent->depth + 1);
    EXPECT_DOUBLE_EQ(zero_size->rect.w, 0);
    EXPECT_DOUBLE_EQ(zero_size->rect.h, 0);
}

void ExpectOffscreenLayout(Luminumbra::Client::Rml_UIManager& ui,
                           Rml::ElementDocument& document,
                           int width,
                           int height) {
    using namespace Luminumbra::Client::UI;
    auto* offscreen_element = document.GetElementById("unclipped");
    ASSERT_NE(offscreen_element, nullptr);
    ASSERT_TRUE(offscreen_element->SetProperty("left", "-50px"));
    ASSERT_TRUE(offscreen_element->SetProperty("top", "-60px"));
    ui.GetContext()->Update();
    ui.Render();
    const auto offscreen = CollectUiLayout(ui.GetContext(), nullptr, "offscreen", width, height);
    const auto offscreen_record =
        std::find_if(offscreen.rml_elements.begin(),
                     offscreen.rml_elements.end(),
                     [](const auto& element) { return element.id == "unclipped"; });
    ASSERT_NE(offscreen_record, offscreen.rml_elements.end());
    EXPECT_DOUBLE_EQ(offscreen_record->rect.x, -50);
    EXPECT_DOUBLE_EQ(offscreen_record->rect.y, -60);
    EXPECT_DOUBLE_EQ(offscreen_record->rect.w, 30);
    EXPECT_DOUBLE_EQ(offscreen_record->rect.h, 40);
    EXPECT_NO_THROW(SerializeUiLayout(offscreen));
}

void ExpectLayoutVisitedBudget(Luminumbra::Client::Rml_UIManager& ui,
                               Rml::ElementDocument& document,
                               int width,
                               int height) {
    using namespace Luminumbra::Client::UI;
    // Each hidden leaf is visited, even though it produces no record. Distribute
    // them across two branches so a per-parent child limit cannot replace the
    // aggregate visited budget. The other (hidden) documents each cost one node.
    document.SetInnerRML("<div id=\"budget_left\"/><div id=\"budget_right\"/>");
    auto* budget_left = document.GetElementById("budget_left");
    auto* budget_right = document.GetElementById("budget_right");
    ASSERT_NE(budget_left, nullptr);
    ASSERT_NE(budget_right, nullptr);
    const auto document_nodes = static_cast<std::size_t>(ui.GetContext()->GetNumDocuments());
    ASSERT_LT(document_nodes + 2, kUiLayoutMaxElements);
    const auto hidden_leaves = kUiLayoutMaxElements - document_nodes - 2;
    for (std::size_t index = 0; index < hidden_leaves; ++index) {
        auto leaf = document.CreateElement("div");
        ASSERT_NE(leaf, nullptr);
        ASSERT_TRUE(leaf->SetProperty("visibility", "hidden"));
        (index < hidden_leaves / 2 ? budget_left : budget_right)->AppendChild(std::move(leaf));
    }
    document.Show();
    ui.Render();
    const auto at_limit = CollectUiLayout(ui.GetContext(), nullptr, "budget", width, height);
    ASSERT_EQ(at_limit.rml_elements.size(), 3u);
    EXPECT_EQ(at_limit.rml_elements[0].id, "first");
    EXPECT_EQ(at_limit.rml_elements[1].id, "budget_left");
    EXPECT_EQ(at_limit.rml_elements[2].id, "budget_right");
    auto extra_leaf = document.CreateElement("div");
    ASSERT_NE(extra_leaf, nullptr);
    ASSERT_TRUE(extra_leaf->SetProperty("visibility", "hidden"));
    budget_right->AppendChild(std::move(extra_leaf));
    document.UpdateDocument();
    ui.Render();
    EXPECT_THROW(CollectUiLayout(ui.GetContext(), nullptr, "budget", width, height),
                 std::length_error);
    document.Hide();
    // A pruned document costs one visited node; its oversized subtree is not visited.
    EXPECT_TRUE(
        CollectUiLayout(ui.GetContext(), nullptr, "hidden", width, height).rml_elements.empty());
}

void ExpectLayoutGeometryAndText(const Luminumbra::Client::UI::UiLayout& layout,
                                 Rml::Element& input_element) {
    using namespace Luminumbra::Client::UI;
    const auto find = [&](const std::string& id) {
        return std::find_if(layout.rml_elements.begin(),
                            layout.rml_elements.end(),
                            [&](const auto& element) { return element.id == id; });
    };
    for (const auto* id : {"hidden",
                           "hidden_child",
                           "invisible",
                           "visible_override",
                           "nested_hidden",
                           "nested_override",
                           "hidden_document",
                           "hidden_document_child",
                           "visibility_dom",
                           "visibility_generated",
                           "display_dom",
                           "display_generated"})
        EXPECT_EQ(find(id), layout.rml_elements.end()) << id;
    ASSERT_NO_FATAL_FAILURE(ExpectLayoutVisibilityRecords(layout));
    const auto text = find("text");
    const auto clip = find("clip");
    const auto unclipped = find("unclipped");
    const auto second_child = find("second_child");
    const auto input = find("input");
    const auto empty_input = find("empty_input");
    ASSERT_NE(text, layout.rml_elements.end());
    ASSERT_NE(clip, layout.rml_elements.end());
    ASSERT_NE(unclipped, layout.rml_elements.end());
    ASSERT_NE(second_child, layout.rml_elements.end());
    ASSERT_NE(input, layout.rml_elements.end());
    ASSERT_NE(empty_input, layout.rml_elements.end());
    EXPECT_EQ(input->text, "New World");
    EXPECT_TRUE(empty_input->text.empty());
    const auto input_index = static_cast<std::size_t>(input - layout.rml_elements.begin());
    for (int index = 0; index < input_element.GetNumChildren(true); ++index) {
        const auto child = find("input_child_" + std::to_string(index));
        ASSERT_NE(child, layout.rml_elements.end());
        EXPECT_EQ(child->parent, std::optional<std::size_t>(input_index));
        EXPECT_EQ(child->depth, input->depth + 1);
        EXPECT_EQ(static_cast<std::size_t>(child - layout.rml_elements.begin()),
                  input_index + 1 + static_cast<std::size_t>(index));
    }
    EXPECT_EQ(find("input_child_0")->text, "New World");
    EXPECT_LT(text, second_child) << "context document order";
    EXPECT_EQ(text->text, "before  after");
    EXPECT_EQ(text->tag, "div");
    ASSERT_TRUE(text->parent.has_value());
    EXPECT_EQ(
        text->parent,
        std::optional<std::size_t>(static_cast<std::size_t>(clip - layout.rml_elements.begin())));
    EXPECT_EQ(text->depth, clip->depth + 1);
    ASSERT_TRUE(text->clip.has_value());
    const auto clip_rect = text->clip.value_or(UiLayoutRect{});
    EXPECT_DOUBLE_EQ(clip_rect.x, 10);
    EXPECT_DOUBLE_EQ(clip_rect.y, 20);
    EXPECT_DOUBLE_EQ(clip_rect.w, 100);
    EXPECT_DOUBLE_EQ(clip_rect.h, 80);
    EXPECT_FALSE(text->clip_masked);
    EXPECT_FALSE(unclipped->clip.has_value());
    EXPECT_FALSE(unclipped->z.has_value()) << "raw CSS z-index is not effective paint order";
    for (const auto& element : layout.rml_elements) {
        EXPECT_GE(element.rect.x, 0);
        EXPECT_GE(element.rect.y, 0);
        EXPECT_LE(element.rect.x + element.rect.w, layout.width);
        EXPECT_LE(element.rect.y + element.rect.h, layout.height);
    }
}

TEST(UiSmokeTest, LayoutIncludesVisibleDocumentsDirectTextClipsAndTree) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    // Shut RmlUi down before its interfaces and the GL context, even on ASSERT failure.
    const ScopedUiShutdown shutdown(ui);
    ASSERT_NE(ui.GetContext(), nullptr);
    auto* first = ui.GetContext()->LoadDocumentFromMemory(R"(
        <rml><head><style>
        body, div { display: block; }
        body { width: 700px; height: 500px; font-family: Lora; font-size: 16px; }
        #clip { position: absolute; left: 10px; top: 20px;
                width: 100px; height: 80px; overflow: hidden; }
        #text { width: 120px; height: 90px; }
        input { display: inline-block; width: 180px; height: 24px; }
        </style></head><body id="first">
        <div id="clip"><div id="text">  before <span>nested</span> after  </div></div>
        <div id="hidden" style="display: none">
            <div id="hidden_child" style="visibility: visible" /></div>
        <div id="invisible" style="visibility: hidden; width: 40px; height: 30px;
                                   overflow: hidden">
            <div id="visible_override" style="visibility: visible; width: 80px">
                <div id="nested_hidden" style="visibility: hidden">
                    <div id="nested_override" style="visibility: visible">omitted</div>
                </div>
            </div>
        </div>
        <div id="direct_text">kept</div>
        <div id="transparent" style="opacity: 0">
            <div id="opaque_override" style="opacity: 1">opaque</div></div>
        <div id="zero_size" style="width: 0px; height: 0px" />
        <div id="unclipped" style="position: absolute; left: 200px; top: 20px;
                                   width: 30px; height: 40px; z-index: 7" />
        <input id="input" type="text" value="New World" />
        <input id="empty_input" type="text" value="" />
        </body></rml>)");
    auto* second = ui.GetContext()->LoadDocumentFromMemory(R"(
        <rml><head><style>
        body, div { display: block; }
        body { width: 600px; height: 400px; font-family: Lora; font-size: 16px; }
        </style></head>
        <body id="second"><div id="second_child" /></body></rml>)");
    // RmlUi initializes document visibility in ProcessHeader, on closing <head>.
    auto* hidden_document = ui.GetContext()->LoadDocumentFromMemory(
        "<rml><head></head><body id=\"hidden_document\">"
        "<div id=\"hidden_document_child\" style=\"visibility: visible\" /></body></rml>");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(hidden_document, nullptr);
    EXPECT_FALSE(hidden_document->IsVisible());
    ASSERT_NO_FATAL_FAILURE(AppendHiddenLayoutText(*first));
    auto* input_element = first->GetElementById("input");
    ASSERT_NE(input_element, nullptr);
    ASSERT_EQ(input_element->GetNumChildren(), 0);
    ASSERT_EQ(input_element->GetNumChildren(true), 3);
    // The text, selected text and selection nodes are all non-DOM children.
    for (int index = 0; index < input_element->GetNumChildren(true); ++index) {
        auto* child = input_element->GetChild(index);
        ASSERT_NE(child, nullptr);
        child->SetId("input_child_" + std::to_string(index));
    }
    first->Show();
    second->Show();
    ui.GetContext()->Update();
    ui.Render();
    ASSERT_NO_FATAL_FAILURE(ExpectLocalVisibilityOverrides(*first, *hidden_document));
    using namespace Luminumbra::Client::UI;
    int width = 0, height = 0;
    glfwGetFramebufferSize(context.window(), &width, &height);
    const auto layout = CollectUiLayout(ui.GetContext(), nullptr, "fixture", width, height);
    ASSERT_EQ(layout.width, width);
    ASSERT_EQ(layout.height, height);
    ASSERT_NO_FATAL_FAILURE(ExpectLayoutGeometryAndText(layout, *input_element));
    const auto bytes = SerializeUiLayout(layout);
    ui.Render();
    EXPECT_EQ(
        bytes,
        SerializeUiLayout(CollectUiLayout(ui.GetContext(), nullptr, "fixture", width, height)));
    auto* clipping_element = first->GetElementById("clip");
    ASSERT_NE(clipping_element, nullptr);
    clipping_element->SetProperty("border-radius", "8px");
    ui.GetContext()->Update();
    ui.Render();
    const auto masked = CollectUiLayout(ui.GetContext(), nullptr, "masked", width, height);
    const auto masked_text = std::find_if(masked.rml_elements.begin(),
                                          masked.rml_elements.end(),
                                          [](const auto& element) { return element.id == "text"; });
    ASSERT_NE(masked_text, masked.rml_elements.end());
    EXPECT_TRUE(masked_text->clip_masked);
    EXPECT_TRUE(masked_text->clip.has_value());
    clipping_element->SetProperty("transform", "translateX(5px)");
    ui.GetContext()->Update();
    ui.Render();
    const auto transformed = CollectUiLayout(ui.GetContext(), nullptr, "masked", width, height);
    const auto transformed_text =
        std::find_if(transformed.rml_elements.begin(),
                     transformed.rml_elements.end(),
                     [](const auto& element) { return element.id == "text"; });
    ASSERT_NE(transformed_text, transformed.rml_elements.end());
    EXPECT_TRUE(transformed_text->clip_masked);
    EXPECT_FALSE(transformed_text->clip.has_value()) << "transformed mask has no scissor";
    ASSERT_NO_FATAL_FAILURE(ExpectOffscreenLayout(ui, *first, width, height));
    // The context also owns debugger documents, including its visible render hook.
    // Hide every document before requiring an empty sidecar; Hide updates visibility immediately.
    // Snapshot the fixture's documents because hiding can reorder them through focus changes.
    std::vector<Rml::ElementDocument*> documents;
    const int document_count = ui.GetContext()->GetNumDocuments();
    for (int index = 0; index < document_count; ++index) {
        auto* document = ui.GetContext()->GetDocument(index);
        ASSERT_NE(document, nullptr);
        documents.push_back(document);
    }
    for (auto* document : documents) {
        document->Hide();
        EXPECT_FALSE(document->IsVisible()) << document->GetId();
    }
    const auto empty = CollectUiLayout(ui.GetContext(), nullptr, "hidden", width, height);
    std::ostringstream remaining_ids;
    for (const auto& element : empty.rml_elements)
        remaining_ids << " [" << element.id << "]";
    EXPECT_TRUE(empty.rml_elements.empty()) << "Remaining element ids:" << remaining_ids.str();

    ASSERT_NO_FATAL_FAILURE(ExpectLayoutVisitedBudget(ui, *first, width, height));
}

static Luminumbra::Persistence::SavedWorldCatalog SavedWorldFixture() {
    Luminumbra::Persistence::SavedWorldCatalog catalog;
    Luminumbra::Persistence::SavedWorld world;
    world.metadata.worldId = "interaction_fixture";
    world.metadata.name = "Interaction Test World";
    world.metadata.worldType = "default";
    world.metadata.seed = "424242";
    catalog.worlds.push_back(world);
    return catalog;
}

TEST(UiSmokeTest, AuthoredRmlDocumentsLoadAndExposeRequiredElements) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    fs::create_directories(ArtifactRoot());
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct DocumentSpec {
        const char* path;
        std::vector<const char*> required_ids;
    };

    const std::vector<DocumentSpec> documents = {
        {"main_menu.rml",
         {"main_menu",
          "new_world_btn",
          "load_world_btn",
          "settings_btn",
          "quit_btn",
          "notification",
          "notification_text"}},
        {"world_creation.rml",
         {"world_name", "world_seed", "world_type", "back_btn", "create_btn"}},
        {"world_selection.rml",
         {"world_selection",
          "world_list_items",
          "world_list_status",
          "no_worlds",
          "back_btn",
          "load_selected_btn",
          "new_world_btn"}},
        {"container.rml",
         {"container",
          "container_title",
          "chest_0_move",
          "chest_15_move",
          "container_load",
          "pack_11_eat",
          "hand_0_move",
          "container_notice",
          "container_close"}},
        {"play_together.rml",
         {"play_together",
          "together_activity",
          "together_progress_bar",
          "together_notice",
          "together_as_new",
          "together_server_7_go",
          "together_hosted_5_go",
          "together_address",
          "together_join_address",
          "together_host",
          "together_cancel",
          "back_btn"}},
        {"settings.rml",
         {"settings",
          "setting_resolution",
          "setting_window_mode",
          "setting_vsync",
          "setting_fov",
          "setting_mouse_sensitivity",
          "setting_audio_master",
          "setting_audio_sfx",
          "setting_audio_music",
          "setting_audio_ambient",
          "apply_settings_btn",
          "back_btn",
          "vsync_toggle",
          "perf_hud_toggle",
          "open_developer_console",
          "developer_help_btn",
          "developer_help",
          "window_mode_prev",
          "window_mode_next",
          "window_mode_value"}},
        {"pause.rml", {"pause", "resume_btn", "settings_btn", "quit_menu_btn"}},
        {"hud.rml", {"hud"}},
    };

    int required_elements_checked = 0;
    int linked_stylesheets_checked = 0;
    for (const DocumentSpec& spec : documents) {
        const fs::path document_path = source_root / "data/ui" / spec.path;
        const std::string source = ReadTextFile(document_path);
        ASSERT_FALSE(source.empty()) << document_path.string();
        for (const std::string& stylesheet : ExtractLinkedStylesheets(source)) {
            ++linked_stylesheets_checked;
            EXPECT_TRUE(fs::exists(source_root / "data/ui" / stylesheet))
                << "Missing stylesheet linked from " << spec.path << ": " << stylesheet;
        }

        ui.RequestLoadDocument(spec.path);
        ui.Update();
        Rml::ElementDocument* document = nullptr;
        for (int i = 0; i < ui.GetContext()->GetNumDocuments(); ++i) {
            Rml::ElementDocument* candidate = ui.GetContext()->GetDocument(i);
            if (candidate && candidate->GetElementById(spec.required_ids.front())) {
                document = candidate;
                break;
            }
        }
        ASSERT_NE(document, nullptr) << spec.path;

        for (const char* id : spec.required_ids) {
            ++required_elements_checked;
            EXPECT_NE(document->GetElementById(id), nullptr) << spec.path << " missing #" << id;
        }
    }

    const fs::path font = source_root / "data/fonts/Lora/static/Lora-Regular.ttf";
    EXPECT_TRUE(fs::exists(font)) << font.string();

    const std::string manager_source =
        ReadTextFile(source_root / "src/luminumbra_client/ui/Rml_UIManager.cpp") +
        ReadTextFile(source_root / "src/luminumbra_client/app/GameScreens.h") +
        ReadTextFile(source_root / "data/ui/main_menu.rml");
    ASSERT_FALSE(manager_source.empty());
    const std::vector<std::string> required_navigation_edges = {
        "new_world_btn",
        "world_creation.rml",
        "load_world_btn",
        "world_selection.rml",
        "quit_btn",
        "back_btn",
        "main_menu.rml",
        "create_btn",
    };
    for (const std::string& edge : required_navigation_edges) {
        EXPECT_NE(manager_source.find(edge), std::string::npos) << edge;
    }

    WriteUiArtifact(ArtifactRoot() / "ui_smoke.json",
                    static_cast<int>(documents.size()),
                    required_elements_checked,
                    linked_stylesheets_checked,
                    static_cast<int>(required_navigation_edges.size()));

    ui.Shutdown();
}

TEST(UiSmokeTest, UiStateNavigationMaintainsDocumentAndGameState) {
    auto& state = Luminumbra::Client::UI::UIState();

    state.NavigateToDocument("main_menu.rml");
    EXPECT_EQ(state.currentUIDocument.Get(), "main_menu.rml");
    EXPECT_EQ(state.currentGameState.Get(), Luminumbra::Client::UI::GameState::MainMenu);
    EXPECT_TRUE(state.isMainMenu.Get());
    EXPECT_FALSE(state.isInGame.Get());

    state.NavigateToDocument("world_creation.rml");
    EXPECT_EQ(state.currentUIDocument.Get(), "world_creation.rml");
    EXPECT_EQ(state.currentGameState.Get(), Luminumbra::Client::UI::GameState::WorldCreation);
    EXPECT_FALSE(state.isMainMenu.Get());

    state.NavigateToDocument("world_selection.rml");
    EXPECT_EQ(state.currentUIDocument.Get(), "world_selection.rml");
    EXPECT_EQ(state.currentGameState.Get(), Luminumbra::Client::UI::GameState::WorldSelection);
    EXPECT_FALSE(state.isMainMenu.Get());

    state.ShowNotification("UI smoke", 2.0f);
    EXPECT_EQ(state.notificationMessage.Get(), "UI smoke");
    EXPECT_FLOAT_EQ(state.notificationTimeout.Get(), 2.0f);
    state.ClearNotification();
    EXPECT_TRUE(state.notificationMessage.Get().empty());
    EXPECT_FLOAT_EQ(state.notificationTimeout.Get(), 0.0f);
}

TEST(UiSmokeTest, ComponentLayerOwnsListenersAndImplementsInteractiveState) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    Rml::ElementDocument* document = ui.GetContext()->LoadDocumentFromMemory(R"(
        <rml><head><style>body { font-family: Lora; }</style></head><body>
          <button id="component_button"></button>
          <div><input id="component_input" type="text" /></div>
          <div id="component_panel"><p>original</p></div>
          <div>
            <div id="loading_worlds"></div><div id="no_worlds"></div>
            <div id="component_world_list"><div id="world_list_items"></div></div>
          </div>
        </body></rml>)");
    ASSERT_NE(document, nullptr);
    document->Show();
    ui.GetContext()->Update();

    using Luminumbra::Client::UI::Button;
    using Luminumbra::Client::UI::Input;
    using Luminumbra::Client::UI::Panel;
    using Luminumbra::Client::UI::Property;
    using Luminumbra::Client::UI::WorldInfo;
    using Luminumbra::Client::UI::WorldList;

    int clicks = 0;
    Button button("component_button");
    button.SetText("Create");
    button.SetStyle(Button::Style::Accent);
    button.SetSize(Button::Size::Large);
    button.SetClickHandler([&clicks]() { ++clicks; });
    button.Initialize(document);
    ASSERT_TRUE(button.IsValid());
    EXPECT_TRUE(button.HasClass("btn-accent"));
    EXPECT_TRUE(button.HasClass("btn-lg"));
    button.SetText("<em>not markup</em>");
    EXPECT_EQ(button.GetElement()->QuerySelector("em"), nullptr);
    button.GetElement()->Click();
    EXPECT_EQ(clicks, 1);
    button.SetEnabled(false);
    button.GetElement()->Click();
    EXPECT_EQ(clicks, 1);
    button.Destroy();
    document->GetElementById("component_button")->Click();
    EXPECT_EQ(clicks, 1) << "destroyed component left a live event callback";

    Input input("component_input");
    input.SetType(Input::Type::Email);
    input.SetRequired(true);
    input.SetValidationMessage("Enter a valid email");
    input.Initialize(document);
    input.SetValue("invalid");
    EXPECT_FALSE(input.Validate());
    EXPECT_NE(document->GetElementById("component_input_error"), nullptr);
    input.SetValue("player@example.com");
    EXPECT_TRUE(input.Validate());

    Property<bool> expanded{true};
    Panel panel("component_panel");
    panel.SetTitle("Details");
    panel.SetCollapsible(true);
    panel.BindExpanded(expanded);
    panel.Initialize(document);
    ASSERT_NE(document->GetElementById("component_panel_toggle"), nullptr);
    panel.SetTitle("<em>Details</em>");
    EXPECT_EQ(document->GetElementById("component_panel_title")->QuerySelector("em"), nullptr);
    document->GetElementById("component_panel_toggle")->Click();
    EXPECT_FALSE(panel.IsExpanded());
    EXPECT_FALSE(expanded.Get());

    const auto today = std::chrono::year_month_day{
        std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
    std::ostringstream todayText;
    todayText << static_cast<int>(today.year()) << '-' << std::setfill('0') << std::setw(2)
              << static_cast<unsigned>(today.month()) << '-' << std::setw(2)
              << static_cast<unsigned>(today.day());

    WorldList worlds("component_world_list");
    worlds.Initialize(document);
    worlds.SetWorlds({
        WorldInfo{"a", "<em>Alpha</em>", "default", "1", todayText.str(), "2026-01-01", 1024, true},
        WorldInfo{"b", "Beta", "mountains", "2", "2020-01-01", "2020-01-01", 2048, false},
    });
    EXPECT_EQ(worlds.GetWorldCount(), 2u);
    EXPECT_EQ(document->GetElementById("world_list_items")->QuerySelector("em"), nullptr);
    worlds.ShowFavoritesOnly(true);
    EXPECT_EQ(worlds.GetFilteredWorldCount(), 1u);
    worlds.ShowFavoritesOnly(false);
    worlds.ShowRecentOnly(true);
    EXPECT_EQ(worlds.GetFilteredWorldCount(), 1u);
    worlds.SetLoading(true);
    ui.GetContext()->Update();
    EXPECT_EQ(document->GetElementById("loading_worlds")->GetDisplay(), Rml::Style::Display::Block);
    worlds.SetLoading(false);

    ui.Shutdown();
}

TEST(UiSmokeTest, AuthoredMenuInteractionsNavigateAndInvokeCallbacks) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    fs::create_directories(ArtifactRoot());
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct CreatedWorld {
        std::string name;
        std::string seed;
        std::string type;
        std::vector<Luminumbra::Client::WorldGenParam> params;
    };

    std::optional<CreatedWorld> created_world;
    std::optional<std::string> loaded_world_id;
    ui.SetWorldCreationCallback([&](const std::string& name,
                                    const std::string& seed,
                                    const std::string& type,
                                    const std::vector<Luminumbra::Client::WorldGenParam>& params) {
        created_world = CreatedWorld{name, seed, type, params};
    });
    ui.SetLoadWorldCallback([&](const std::string& world_id) { loaded_world_id = world_id; });
    ui.SetSavedWorldList(SavedWorldFixture);

    int navigation_clicks_checked = 0;
    int form_fields_checked = 0;

    Rml::ElementDocument* main_menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(main_menu, nullptr);
    ClickAndUpdate(ui, main_menu->GetElementById("new_world_btn"));
    ++navigation_clicks_checked;

    Rml::ElementDocument* world_creation =
        FindDocumentByElementId(ui.GetContext(), "world_creation");
    ASSERT_NE(world_creation, nullptr);
    SetControlValue(world_creation, "world_name", "Interaction Test World");
    SetControlValue(world_creation, "world_seed", "424242");
    SetControlValue(world_creation, "world_type", "mountains");
    form_fields_checked += 3;
    ClickAndUpdate(ui, world_creation->GetElementById("create_btn"));
    ASSERT_TRUE(created_world.has_value());
    if (!created_world.has_value())
        return;
    EXPECT_EQ(created_world->name, "Interaction Test World");
    EXPECT_EQ(created_world->seed, "424242");
    EXPECT_EQ(created_world->type, "mountains");

    ClickAndUpdate(ui, world_creation->GetElementById("back_btn"));
    ++navigation_clicks_checked;
    main_menu = FindDocumentByElementId(ui.GetContext(), "main_menu");
    ASSERT_NE(main_menu, nullptr);

    ClickAndUpdate(ui, main_menu->GetElementById("load_world_btn"));
    ++navigation_clicks_checked;
    Rml::ElementDocument* world_selection =
        FindDocumentByElementId(ui.GetContext(), "world_selection");
    ASSERT_NE(world_selection, nullptr);
    EXPECT_FALSE(loaded_world_id.has_value());
    Rml::Element* first_world = FirstWorldListItem(world_selection);
    ASSERT_NE(first_world, nullptr);
    const std::string expected_world_id =
        first_world->GetAttribute<Rml::String>("data-world-id", "");
    ASSERT_FALSE(expected_world_id.empty());
    ClickAndUpdate(ui, first_world);
    ++navigation_clicks_checked;
    EXPECT_FALSE(loaded_world_id.has_value());
    EXPECT_EQ(first_world->GetAttribute<Rml::String>("data-selected", ""), "true");
    Rml::Element* load_selected = world_selection->GetElementById("load_selected_btn");
    ASSERT_NE(load_selected, nullptr);
    EXPECT_FALSE(load_selected->HasAttribute("disabled"));
    ClickAndUpdate(ui, load_selected);
    ASSERT_TRUE(loaded_world_id.has_value());
    if (!loaded_world_id.has_value())
        return;
    EXPECT_EQ(*loaded_world_id, expected_world_id);

    ClickAndUpdate(ui, world_selection->GetElementById("back_btn"));
    ++navigation_clicks_checked;
    main_menu = FindDocumentByElementId(ui.GetContext(), "main_menu");
    ASSERT_NE(main_menu, nullptr);

    glfwSetWindowShouldClose(context.window(), GLFW_FALSE);
    ClickAndUpdate(ui, main_menu->GetElementById("quit_btn"));
    ++navigation_clicks_checked;
    const bool quit_requested = glfwWindowShouldClose(context.window()) != 0;
    EXPECT_TRUE(quit_requested);

    WriteUiInteractionArtifact(ArtifactRoot() / "ui_interactions.json",
                               navigation_clicks_checked,
                               form_fields_checked,
                               created_world->name,
                               created_world->seed,
                               created_world->type,
                               *loaded_world_id,
                               quit_requested);

    ui.Shutdown();
}

// settings.rml round-trip: the SettingsBridge getters seed the form on load,
// changing a control pushes through the matching setter live, and Apply & Save
// flushes every control and invokes Save. Reaches the screen via the
// main-menu settings_btn navigation path (the menu "open settings" flow).
TEST(UiSmokeTest, SettingsScreenRoundTripsThroughTheBridge) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    // In-memory model the bridge reads from / writes to.
    struct Model {
        std::string resolution = "1920x1080";
        std::string window_mode = "borderless";
        bool vsync = true;
        int frame_cap = 120;
        bool perf_hud = true;
        int console_opens = 0;
        float fov = 45.0f;
        float sensitivity = 0.025f;
        float audio_master = 1.0f;
        float audio_sfx = 1.0f;
        float audio_music = 1.0f;
        float audio_ambient = 1.0f;
        int save_count = 0;
    } model;

    Luminumbra::Client::SettingsBridge sb;
    sb.GetResolution = [&] {
        return model.resolution;
    };
    sb.SetResolution = [&](const std::string& v) {
        model.resolution = v;
    };
    sb.GetWindowMode = [&] {
        return model.window_mode;
    };
    sb.SetWindowMode = [&](const std::string& v) {
        model.window_mode = v;
    };
    sb.GetPerfHud = [&] {
        return model.perf_hud;
    };
    sb.SetPerfHud = [&](bool visible) {
        model.perf_hud = visible;
        ++model.save_count; // The real setter mutates the registry and saves immediately.
    };
    sb.OpenDeveloperConsole = [&] {
        ++model.console_opens;
    };
    sb.GetDeveloperHelp = [] {
        return std::string("console.toggle = F1\nshader.reload = F5");
    };
    sb.GetVSync = [&] {
        return model.vsync;
    };
    sb.SetVSync = [&](bool v) {
        model.vsync = v;
    };
    sb.GetFrameCap = [&] {
        return model.frame_cap;
    };
    sb.SetFrameCap = [&](int cap) {
        model.frame_cap = cap;
    };
    sb.GetFov = [&] {
        return model.fov;
    };
    sb.SetFov = [&](float v) {
        model.fov = v;
    };
    sb.GetMouseSensitivity = [&] {
        return model.sensitivity;
    };
    sb.SetMouseSensitivity = [&](float v) {
        model.sensitivity = v;
    };
    sb.GetAudioMaster = [&] {
        return model.audio_master;
    };
    sb.SetAudioMaster = [&](float v) {
        model.audio_master = v;
    };
    sb.GetAudioSfx = [&] {
        return model.audio_sfx;
    };
    sb.SetAudioSfx = [&](float v) {
        model.audio_sfx = v;
    };
    sb.GetAudioMusic = [&] {
        return model.audio_music;
    };
    sb.SetAudioMusic = [&](float v) {
        model.audio_music = v;
    };
    sb.GetAudioAmbient = [&] {
        return model.audio_ambient;
    };
    sb.SetAudioAmbient = [&](float v) {
        model.audio_ambient = v;
    };
    sb.Save = [&] {
        ++model.save_count;
        return true;
    };
    ui.SetSettingsBridge(std::move(sb));

    // Open the settings screen via the main-menu "Settings" button.
    Rml::ElementDocument* main_menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(main_menu, nullptr);
    ClickAndUpdate(ui, main_menu->GetElementById("settings_btn"));

    Rml::ElementDocument* settings = FindDocumentByElementId(ui.GetContext(), "settings");
    ASSERT_NE(settings, nullptr) << "settings_btn must navigate to settings.rml";

    // PopulateSettingsForm: every control is seeded from the bridge getters.
    auto control_value = [&](const char* id) -> std::string {
        Rml::Element* el = settings->GetElementById(id);
        auto* control = dynamic_cast<Rml::ElementFormControl*>(el);
        return control ? std::string(control->GetValue()) : std::string();
    };
    EXPECT_EQ(control_value("setting_resolution"), "1920x1080");
    EXPECT_EQ(control_value("setting_window_mode"), "borderless");
    EXPECT_EQ(control_value("setting_vsync"), "on");
    EXPECT_EQ(control_value("setting_frame_cap"), "120");
    EXPECT_EQ(std::stof(control_value("setting_fov")), 45.0f);
    EXPECT_NEAR(std::stof(control_value("setting_mouse_sensitivity")), 0.025f, 1e-4f);

    // Live-apply: change a control and dispatch "change"; the matching setter fires.
    auto change_control = [&](const char* id, const std::string& value) {
        Rml::Element* el = settings->GetElementById(id);
        ASSERT_NE(el, nullptr) << id;
        auto* control = dynamic_cast<Rml::ElementFormControl*>(el);
        ASSERT_NE(control, nullptr) << id;
        control->SetValue(value);
        Rml::Dictionary params;
        el->DispatchEvent(Rml::EventId::Change, params);
        ui.Update();
    };

    change_control("setting_window_mode", "fullscreen");
    EXPECT_EQ(model.window_mode, "fullscreen");

    change_control("setting_vsync", "invalid");
    EXPECT_TRUE(model.vsync);
    change_control("setting_vsync", "off");
    EXPECT_FALSE(model.vsync);

    for (const int cap : {30, 60, 120, 144, 165, 240, 0}) {
        change_control("setting_frame_cap", std::to_string(cap));
        EXPECT_EQ(model.frame_cap, cap);
        EXPECT_EQ(control_value("setting_frame_cap"), std::to_string(cap));
    }
    change_control("setting_frame_cap", "144");
    change_control("setting_frame_cap", "61");
    EXPECT_EQ(model.frame_cap, 144);

    // UI edits update the saved choices while each measurement mode keeps
    // presentation uncapped. Leaving measurement uses the latest live edits.
    using luminumbra::core::FramePacingOverrides;
    for (const auto overrides :
         {FramePacingOverrides{
              .benchmark_active = true, .scenario_active = false, .profiling_active = false},
          FramePacingOverrides{
              .benchmark_active = false, .scenario_active = true, .profiling_active = false},
          FramePacingOverrides{
              .benchmark_active = false, .scenario_active = false, .profiling_active = true}}) {
        for (const bool vsync : {true, false}) {
            change_control("setting_vsync", vsync ? "on" : "off");
            change_control("setting_frame_cap", "240");
            EXPECT_EQ(model.vsync, vsync);
            EXPECT_EQ(model.frame_cap, 240);
            const auto pacing =
                luminumbra::core::ResolveFramePacing(model.vsync, model.frame_cap, overrides);
            EXPECT_FALSE(pacing.vsync);
            EXPECT_EQ(pacing.frame_cap, 0);
            const auto restored =
                luminumbra::core::ResolveFramePacing(model.vsync, model.frame_cap);
            EXPECT_EQ(restored.vsync, vsync);
            EXPECT_EQ(restored.frame_cap, 240);
        }
    }

    change_control("setting_fov", "90");
    EXPECT_FLOAT_EQ(model.fov, 90.0f);

    change_control("setting_mouse_sensitivity", "0.5");
    EXPECT_NEAR(model.sensitivity, 0.5f, 1e-4f);

    change_control("setting_audio_master", "0.4");
    EXPECT_NEAR(model.audio_master, 0.4f, 1e-4f);
    // The ambient level is its own slider: it moves only the ambient value.
    change_control("setting_audio_ambient", "0.3");
    EXPECT_NEAR(model.audio_ambient, 0.3f, 1e-4f);
    EXPECT_NEAR(model.audio_music, 1.0f, 1e-4f);
    EXPECT_NEAR(model.audio_sfx, 1.0f, 1e-4f);

    // Apply & Save flushes every control then persists via Save.
    EXPECT_EQ(model.save_count, 0);
    ClickAndUpdate(ui, settings->GetElementById("apply_settings_btn"));
    EXPECT_EQ(model.save_count, 1) << "Apply & Save must invoke the bridge Save()";

    auto* perf_toggle = settings->GetElementById("perf_hud_toggle");
    ASSERT_NE(perf_toggle, nullptr);
    EXPECT_TRUE(perf_toggle->IsClassSet("on"));
    ClickAndUpdate(ui, perf_toggle);
    EXPECT_FALSE(model.perf_hud);
    EXPECT_FALSE(perf_toggle->IsClassSet("on"));
    EXPECT_EQ(model.save_count, 2);
    settings = LoadDocumentAndFind(ui, "settings.rml", "settings");
    ASSERT_NE(settings, nullptr);
    perf_toggle = settings->GetElementById("perf_hud_toggle");
    ASSERT_NE(perf_toggle, nullptr);
    EXPECT_FALSE(perf_toggle->IsClassSet("on"));
    ClickAndUpdate(ui, settings->GetElementById("open_developer_console"));
    EXPECT_EQ(model.console_opens, 1);
    auto* help = settings->GetElementById("developer_help");
    ASSERT_NE(help, nullptr);
    EXPECT_NE(help->GetInnerRML().find("console.toggle = F1"), std::string::npos);
    EXPECT_EQ(help->GetDisplay(), Rml::Style::Display::None);
    ClickAndUpdate(ui, settings->GetElementById("developer_help_btn"));
    EXPECT_FALSE(help->IsClassSet("hidden"));
    EXPECT_EQ(help->GetDisplay(), Rml::Style::Display::Block);
    ClickAndUpdate(ui, settings->GetElementById("developer_help_btn"));
    EXPECT_TRUE(help->IsClassSet("hidden"));
    EXPECT_EQ(help->GetDisplay(), Rml::Style::Display::None);
    // A change made in the hub refreshes the ordinary settings value from the same getter.
    model.perf_hud = true;
    ui.RefreshDeveloperSettings();
    EXPECT_TRUE(perf_toggle->IsClassSet("on"));

    ui.Shutdown();
}

TEST(UiSmokeTest, TexturePoolOverlayTracksLivePreference) {
    using namespace Luminumbra::Client;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);
    bool enabled = false;
    SettingsBridge bridge;
    bridge.TexturePoolText = [&](bool overlay) {
        return overlay && !enabled ? std::string{} : std::string{"Texture VRAM 42 / 512 MiB"};
    };
    ui.SetSettingsBridge(std::move(bridge));
    auto* hud = LoadDocumentAndFind(ui, "hud.rml", "hud");
    ASSERT_NE(hud, nullptr);
    auto* meter = hud->GetElementById("texture_pool_meter");
    ASSERT_NE(meter, nullptr);
    EXPECT_TRUE(meter->IsClassSet("hidden"));
    enabled = true;
    ui.Update();
    EXPECT_FALSE(meter->IsClassSet("hidden"));
    EXPECT_EQ(meter->GetInnerRML(), "Texture VRAM 42 / 512 MiB");
    enabled = false;
    ui.Update();
    EXPECT_TRUE(meter->IsClassSet("hidden"));
    EXPECT_TRUE(meter->GetInnerRML().empty());
    ui.Shutdown();
}

TEST(UiSmokeTest, GraphicsControlsUseOneBridgeAndShowSessionValuesAndFailures) {
    using namespace Luminumbra::Client;
    using namespace luminumbra::core;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);
    GraphicsSettingsState state({}, {{"render_scale", 0.67}});
    int edits = 0;
    SettingsBridge bridge;
    bridge.TexturePoolText = [](bool overlay) {
        return overlay ? std::string{} : std::string{"Texture VRAM 42 / 512 MiB"};
    };
    bridge.GetGraphics = [&] {
        return state.Display();
    };
    bridge.EditGraphics = [&](const GraphicsEdit& edit) {
        ++edits;
        if (edit.kind == GraphicsEditKind::DetectApply) {
            GraphicsHardwareInputs inputs;
            inputs.renderer = "<em>unknown GPU</em>";
            EXPECT_TRUE(state.Stage(edit, inputs));
        } else {
            EXPECT_TRUE(state.Stage(edit));
        }
        state.Applied(true, 0.0);
    };
    bridge.SaveGraphics = [&] {
        state.Saved(false);
    };
    bridge.Save = [] {
        return false;
    };
    ui.SetSettingsBridge(std::move(bridge));
    auto* settings = LoadDocumentAndFind(ui, "settings.rml", "settings");
    ASSERT_NE(settings, nullptr);
    auto* scale = settings->GetElementById("graphics_render_scale");
    ASSERT_NE(scale, nullptr);
    ASSERT_NE(dynamic_cast<Rml::ElementFormControl*>(scale), nullptr);
    EXPECT_NEAR(
        std::stof(dynamic_cast<Rml::ElementFormControl*>(scale)->GetValue()), 0.67f, 0.001f);
    EXPECT_TRUE(scale->HasAttribute("disabled"));
    EXPECT_EQ(settings->GetElementById("graphics_render_scale_session")->GetInnerRML(),
              " (session override)");

    const auto change = [&](const char* id, const char* value) {
        auto* element = settings->GetElementById(id);
        ASSERT_NE(element, nullptr);
        auto* control = dynamic_cast<Rml::ElementFormControl*>(element);
        ASSERT_NE(control, nullptr);
        control->SetValue(value);
        Rml::Dictionary params;
        element->DispatchEvent(Rml::EventId::Change, params);
        ui.Update();
    };
    change("graphics_render_scale", "0.5");
    EXPECT_EQ(edits, 0); // Session controls cannot write their effective values to saved choices.
    change("graphics_preset", "high");
    EXPECT_EQ(state.Settings().base_preset, GraphicsPreset::High);
    EXPECT_TRUE(state.Settings().overrides.empty());
    change("graphics_grass_density", "0.5");
    EXPECT_NE(settings->GetElementById("graphics_state")->GetInnerRML().find("Custom (base: High)"),
              std::string::npos);
    EXPECT_DOUBLE_EQ(std::get<double>(state.Settings().overrides.at("grass_density")), 0.5);
    change("graphics_grass_fade_start_m", "30");
    change("graphics_grass_fade_end_m", "60");
    change("graphics_far_terrain_radius_m", "1500");
    change("graphics_shadow_resolution", "1024");
    change("graphics_volumetric_quality", "0");
    change("graphics_grass_enabled", "off");
    change("graphics_ui_blur", "half");
    EXPECT_EQ(state.Settings().overrides.size(), 8u);
    change("graphics_texture_pool_mib", "512");
    EXPECT_FALSE(state.Display().effective.values.shared_tree_impostors);
    change("graphics_shared_tree_impostors", "on");
    EXPECT_TRUE(state.Display().effective.values.shared_tree_impostors);
    change("graphics_texture_overlay", "on");
    change("graphics_mip_debug", "on");
    EXPECT_EQ(state.Display().effective.values.texture_pool_mib, 512);
    EXPECT_TRUE(state.Display().effective.values.texture_overlay);
    EXPECT_TRUE(state.Display().effective.values.mip_debug);
    auto* meter = settings->GetElementById("texture_pool_meter");
    ASSERT_NE(meter, nullptr);
    EXPECT_EQ(meter->GetInnerRML(), "Texture VRAM 42 / 512 MiB");
    EXPECT_DOUBLE_EQ(state.Display().effective.values.far_outer_clip_m, 1550.0);
    EXPECT_EQ(state.Display().effective.values.shadow_resolution, 1024);
    EXPECT_FALSE(state.Display().effective.values.grass_enabled);
    EXPECT_EQ(state.Display().effective.values.ui_blur, UiBlurQuality::Half);
    ClickAndUpdate(ui, settings->GetElementById("graphics_reset"));
    EXPECT_EQ(state.Settings().base_preset, GraphicsPreset::High);
    EXPECT_TRUE(state.Settings().overrides.empty());
    ClickAndUpdate(ui, settings->GetElementById("graphics_detect"));
    EXPECT_EQ(state.Settings().base_preset, GraphicsPreset::Low);
    EXPECT_TRUE(state.Settings().overrides.empty());
    EXPECT_EQ(settings->GetElementById("graphics_hardware")->QuerySelector("em"), nullptr);
    EXPECT_NE(settings->GetElementById("graphics_hardware")->GetInnerRML().find("Recommended: Low"),
              std::string::npos);
    ClickAndUpdate(ui, settings->GetElementById("graphics_retry_save"));
    EXPECT_EQ(settings->GetElementById("graphics_status")->GetInnerRML(),
              "Save failed; graphics are active for this session");
    EXPECT_TRUE(state.Settings().overrides.empty());
    EXPECT_DOUBLE_EQ(state.Display().effective.values.render_scale, 0.67);
    ClickAndUpdate(ui, settings->GetElementById("back_btn"));
    auto* menu = FindDocumentByElementId(ui.GetContext(), "main_menu");
    ASSERT_NE(menu, nullptr);
    EXPECT_FALSE(menu->GetElementById("notification")->IsClassSet("hidden"));
    EXPECT_EQ(menu->GetElementById("notification_text")->GetInnerRML(),
              "Settings could not be saved. Reopen settings for details.");
    ui.Shutdown();
}

TEST(UiSmokeTest, GraphicsRowsExplainWhatThisMachineCannotDo) {
    using namespace Luminumbra::Client;
    using namespace luminumbra::core;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);
    AdapterCapabilities adapter;
    adapter.gl = adapter.compute = adapter.temporal_aa = adapter.fsr = true;
    adapter.adjustable_shadow_distance = true;
    GraphicsSettingsState state({}, {});
    const auto apply = [&] {
        ResolvedGraphics resolved;
        std::string error;
        EXPECT_TRUE(state.ResolveForApply(adapter, 45.0f, 1.0f, resolved, error, {})) << error;
        state.ConfirmCapabilities();
        state.Applied(true, 0.0);
    };
    apply();
    bool measuring = true;
    SettingsBridge bridge;
    bridge.GetGraphics = [&] {
        return state.Display();
    };
    bridge.EditGraphics = [&](const GraphicsEdit& edit) {
        if (state.Stage(edit))
            apply();
    };
    bridge.FramePacingOverridden = [&] {
        return measuring;
    };
    ui.SetSettingsBridge(std::move(bridge));
    auto* settings = LoadDocumentAndFind(ui, "settings.rml", "settings");
    ASSERT_NE(settings, nullptr);
    for (const char* key : {"backend", "ray_tracing", "hdr", "latency"}) {
        const std::string id = std::string("graphics_") + key;
        ASSERT_NE(settings->GetElementById(id), nullptr) << key;
        EXPECT_TRUE(settings->GetElementById(id)->HasAttribute("disabled")) << key;
        EXPECT_NE(settings->GetElementById(id + "_session")->GetInnerRML().find("navailable"),
                  std::string::npos)
            << key;
    }
    auto* upscaler =
        dynamic_cast<Rml::ElementFormControlSelect*>(settings->GetElementById("graphics_upscaler"));
    ASSERT_NE(upscaler, nullptr);
    EXPECT_FALSE(upscaler->HasAttribute("disabled"));
    ASSERT_EQ(upscaler->GetNumOptions(), 3);
    EXPECT_FALSE(upscaler->GetOption(1)->HasAttribute("disabled"));
    EXPECT_TRUE(upscaler->GetOption(2)->HasAttribute("disabled"));
    auto* temporal =
        dynamic_cast<Rml::ElementFormControl*>(settings->GetElementById("graphics_temporal_aa"));
    ASSERT_NE(temporal, nullptr);
    EXPECT_EQ(temporal->GetValue(), "on");
    temporal->SetValue("off");
    temporal->DispatchEvent(Rml::EventId::Change, {});
    ui.Update();
    EXPECT_FALSE(state.Display().effective.values.taau);
    auto* distance = dynamic_cast<Rml::ElementFormControl*>(
        settings->GetElementById("graphics_shadow_distance"));
    ASSERT_NE(distance, nullptr);
    EXPECT_FALSE(distance->HasAttribute("disabled"));
    distance->SetValue("100");
    distance->DispatchEvent(Rml::EventId::Change, {});
    ui.Update();
    EXPECT_DOUBLE_EQ(state.Display().effective.values.shadow_splits_m.back(), 100.0);
    EXPECT_EQ(settings->GetElementById("graphics_shadow_distance_value")->GetInnerRML(), "100");
    auto* background = dynamic_cast<Rml::ElementFormControl*>(
        settings->GetElementById("graphics_live_menu_preview"));
    ASSERT_NE(background, nullptr);
    EXPECT_EQ(background->GetValue(), "on");
    background->SetValue("off");
    background->DispatchEvent(Rml::EventId::Change, {});
    ui.Update();
    EXPECT_FALSE(state.Display().effective.values.live_menu_preview);
    ClickAndUpdate(ui, settings->GetElementById("settings_defaults"));
    EXPECT_TRUE(state.Display().effective.values.taau);
    EXPECT_DOUBLE_EQ(state.Display().effective.values.shadow_splits_m.back(), 250.0);
    EXPECT_TRUE(settings->GetElementById("setting_vsync")->HasAttribute("disabled"));
    EXPECT_TRUE(settings->GetElementById("setting_frame_cap")->HasAttribute("disabled"));
    ui.Shutdown();
}

TEST(UiSmokeTest, BackdropClassesFollowLiveQualityAndNewDocumentsWithoutCompounding) {
    using namespace Luminumbra::Client;
    using luminumbra::core::UiBlurQuality;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ui.SetSavedWorldList(SavedWorldFixture);
    for (const auto quality : {UiBlurQuality::Off,
                               UiBlurQuality::Half,
                               UiBlurQuality::Full,
                               UiBlurQuality::Half,
                               UiBlurQuality::Full}) {
        ui.SetBackdropBlurQuality(quality);
        for (const auto& [path, id] : {std::pair{"main_menu.rml", "main_menu"},
                                       std::pair{"settings.rml", "settings"},
                                       std::pair{"world_selection.rml", "world_selection"},
                                       std::pair{"world_creation.rml", "world_creation"},
                                       std::pair{"pause.rml", "pause"}}) {
            auto* document = LoadDocumentAndFind(ui, path, id);
            ASSERT_NE(document, nullptr);
            EXPECT_EQ(document->IsClassSet("backdrop-off"), quality == UiBlurQuality::Off);
            EXPECT_EQ(document->IsClassSet("backdrop-half"), quality == UiBlurQuality::Half);
            ui.SetBackdropBlurQuality(UiBlurQuality::Full);
            EXPECT_FALSE(document->IsClassSet("backdrop-off"));
            EXPECT_FALSE(document->IsClassSet("backdrop-half"));
            ui.SetBackdropBlurQuality(quality);
        }
    }
    ui.Shutdown();
}

TEST(AudioAcceptanceRecorder, CapturesLiveBackendAndSavedPreferences) {
    using namespace Luminumbra::Client;
    struct Launch {
        bool no_audio;
        bool enable_audio;
    };
    for (const auto launch :
         {Launch{false, false}, Launch{false, true}, Launch{true, false}, Launch{true, true}}) {
        const Luminumbra::TestSupport::ScopedTempFile temporary("audio-runtime-state-", ".json");
        const auto directory = temporary.Path().parent_path();
        ScenarioHarness::RuntimeScenarioConfig config;
        config.artifact_dir = directory;
        config.no_audio = launch.no_audio;
        std::unique_ptr<Luminumbra::Rendering::Camera> camera;
        std::unique_ptr<IAudioManager> audio;
        std::unique_ptr<Rml_UIManager> ui;
        auto settings = luminumbra::core::SystemConfig::FromJsonString(
            R"({"user":{"audio":{"master":0.75,"music":0.5,"sfx":0.25}}})");
        App::RuntimeStateRecorder recorder(config, camera);
        EXPECT_FALSE(recorder.audio_controls_changed());
        recorder.bind_audio_acceptance(audio, settings, ui, launch.enable_audio);
        EXPECT_FALSE(recorder.audio_controls_changed());
        const auto read_evidence = [&] {
            recorder.capture("audio_observed", nullptr, nullptr, nullptr, 0, {});
            std::ifstream input(directory / "last-known-runtime.json");
            nlohmann::json artifact;
            input >> artifact;
            return artifact.at("audio_acceptance");
        };
        EXPECT_EQ(read_evidence()["resolution"]["resolved_mode"], "uninitialized");
        if (launch.no_audio) {
            audio = std::make_unique<NullAudioManager>();
            ASSERT_TRUE(audio->Init());
        } else {
            auto device = std::make_unique<MiniaudioManager>(".");
            ASSERT_TRUE(device->Init([](const ma_engine_config*, ma_engine* engine) {
                auto silent = ma_engine_config_init();
                silent.noDevice = MA_TRUE;
                silent.channels = 2;
                silent.sampleRate = 48000;
                return ma_engine_init(&silent, engine);
            }));
            audio = std::move(device);
        }
        audio->SetMasterVolume(settings.user().audio_master);
        audio->SetMusicVolume(settings.user().audio_music);
        audio->SetSfxVolume(settings.user().audio_sfx);
        const auto evidence = read_evidence();
        EXPECT_EQ(evidence["schema"], "luminumbra.audio_acceptance.v1");
        EXPECT_EQ(evidence["resolution"]["resolved_mode"], launch.no_audio ? "null" : "device");
        EXPECT_EQ(evidence["resolution"]["reason"], launch.no_audio ? "flag" : "default");
        EXPECT_EQ(evidence["backend"]["playback_enabled"], !launch.no_audio);
        EXPECT_EQ(evidence["backend"]["device_started"], false);
        EXPECT_EQ(evidence["saved_volumes"]["loaded"]["master"], 0.75f);
        EXPECT_EQ(evidence["saved_volumes"]["unchanged"], true);
        EXPECT_EQ(evidence["controls"]["observed"], false);
        EXPECT_EQ(evidence["controls_disabled"], nullptr);
        EXPECT_EQ(evidence["telemetry"]["enabled"], false);
        if (launch.no_audio) {
            EXPECT_EQ(evidence["no_audio_precedence"], true);
            EXPECT_EQ(evidence["saved_volumes"]["playback_gains"], nullptr);
        } else {
            EXPECT_EQ(evidence["saved_volumes"]["playback_gains"],
                      evidence["saved_volumes"]["loaded"]);
        }
        settings.user().audio_master = 0.125f;
        const auto changed = read_evidence();
        EXPECT_EQ(changed["saved_volumes"]["unchanged"], false);
        EXPECT_EQ(changed["saved_volumes"]["loaded"]["master"], 0.75f);
        EXPECT_EQ(changed["saved_volumes"]["in_effect"]["master"], 0.125f);
        audio->Shutdown();
        audio.reset();
        EXPECT_EQ(read_evidence()["resolution"]["resolved_mode"], "uninitialized");
    }
}

TEST(UiSmokeTest, DisabledAudioShowsStatusAndPreservesSavedVolumes) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    using namespace Luminumbra::Client;
    std::unique_ptr<IAudioManager> audio_owner = std::make_unique<NullAudioManager>();
    auto& audio = static_cast<NullAudioManager&>(*audio_owner);
    ASSERT_TRUE(audio.Init());
    audio.SetMasterVolume(1.0f);
    auto ui_owner = std::make_unique<Rml_UIManager>(SourceRoot().string() + "/");
    auto& ui = *ui_owner;
    const Luminumbra::TestSupport::ScopedTempFile temporary("audio-controls-state-", ".json");
    ScenarioHarness::RuntimeScenarioConfig config;
    config.artifact_dir = temporary.Path().parent_path();
    config.no_audio = true;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const auto settings_config = luminumbra::core::SystemConfig::Defaults();
    App::RuntimeStateRecorder recorder(config, camera);
    recorder.bind_audio_acceptance(audio_owner, settings_config, ui_owner, false);
    EXPECT_FALSE(recorder.audio_controls_changed());
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), &audio);
    ASSERT_NE(ui.GetContext(), nullptr);
    EXPECT_EQ(ui.AudioControlsState().present, 0u);
    int audio_set_calls = 0;
    int save_calls = 0;
    Luminumbra::Client::SettingsBridge bridge;
    bridge.GetAudioMaster = bridge.GetAudioMusic = bridge.GetAudioSfx =
        bridge.GetAudioAmbient = [] {
            return 1.0f;
        };
    bridge.SetAudioMaster = bridge.SetAudioMusic = bridge.SetAudioSfx =
        bridge.SetAudioAmbient = [&](float) {
            ++audio_set_calls;
        };
    bridge.Save = [&] {
        ++save_calls;
        return true;
    };
    ui.SetSettingsBridge(std::move(bridge));
    auto* menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(menu, nullptr);
    EXPECT_FALSE(recorder.audio_controls_changed());
    ClickAndUpdate(ui, menu->GetElementById("settings_btn"));
    auto* settings = FindDocumentByElementId(ui.GetContext(), "settings");
    ASSERT_NE(settings, nullptr);
    EXPECT_TRUE(recorder.audio_controls_changed());
    for (int frame = 0; frame < 1000; ++frame) {
        EXPECT_FALSE(recorder.audio_controls_changed());
    }
    recorder.capture("audio_controls_observed", nullptr, nullptr, nullptr, 0, {});
    {
        std::ifstream input(config.artifact_dir / "last-known-runtime.json");
        nlohmann::json artifact;
        input >> artifact;
        EXPECT_EQ(artifact["audio_acceptance"]["controls_disabled"], true);
        EXPECT_EQ(artifact["audio_acceptance"]["controls"]["match_playback"], true);
    }
    const auto observed_controls = ui.AudioControlsState();
    EXPECT_EQ(observed_controls.present, 3u);
    EXPECT_EQ(observed_controls.disabled, 3u);
    const auto evidence = Luminumbra::Client::BuildAudioAcceptance(
        {.no_audio = true, .enable_audio = false, .telemetry = false},
        Luminumbra::Client::AudioVolumes{},
        Luminumbra::Client::AudioVolumes{},
        audio.AcceptanceState(),
        observed_controls);
    EXPECT_EQ(evidence["controls"]["observed"], true);
    EXPECT_EQ(evidence["controls"]["match_playback"], true);
    EXPECT_EQ(evidence["controls_disabled"], true);
    auto* status = settings->GetElementById("setting_audio_status");
    ASSERT_NE(status, nullptr);
    EXPECT_NE(status->GetInnerRML().find("Audio playback disabled or unavailable."),
              std::string::npos);
    for (const char* id : {"setting_audio_master",
                           "setting_audio_music",
                           "setting_audio_sfx",
                           "setting_audio_ambient"}) {
        auto* control = dynamic_cast<Rml::ElementFormControl*>(settings->GetElementById(id));
        ASSERT_NE(control, nullptr);
        EXPECT_TRUE(control->HasAttribute("disabled"));
        EXPECT_FLOAT_EQ(std::stof(control->GetValue()), 1.0f);
        // Even a programmatic change or Apply & Save cannot edit a disabled level.
        control->SetValue("0.25");
        Rml::Dictionary parameters;
        control->DispatchEvent(Rml::EventId::Change, parameters);
        ui.Update();
    }
    ClickAndUpdate(ui, settings->GetElementById("apply_settings_btn"));
    EXPECT_EQ(audio_set_calls, 0);
    EXPECT_EQ(save_calls, 1);
    EXPECT_FALSE(audio.IsPlaybackEnabled());
    EXPECT_EQ(audio.RecordedRequestCount(), 0u);
    settings->GetElementById("setting_audio_master")->RemoveAttribute("disabled");
    EXPECT_EQ(ui.AudioControlsState().disabled, 2u);
    settings->GetElementById("setting_audio_music")->SetId("missing_music_control");
    EXPECT_EQ(ui.AudioControlsState().present, 2u);
    settings->GetElementById("setting_audio_sfx")->SetId("missing_sfx_control");
    status->SetId("setting_audio_sfx");
    EXPECT_EQ(ui.AudioControlsState().present, 1u);
    ui.Shutdown();
    EXPECT_FALSE(recorder.audio_controls_changed());
    EXPECT_EQ(ui.AudioControlsState().present, 0u);
    audio.Shutdown();
}

TEST(UiSmokeTest, SoundSettingsFollowTheDeviceWhileOpen) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    struct Audio final : Luminumbra::Client::NullAudioManager {
        std::string reason;
        bool headphones = false;
        std::string OutputUnavailableReason() const override {
            return reason;
        }
        bool HasHeadphoneMode() const override {
            return headphones;
        }
    } audio;
    ASSERT_TRUE(audio.Init());
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), &audio);
    ASSERT_NE(ui.GetContext(), nullptr);

    using Luminumbra::Client::UI::Value;
    float master = 0.5f;
    std::string preset = "stylised_readable";
    bool doppler = false;
    Luminumbra::Client::SettingsBridge bridge;
    bridge.GetAudioMaster = [&] {
        return master;
    };
    bridge.SetAudioMaster = [&](float value) {
        master = value;
    };
    bridge.fields["setting_audio_preset"] = {
        .read = [&](const std::string&) -> Value { return preset; },
        .write = [&](const std::string&,
                     const Value& next) { preset = std::get<std::string>(next); },
        .unavailable = {}};
    bridge.fields["setting_audio_doppler"] = {
        .read = [&](const std::string&) -> Value { return doppler; },
        .write = [&](const std::string&, const Value& next) { doppler = std::get<bool>(next); },
        .unavailable = {}};
    bridge.fields["setting_audio_output"] = {
        .read = [](const std::string&) -> Value { return std::string("speakers"); },
        .write = [](const std::string&, const Value&) {},
        .unavailable = [&](const std::string&) -> std::string {
            return audio.HasHeadphoneMode() ? "" : "No headphone sound";
        }};
    ui.SetSettingsBridge(std::move(bridge));
    auto* menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(menu, nullptr);
    ClickAndUpdate(ui, menu->GetElementById("settings_btn"));
    auto* settings = FindDocumentByElementId(ui.GetContext(), "settings");
    ASSERT_NE(settings, nullptr);
    const auto disabled = [&](const char* id) {
        return settings->GetElementById(id)->HasAttribute("disabled");
    };
    const auto text = [&](const char* id) {
        return std::string(settings->GetElementById(id)->GetInnerRML());
    };
    const auto choose = [&](const char* id, const char* value) {
        auto* control = dynamic_cast<Rml::ElementFormControl*>(settings->GetElementById(id));
        ASSERT_NE(control, nullptr);
        control->SetValue(value);
        Rml::Dictionary parameters;
        control->DispatchEvent(Rml::EventId::Change, parameters);
        ui.Update();
    };
    EXPECT_FALSE(disabled("setting_audio_master"));
    EXPECT_TRUE(disabled("setting_audio_output"));
    EXPECT_EQ(text("setting_audio_output_value"), "No headphone sound");
    choose("setting_audio_preset", "cinematic");
    EXPECT_EQ(preset, "cinematic");
    // Doppler is a setting of its own: it starts off and the page can turn it on.
    EXPECT_FALSE(doppler);
    choose("setting_audio_doppler", "on");
    EXPECT_TRUE(doppler);

    // The device goes away while the screen is open: say why, and take no edits.
    audio.reason = "The audio device was disconnected";
    ui.Update();
    EXPECT_EQ(text("setting_audio_status"), "The audio device was disconnected.");
    EXPECT_EQ(text("setting_audio_master_value"), "The audio device was disconnected");
    EXPECT_TRUE(disabled("setting_audio_master"));
    EXPECT_TRUE(disabled("setting_audio_preset"));
    EXPECT_TRUE(disabled("setting_audio_doppler"));
    EXPECT_EQ(ui.AudioControlsState().disabled, 3u);
    choose("setting_audio_doppler", "off");
    EXPECT_TRUE(doppler); // A disabled control takes no edit.
    choose("setting_audio_preset", "stylised_readable");
    choose("setting_audio_master", "0.1");
    EXPECT_EQ(preset, "cinematic");
    EXPECT_FLOAT_EQ(master, 0.5f);

    // It comes back: the controls work again and show what is in effect.
    audio.reason.clear();
    audio.headphones = true;
    ui.Update();
    EXPECT_EQ(text("setting_audio_status"), "Audio playback enabled.");
    EXPECT_FALSE(disabled("setting_audio_master"));
    EXPECT_FALSE(disabled("setting_audio_output"));
    EXPECT_EQ(text("setting_audio_preset_value"), "");
    auto* shown =
        dynamic_cast<Rml::ElementFormControl*>(settings->GetElementById("setting_audio_preset"));
    ASSERT_NE(shown, nullptr);
    EXPECT_EQ(shown->GetValue(), "cinematic");
    ui.Shutdown();
    audio.Shutdown();
}

// Catches a hand-written mix list on the settings screen drifting from the one list the mixer
// and saved settings use: the screen offers exactly those names, labelled, and starts on the
// default.
TEST(UiSmokeTest, SettingsScreenOffersTheMixPresetsOfTheOneList) {
    namespace presets = luminumbra::core::mix_presets;
    const auto parameters = Luminumbra::Client::App::SettingsParameters();
    const auto it = std::ranges::find_if(
        parameters, [](const auto& p) { return p.id == "setting_audio_preset"; });
    ASSERT_NE(it, parameters.end());
    ASSERT_EQ(it->choices.size(), presets::kList.size());
    ASSERT_EQ(it->choice_labels.size(), presets::kList.size());
    for (std::size_t i = 0; i < presets::kList.size(); ++i) {
        EXPECT_EQ(it->choices[i], presets::kList[i].name);
        EXPECT_EQ(it->choice_labels[i], presets::kList[i].label);
    }
    EXPECT_EQ(std::get<std::string>(it->initial), presets::EntryOf(presets::kDefault).name);
}

// The cinematic redesign's custom widgets are FUNCTIONAL (not just decorative): the vsync
// toggle and window-mode stepper drive the bridge, keybind rows seed from / begin a rebind,
// the create-world preset chips drive the hidden world_type, the customize section expands,
// and worldgen param overrides are collected into the create callback.
TEST(UiSmokeTest, RedesignedControlsAreFunctional) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct Model {
        bool vsync = true;
        std::string window_mode = "borderless";
        int save_count = 0;
    } model;
    std::string last_rebind_action;
    Luminumbra::Client::SettingsBridge sb;
    sb.GetVSync = [&] {
        return model.vsync;
    };
    sb.SetVSync = [&](bool v) {
        model.vsync = v;
    };
    sb.GetWindowMode = [&] {
        return model.window_mode;
    };
    sb.SetWindowMode = [&](const std::string& v) {
        model.window_mode = v;
    };
    sb.GetKeybind = [&](const std::string& action) -> std::string {
        return action == "Jump" ? "Space" : "?";
    };
    sb.BeginRebind = [&](const std::string& action) {
        last_rebind_action = action;
    };
    sb.Save = [&] {
        ++model.save_count;
        return true;
    };
    ui.SetSettingsBridge(std::move(sb));

    std::optional<std::vector<Luminumbra::Client::WorldGenParam>> created_params;
    std::optional<std::string> created_type;
    ui.SetWorldCreationCallback([&](const std::string&,
                                    const std::string&,
                                    const std::string& type,
                                    const std::vector<Luminumbra::Client::WorldGenParam>& params) {
        created_type = type;
        created_params = params;
    });
    ui.SetWorldParamGetter([&](const std::string&, const std::string& path) -> std::string {
        return path == "terrain.base_amplitude" ? std::string("34") : std::string();
    });

    // --- settings: custom widgets drive the bridge ---
    Rml::ElementDocument* settings = LoadDocumentAndFind(ui, "settings.rml", "settings");
    ASSERT_NE(settings, nullptr);

    // vsync toggle: seeded.on from GetVSync (true); a click flips it and drives SetVSync.
    Rml::Element* vsync_toggle = settings->GetElementById("vsync_toggle");
    ASSERT_NE(vsync_toggle, nullptr);
    EXPECT_TRUE(vsync_toggle->IsClassSet("on")) << "vsync toggle seeds.on from GetVSync";
    ClickAndUpdate(ui, vsync_toggle);
    EXPECT_FALSE(model.vsync);
    EXPECT_FALSE(vsync_toggle->IsClassSet("on"));

    // window-mode stepper: value seeded from GetWindowMode; "next" cycles borderless->fullscreen.
    Rml::Element* wm_value = settings->GetElementById("window_mode_value");
    ASSERT_NE(wm_value, nullptr);
    EXPECT_EQ(wm_value->GetInnerRML(), "borderless");
    ClickAndUpdate(ui, settings->GetElementById("window_mode_next"));
    EXPECT_EQ(model.window_mode, "fullscreen");
    EXPECT_EQ(wm_value->GetInnerRML(), "fullscreen");

    // keybind rows: chip seeded from GetKeybind; clicking the row begins a rebind for that action.
    Rml::ElementList kb_rows;
    settings->GetElementsByClassName(kb_rows, "keybind-rebind");
    ASSERT_FALSE(kb_rows.empty());
    Rml::Element* jump_row = nullptr;
    for (auto* r : kb_rows) {
        if (r->GetAttribute<Rml::String>("data-action", "") == "Jump")
            jump_row = r;
    }
    ASSERT_NE(jump_row, nullptr);
    if (auto* chip = settings->GetElementById("kb_Jump")) {
        EXPECT_EQ(chip->GetInnerRML(), "Space");
    }
    ClickAndUpdate(ui, jump_row);
    EXPECT_EQ(last_rebind_action, "Jump");

    // --- world creation: customize + preset chips + param overrides ---
    Rml::ElementDocument* wc = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(wc, nullptr);

    // amplitude slider seeds from the param getter (34), not its authored default.
    Rml::ElementList wgp;
    wc->GetElementsByClassName(wgp, "worldgen-param");
    ASSERT_FALSE(wgp.empty());
    Rml::Element* amp = nullptr;
    for (auto* el : wgp) {
        if (el->GetAttribute<Rml::String>("data-path", "") == "terrain.base_amplitude")
            amp = el;
    }
    ASSERT_NE(amp, nullptr);
    EXPECT_NEAR(std::stof(dynamic_cast<Rml::ElementFormControl*>(amp)->GetValue()), 34.0f, 0.5f)
        << "amplitude must seed from the param getter (34), not its authored default";

    // customize toggle expands the collapsed body.
    Rml::Element* body = wc->GetElementById("customize_body");
    ASSERT_NE(body, nullptr);
    EXPECT_TRUE(body->IsClassSet("collapsed"));
    ClickAndUpdate(ui, wc->GetElementById("customize_toggle"));
    EXPECT_FALSE(body->IsClassSet("collapsed"));

    // a worldgen-param slider live-updates its SIBLING.param-value label
    // as it moves (the flex [label][slider][value] row restructure must keep the
    // change handler — GetParentNode->.param-value — wired). amp is in the
    // default-active terrain pane.
    {
        auto* amp_fc = dynamic_cast<Rml::ElementFormControl*>(amp);
        ASSERT_NE(amp_fc, nullptr);
        amp_fc->SetValue("77");
        Rml::Dictionary change_params;
        amp->DispatchEvent(Rml::EventId::Change, change_params);
        ui.Update();
        Rml::Element* row = amp->GetParentNode();
        ASSERT_NE(row, nullptr);
        Rml::ElementList vals;
        row->GetElementsByClassName(vals, "param-value");
        ASSERT_FALSE(vals.empty()) << "the value label must be a sibling of the slider";
        EXPECT_NEAR(std::stof(vals[0]->GetInnerRML()), 77.0f, 0.5f)
            << "a param slider must live-update its sibling value label";
    }

    // advanced-param TABS — clicking a tab chip activates ONLY its pane.
    {
        Rml::ElementList tabs;
        wc->GetElementsByClassName(tabs, "param-tab");
        ASSERT_GE(tabs.size(), 4u) << "terrain/water/biomes/features tab chips";
        Rml::Element* water_tab = nullptr;
        for (auto* t : tabs)
            if (t->GetAttribute<Rml::String>("data-tab", "") == "water")
                water_tab = t;
        ASSERT_NE(water_tab, nullptr);
        ClickAndUpdate(ui, water_tab);
        EXPECT_TRUE(water_tab->IsClassSet("active"));
        Rml::ElementList panes;
        wc->GetElementsByClassName(panes, "param-pane");
        ASSERT_GE(panes.size(), 4u);
        int active_panes = 0;
        for (auto* p : panes) {
            const bool is_active = p->IsClassSet("active");
            if (is_active)
                ++active_panes;
            EXPECT_EQ(is_active, p->GetAttribute<Rml::String>("data-pane", "") == "water")
                << "only the clicked tab's pane is active";
        }
        EXPECT_EQ(active_panes, 1) << "exactly one advanced pane shows at a time";
        // Restore the terrain pane so the rest of the test reads the default surface.
        Rml::Element* terrain_tab = nullptr;
        for (auto* t : tabs)
            if (t->GetAttribute<Rml::String>("data-tab", "") == "terrain")
                terrain_tab = t;
        ASSERT_NE(terrain_tab, nullptr);
        ClickAndUpdate(ui, terrain_tab);
        EXPECT_TRUE(terrain_tab->IsClassSet("active"));
    }

    // preset chip drives the hidden world_type select.
    Rml::ElementList chips;
    wc->GetElementsByClassName(chips, "preset-chip");
    Rml::Element* mons = nullptr;
    for (auto* c : chips) {
        if (c->GetAttribute<Rml::String>("data-preset", "") == "mountains")
            mons = c;
    }
    ASSERT_NE(mons, nullptr);
    ClickAndUpdate(ui, mons);
    EXPECT_TRUE(mons->IsClassSet("selected"));
    auto* type_sel = dynamic_cast<Rml::ElementFormControl*>(wc->GetElementById("world_type"));
    ASSERT_NE(type_sel, nullptr);
    EXPECT_EQ(std::string(type_sel->GetValue()), "mountains");

    // override a param then create -> the override reaches the create callback.
    dynamic_cast<Rml::ElementFormControl*>(amp)->SetValue("123");
    ClickAndUpdate(ui, wc->GetElementById("create_btn"));
    ASSERT_TRUE(created_params.has_value());
    ASSERT_TRUE(created_type.has_value());
    if (!created_params.has_value() || !created_type.has_value())
        return;
    EXPECT_EQ(*created_type, "mountains");
    bool found = false;
    for (const auto& p : *created_params) {
        // Range inputs report formatted floats (e.g. "123.000000"); compare numerically.
        if (p.path == "terrain.base_amplitude" && std::abs(std::stof(p.value) - 123.0f) < 0.5f)
            found = true;
    }
    EXPECT_TRUE(found) << "worldgen param override must reach the create callback";

    ui.Shutdown();
}

TEST(UiSmokeTest, CreateThenBackInOneEventPumpCancelsBeforeOpeningWorld) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::Client::WorldEntry<std::string> entry;
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);
    ui.SetNavigationAwayCallback([&] { entry.cancel_input(true); });
    ui.SetWorldCreationCallback([&](const std::string& name,
                                    const std::string&,
                                    const std::string&,
                                    const std::vector<Luminumbra::Client::WorldGenParam>&) {
        EXPECT_TRUE(entry.request(name));
    });
    auto* document = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(document, nullptr);
    auto* create = document->GetElementById("create_btn");
    auto* back = document->GetElementById("back_btn");
    ASSERT_NE(create, nullptr);
    ASSERT_NE(back, nullptr);
    // No host advance or UI update between these two events.
    create->Click();
    ASSERT_EQ(entry.state(), Luminumbra::Client::WorldEntryState::Requested);
    back->Click();
    unsigned stages = 0;
    unsigned opens = 0;
    unsigned drains = 0;
    entry.loading_painted();
    for (std::size_t frame = 0;
         frame <= static_cast<std::size_t>(Luminumbra::Client::WorldEntryStage::Count);
         ++frame) {
        entry.advance(
            [&](Luminumbra::Client::WorldEntryStage stage, const std::string&) {
                ++stages;
                if (stage == Luminumbra::Client::WorldEntryStage::OpenWorld)
                    ++opens;
                return Luminumbra::Client::WorldEntryResult::Complete;
            },
            [&] {
                ++drains;
                return Luminumbra::Client::WorldEntryResult::Complete;
            });
    }
    EXPECT_EQ(entry.state(), Luminumbra::Client::WorldEntryState::Cancelled);
    EXPECT_EQ(stages, 0u);
    EXPECT_EQ(opens, 0u);
    EXPECT_EQ(drains, 1u);
    ui.Update();
    EXPECT_NE(FindDocumentByElementId(ui.GetContext(), "main_menu"), nullptr);
    ui.Shutdown();
}

// Save-as-named-preset: create-world lists saved user presets as selectable chips, and the
// "save preset" control hands the current config (name + base + params) to the saver.
TEST(UiSmokeTest, SaveAndListUserPresetsAreFunctional) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    struct Saved {
        std::string name;
        std::string base;
        std::vector<Luminumbra::Client::WorldGenParam> params;
    };
    std::optional<Saved> saved;
    ui.SetWorldPresetSaver([&](const std::string& name,
                               const std::string& base,
                               const std::vector<Luminumbra::Client::WorldGenParam>& p,
                               bool overwrite_confirmed) -> std::string {
        EXPECT_FALSE(overwrite_confirmed);
        saved = Saved{name, base, p};
        return "user_test_type";
    });
    ui.SetWorldPresetList([&]() -> std::vector<std::pair<std::string, std::string>> {
        return {{"My Canyon", "user_my_canyon"}};
    });
    ui.SetWorldParamGetter([&](const std::string&, const std::string&) { return std::string(); });

    Rml::ElementDocument* wc = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(wc, nullptr);

    // The saved user preset was injected as a chip.
    Rml::Element* row = wc->GetElementById("user_presets_row");
    ASSERT_NE(row, nullptr);
    ASSERT_EQ(row->GetNumChildren(), 1) << "one saved user preset chip expected";
    Rml::Element* user_chip = row->GetChild(0);
    ASSERT_NE(user_chip, nullptr);
    EXPECT_EQ(user_chip->GetAttribute<Rml::String>("data-preset", ""), "user_my_canyon");

    // Save the current config under a name -> the saver receives name + base + the param set.
    Rml::ElementList controls;
    wc->GetElementsByClassName(controls, "worldgen-param");
    ASSERT_GT(controls.size(), 20u);
    for (auto* element : controls) {
        if (element->GetAttribute<Rml::String>("data-path", "") == "terrain.base_amplitude") {
            auto* slider = dynamic_cast<Rml::ElementFormControl*>(element);
            ASSERT_NE(slider, nullptr);
            slider->SetValue("123");
        }
    }
    SetControlValue(wc, "save_preset_name", "Test Type");
    ClickAndUpdate(ui, wc->GetElementById("save_preset_btn"));
    ASSERT_TRUE(saved.has_value());
    if (!saved.has_value())
        return;
    EXPECT_EQ(saved->name, "Test Type");
    EXPECT_EQ(saved->base, "default");
    ASSERT_EQ(saved->params.size(), 7u);
    for (std::size_t i = 0; i < 6u; ++i)
        EXPECT_EQ(saved->params[i].type, "knob");
    EXPECT_EQ(saved->params.back().path, "terrain.base_amplitude");
    EXPECT_FLOAT_EQ(std::stof(saved->params.back().value), 123.f);

    // Selecting the injected user chip drives the hidden world_type to its id.
    ClickAndUpdate(ui, row->GetChild(0));
    EXPECT_TRUE(row->GetChild(0)->IsClassSet("selected"));
    auto* type_sel = dynamic_cast<Rml::ElementFormControl*>(wc->GetElementById("world_type"));
    ASSERT_NE(type_sel, nullptr);
    EXPECT_EQ(std::string(type_sel->GetValue()), "user_my_canyon");

    ui.Shutdown();
}

//  pause menu (pause.rml) routes resume/quit back through the PauseActionCallback with
// the right action string, and its settings button navigates. Drives the real manager.
TEST(UiSmokeTest, PauseMenuActionsAndNavigationAreFunctional) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    std::vector<std::string> pause_actions;
    ui.SetPauseActionCallback([&](const std::string& act) { pause_actions.push_back(act); });

    Rml::ElementDocument* pause = LoadDocumentAndFind(ui, "pause.rml", "pause");
    ASSERT_NE(pause, nullptr);

    // resume_btn -> "resume".
    ClickAndUpdate(ui, pause->GetElementById("resume_btn"));
    ASSERT_FALSE(pause_actions.empty());
    EXPECT_EQ(pause_actions.back(), "resume") << "resume_btn must route \"resume\"";

    // quit_menu_btn -> "quit".
    ClickAndUpdate(ui, pause->GetElementById("quit_menu_btn"));
    ASSERT_GE(pause_actions.size(), 2u);
    EXPECT_EQ(pause_actions.back(), "quit") << "quit_menu_btn must route \"quit\"";

    // settings_btn navigates to settings.rml.
    ClickAndUpdate(ui, pause->GetElementById("settings_btn"));
    EXPECT_NE(FindDocumentByElementId(ui.GetContext(), "settings"), nullptr)
        << "pause settings_btn must navigate to settings.rml";

    ui.Shutdown();
}

namespace {

class UiHotReloadTest : public testing::TestWithParam<const char*> {
protected:
    void SetUp() override {
        ASSERT_TRUE(m_context.ready()) << m_context.error();
        fs::create_directories(Root() / "data/ui");
        fs::create_directories(Root() / "data/fonts/Lora");
        for (const auto* name :
             {"Lora-VariableFont_wght.ttf", "Lora-Italic-VariableFont_wght.ttf"}) {
            fs::copy_file(SourceRoot() / "data/fonts/Lora" / name,
                          Root() / "data/fonts/Lora" / name);
        }
        m_ui = std::make_unique<Luminumbra::Client::Rml_UIManager>(
            Luminumbra::Filesystem::GenericUtf8PathString(Root()) + "/");
        m_ui->Init(m_context.window(), nullptr);
        ASSERT_NE(m_ui->GetContext(), nullptr);
    }

    void TearDown() override {
        if (m_ui) {
            m_ui->Shutdown();
        }
    }

    fs::path Root() const {
        return m_temporary.Path().parent_path();
    }

    void WriteDocument(const std::string& contents) const {
        std::ofstream output(Root() / "data/ui/reload.rml", std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output);
        output << contents;
        output.close();
        ASSERT_TRUE(output);
    }

    Luminumbra::Client::Rml_UIManager& Ui() {
        return *m_ui;
    }

private:
    Luminumbra::TestSupport::ScopedTempFile m_temporary{"ui-reload-", ".rml"};
    HiddenGlContext m_context;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> m_ui;
};

TEST_P(UiHotReloadTest, FailedReplacementRemainsUsableAndRepairReplacesOnce) {
    auto& ui = Ui();
    const int initial_documents = ui.GetContext()->GetNumDocuments();
    const auto initial_generation = ui.document_generation();
    ui.ReloadActiveDocument();
    EXPECT_EQ(ui.document_generation(), initial_generation);
    EXPECT_EQ(ui.GetContext()->GetNumDocuments(), initial_documents);

    ASSERT_NO_FATAL_FAILURE(WriteDocument(R"(
        <rml><head><title>Reload</title></head><body id="pause">
        <button id="resume_btn">resume</button></body></rml>)"));
    int callbacks = 0;
    ui.SetPauseActionCallback([&](const std::string& action) {
        EXPECT_EQ(action, "resume");
        ++callbacks;
    });
    Luminumbra::Client::Debug::WidgetDef screen;
    screen.id = "reload.rml";
    screen.presentation = Luminumbra::Client::Debug::Presentation::Screen;
    ASSERT_TRUE(ui.Screens().Register(std::move(screen)));
    auto* original = LoadDocumentAndFind(ui, "reload.rml", "pause");
    ASSERT_NE(original, nullptr);
    original->SetAttribute("data-retained", "edited");
    const int loaded_documents = ui.GetContext()->GetNumDocuments();
    EXPECT_EQ(loaded_documents, initial_documents + 1);
    const auto loaded_generation = ui.document_generation();
    EXPECT_EQ(loaded_generation, initial_generation + 1);

    if (const auto* malformed = GetParam()) {
        ASSERT_NO_FATAL_FAILURE(WriteDocument(malformed));
    } else {
        ASSERT_TRUE(fs::remove(Root() / "data/ui/reload.rml"));
    }
    for (int attempt = 1; attempt <= 2; ++attempt) {
        ui.ReloadActiveDocument();
        ui.Update();
        auto* retained = FindDocumentByElementId(ui.GetContext(), "pause");
        ASSERT_EQ(retained, original);
        EXPECT_TRUE(retained->IsVisible());
        EXPECT_EQ(retained->GetAttribute<Rml::String>("data-retained", ""), "edited");
        EXPECT_EQ(ui.GetContext()->GetNumDocuments(), loaded_documents);
        EXPECT_EQ(ui.document_generation(), loaded_generation);
        ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, retained->GetElementById("resume_btn")));
        EXPECT_EQ(callbacks, attempt);
    }

    ASSERT_NO_FATAL_FAILURE(WriteDocument(R"(
        <rml><head><title>Repaired</title></head><body id="pause" data-repaired="true">
        <button id="resume_btn">repaired resume</button></body></rml>)"));
    ui.ReloadActiveDocument();
    auto* repaired = FindDocumentByElementId(ui.GetContext(), "pause");
    ASSERT_NE(repaired, nullptr);
    EXPECT_NE(repaired, original);
    ui.Update();
    EXPECT_TRUE(repaired->IsVisible());
    EXPECT_TRUE(repaired->HasAttribute("data-repaired"));
    EXPECT_FALSE(repaired->HasAttribute("data-retained"));
    EXPECT_EQ(ui.GetContext()->GetNumDocuments(), loaded_documents);
    EXPECT_EQ(ui.document_generation(), loaded_generation + 1);
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, repaired->GetElementById("resume_btn")));
    EXPECT_EQ(callbacks, 3);

    // Ordinary navigation to the same path still leaves the adopted document alone.
    ui.RequestLoadDocument("reload.rml");
    ui.Update();
    EXPECT_EQ(FindDocumentByElementId(ui.GetContext(), "pause"), repaired);
    EXPECT_EQ(ui.document_generation(), loaded_generation + 1);
    // Another explicit reload replaces it exactly once and binds one callback.
    ui.ReloadActiveDocument();
    ui.Update();
    repaired = FindDocumentByElementId(ui.GetContext(), "pause");
    ASSERT_NE(repaired, nullptr);
    EXPECT_EQ(ui.GetContext()->GetNumDocuments(), loaded_documents);
    EXPECT_EQ(ui.document_generation(), loaded_generation + 2);
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, repaired->GetElementById("resume_btn")));
    EXPECT_EQ(callbacks, 4);

    ui.RequestLoadDocument("missing.rml");
    ui.Update();
    ASSERT_EQ(FindDocumentByElementId(ui.GetContext(), "pause"), repaired);
    EXPECT_EQ(ui.document_generation(), loaded_generation + 2);
    ASSERT_NO_FATAL_FAILURE(ClickAndUpdate(ui, repaired->GetElementById("resume_btn")));
    EXPECT_EQ(callbacks, 5);
}

INSTANTIATE_TEST_SUITE_P(
    MissingEmptyAndTruncated,
    UiHotReloadTest,
    testing::Values(nullptr, "", "<rml><head></head><body id=\"pause\"><button id=\"resume_btn\""));

} // namespace

//  world-select load button must NOT fire the load callback with no selection, and the
// active document hot-reloads via ReloadActiveDocument.
TEST(UiSmokeTest, WorldSelectEmptyGuardAndHotReload) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    int load_calls = 0;
    ui.SetLoadWorldCallback([&](const std::string&) { ++load_calls; });
    ui.SetSavedWorldList(SavedWorldFixture);

    Rml::ElementDocument* ws = LoadDocumentAndFind(ui, "world_selection.rml", "world_selection");
    ASSERT_NE(ws, nullptr);

    // Establish a selection so reload must clear both DOM and manager state.
    Rml::Element* selected_before_reload = FirstWorldListItem(ws);
    ASSERT_NE(selected_before_reload, nullptr);
    EXPECT_NE(
        selected_before_reload->GetInnerRML().find("payloads unverified; checked when opened"),
        Rml::String::npos);
    ClickAndUpdate(ui, selected_before_reload);
    EXPECT_TRUE(selected_before_reload->IsClassSet("selected"));
    // The manager tracks selection internally; reloading the doc resets it to empty.
    ui.SetSavedWorldList([] {
        auto catalog = SavedWorldFixture();
        catalog.worlds.front().payloads_verified = true;
        return catalog;
    });
    ui.ReloadActiveDocument();
    ui.Update();
    AwaitWorldCatalog(ui);
    ws = FindDocumentByElementId(ui.GetContext(), "world_selection");
    ASSERT_NE(ws, nullptr) << "ReloadActiveDocument must re-load the world-selection screen";

    // With nothing selected, clicking load must be a guarded no-op (no callback).
    Rml::Element* load_btn = ws->GetElementById("load_selected_btn");
    ASSERT_NE(load_btn, nullptr);
    ClickAndUpdate(ui, load_btn);
    EXPECT_EQ(load_calls, 0) << "load_selected_btn must not fire the callback with no selection";

    // Selecting an item then loading DOES fire (proves the guard, not a dead button).
    Rml::Element* first = FirstWorldListItem(ws);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->GetInnerRML().find("payloads unverified"), Rml::String::npos);
    ClickAndUpdate(ui, first);
    ClickAndUpdate(ui, ws->GetElementById("load_selected_btn"));
    EXPECT_EQ(load_calls, 1) << "load fires once a world is selected";

    ui.Shutdown();
}

//  every <img src> authored in the shipped screens must resolve to an
// existing TGA on disk (RmlUi images are TGA-only; a typo'd thumb path renders nothing).
TEST(WorldgenOverrideTest, MenuImageSourcesResolveToExistingTga) {
    const fs::path root = SourceRoot();
    const std::regex img_regex(R"(<img[^>]*src\s*=\s*\"([^\"]+)\")", std::regex::icase);
    int checked = 0;
    for (const char* doc : {"world_selection.rml",
                            "world_creation.rml",
                            "main_menu.rml",
                            "pause.rml",
                            "settings.rml",
                            "hud.rml"}) {
        const std::string rml = ReadTextFile(root / "data/ui" / doc);
        ASSERT_FALSE(rml.empty()) << doc;
        for (std::sregex_iterator it(rml.begin(), rml.end(), img_regex), end; it != end; ++it) {
            const std::string src = (*it)[1].str();
            if (src.starts_with("glyph-") || src.starts_with("film-")) {
                using namespace Luminumbra::Client::UiTexture;
                const auto image = Mask(src);
                EXPECT_FALSE(image.pixels.empty()) << src;
                EXPECT_EQ(image.pixels.size(), RgbaByteCount(image.width, image.height));
                ++checked;
                continue;
            }
            const fs::path resolved = root / "data/ui" / src;
            EXPECT_TRUE(fs::exists(resolved)) << doc << " <img src> does not resolve: " << src;
            EXPECT_EQ(fs::path(src).extension(), ".tga") << "RmlUi images must be TGA: " << src;
            ++checked;
        }
    }
    EXPECT_GE(checked, 4) << "expected several authored images across the screens";
}

//  user-preset MANAGEMENT — delete, rename, and the overwrite-collision confirm. The
// saver silently overwrites on slug collision, so the UI must gate it behind a confirm modal.
TEST(UiSmokeTest, UserPresetDeleteRenameAndOverwriteConfirmAreFunctional) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    // In-memory preset store the bridges operate on (display name -> world-type id).
    std::vector<std::pair<std::string, std::string>> store = {{"My Canyon", "user_my_canyon"}};
    auto slug = [](const std::string& name) {
        std::string s;
        for (char ch : name) {
            if (std::isalnum(static_cast<unsigned char>(ch)))
                s += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            else if ((ch == ' ' || ch == '-' || ch == '_') && !s.empty() && s.back() != '_')
                s += '_';
        }
        while (!s.empty() && s.back() == '_')
            s.pop_back();
        return s.empty() ? std::string("preset") : s.substr(0, 32);
    };

    int save_count = 0;
    std::string last_saved_name;
    ui.SetWorldParamGetter([&](const std::string&, const std::string&) { return std::string(); });
    ui.SetWorldPresetList([&]() { return store; });
    ui.SetWorldPresetSaver([&](const std::string& name,
                               const std::string&,
                               const std::vector<Luminumbra::Client::WorldGenParam>&,
                               bool overwrite_confirmed) -> std::string {
        const std::string type = "user_" + slug(name);
        // overwrite-or-insert by id (mirrors the on-disk saver).
        for (auto& e : store)
            if (e.second == type) {
                EXPECT_TRUE(overwrite_confirmed);
                e.first = name;
                ++save_count;
                last_saved_name = name;
                return type;
            }
        EXPECT_FALSE(overwrite_confirmed);
        store.emplace_back(name, type);
        ++save_count;
        last_saved_name = name;
        return type;
    });
    ui.SetWorldPresetExists([&](const std::string& name) -> bool {
        const std::string type = "user_" + slug(name);
        for (const auto& e : store)
            if (e.second == type)
                return true;
        return false;
    });
    ui.SetWorldPresetDeleter([&](const std::string& worldType) -> bool {
        for (auto it = store.begin(); it != store.end(); ++it) {
            if (it->second == worldType) {
                store.erase(it);
                return true;
            }
        }
        return false;
    });
    ui.SetWorldPresetRenamer(
        [&](const std::string& worldType, const std::string& newName) -> std::string {
            const std::string newType = "user_" + slug(newName);
            for (auto& e : store)
                if (e.second == worldType) {
                    e.first = newName;
                    e.second = newType;
                    return newType;
                }
            return "";
        });

    Rml::ElementDocument* wc = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(wc, nullptr);

    Rml::Element* row = wc->GetElementById("user_presets_row");
    ASSERT_NE(row, nullptr);
    ASSERT_EQ(row->GetNumChildren(), 1) << "one seeded user preset chip";

    // --- OVERWRITE-COLLISION CONFIRM ---
    // Saving under the existing "My Canyon" name must NOT save immediately — it shows the modal.
    SetControlValue(wc, "save_preset_name", "My Canyon");
    ClickAndUpdate(ui, wc->GetElementById("save_preset_btn"));
    EXPECT_EQ(save_count, 0) << "a colliding name must not silently overwrite";
    Rml::Element* ow_modal = wc->GetElementById("preset_overwrite_modal");
    ASSERT_NE(ow_modal, nullptr);
    EXPECT_FALSE(ow_modal->IsClassSet("hidden"))
        << "overwrite-confirm modal must be shown on collision";

    // Cancel dismisses without saving.
    ClickAndUpdate(ui, wc->GetElementById("cancel_overwrite_btn"));
    EXPECT_TRUE(ow_modal->IsClassSet("hidden"));
    EXPECT_EQ(save_count, 0);

    // Re-trigger and CONFIRM -> the save proceeds (the overwrite the user opted into).
    ClickAndUpdate(ui, wc->GetElementById("save_preset_btn"));
    EXPECT_FALSE(ow_modal->IsClassSet("hidden"));
    SetControlValue(wc, "save_preset_name", "Unconfirmed name");
    ClickAndUpdate(ui, wc->GetElementById("confirm_overwrite_btn"));
    EXPECT_EQ(last_saved_name, "My Canyon");
    EXPECT_TRUE(ow_modal->IsClassSet("hidden"));
    EXPECT_EQ(save_count, 1) << "confirming overwrite must commit the save";
    EXPECT_EQ(store.size(), 1u) << "overwriting must not add a second preset";

    // A NON-colliding name saves directly (no modal).
    SetControlValue(wc, "save_preset_name", "Fresh Vista");
    ClickAndUpdate(ui, wc->GetElementById("save_preset_btn"));
    EXPECT_TRUE(ow_modal->IsClassSet("hidden")) << "a non-colliding name must not show the modal";
    EXPECT_EQ(save_count, 2);
    EXPECT_EQ(store.size(), 2u);

    // --- RENAME ---
    // Select the user preset, type a new name, rename.
    wc = FindDocumentByElementId(ui.GetContext(), "world_creation");
    ASSERT_NE(wc, nullptr);
    row = wc->GetElementById("user_presets_row");
    ASSERT_NE(row, nullptr);
    ASSERT_GE(row->GetNumChildren(), 1);
    // Select the "My Canyon" chip.
    Rml::Element* canyon_chip = nullptr;
    for (int i = 0; i < row->GetNumChildren(); ++i) {
        if (row->GetChild(i)->GetAttribute<Rml::String>("data-preset", "") == "user_my_canyon")
            canyon_chip = row->GetChild(i);
    }
    ASSERT_NE(canyon_chip, nullptr);
    ClickAndUpdate(ui, canyon_chip);
    auto* type_sel = dynamic_cast<Rml::ElementFormControl*>(wc->GetElementById("world_type"));
    ASSERT_NE(type_sel, nullptr);
    EXPECT_EQ(std::string(type_sel->GetValue()), "user_my_canyon");
    SetControlValue(wc, "save_preset_name", "Grand Gorge");
    ClickAndUpdate(ui, wc->GetElementById("rename_preset_btn"));
    bool found_renamed = false;
    for (const auto& e : store)
        if (e.first == "Grand Gorge" && e.second == "user_grand_gorge")
            found_renamed = true;
    EXPECT_TRUE(found_renamed) << "rename must update the saved preset's name + id";
    for (const auto& e : store)
        EXPECT_NE(e.second, "user_my_canyon") << "old id must be gone after rename";

    // --- DELETE ---
    wc = FindDocumentByElementId(ui.GetContext(), "world_creation");
    ASSERT_NE(wc, nullptr);
    row = wc->GetElementById("user_presets_row");
    ASSERT_NE(row, nullptr);
    const std::size_t before_delete = store.size();
    // Click a chip's delete affordance -> the delete-confirm modal appears with the pending id.
    Rml::Element* del_ctrl = wc->GetElementById("del_user_grand_gorge");
    ASSERT_NE(del_ctrl, nullptr) << "each user chip has a delete affordance";
    ClickAndUpdate(ui, del_ctrl);
    Rml::Element* del_modal = wc->GetElementById("preset_delete_modal");
    ASSERT_NE(del_modal, nullptr);
    EXPECT_FALSE(del_modal->IsClassSet("hidden")) << "delete must require a confirm";
    EXPECT_EQ(del_modal->GetAttribute<Rml::String>("data-pending", ""), "user_grand_gorge");
    // Cancel keeps it.
    ClickAndUpdate(ui, wc->GetElementById("cancel_delete_preset_btn"));
    EXPECT_TRUE(del_modal->IsClassSet("hidden"));
    EXPECT_EQ(store.size(), before_delete);
    // Confirm deletes.
    ClickAndUpdate(ui, del_ctrl);
    ClickAndUpdate(ui, wc->GetElementById("confirm_delete_preset_btn"));
    EXPECT_EQ(store.size(), before_delete - 1) << "confirming delete removes the preset";
    for (const auto& e : store)
        EXPECT_NE(e.second, "user_grand_gorge");

    ui.Shutdown();
}

namespace {

void ExpectLiteralRmlText(Rml::Element* element, const std::string& expected) {
    ASSERT_NE(element, nullptr);
    for (const auto* tag : {"b", "i"}) {
        Rml::ElementList markup;
        element->GetElementsByTagName(markup, tag);
        EXPECT_TRUE(markup.empty()) << tag;
    }
    auto* text = dynamic_cast<Rml::ElementText*>(element->GetChild(0));
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText(), expected);
}

} // namespace

TEST(UiSmokeTest, UserPresetNamesRemainLiteralInChipsAndConfirmationLabels) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::Client::Rml_UIManager ui(SourceRoot().string() + "/");
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    const std::vector<std::pair<std::string, std::string>> store = {
        {"<b>Mountain</b>", "user_mountain"}, {"A & B <i>x</i>", "user_ampersand"}};
    ui.SetWorldPresetList([&] { return store; });
    int saves = 0;
    ui.SetWorldPresetSaver([&](const std::string&,
                               const std::string&,
                               const std::vector<Luminumbra::Client::WorldGenParam>&,
                               bool) {
        ++saves;
        return std::string("user_mountain");
    });
    ui.SetWorldPresetExists([&](const std::string& name) {
        return std::any_of(
            store.begin(), store.end(), [&](const auto& preset) { return preset.first == name; });
    });

    auto* document = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(document, nullptr);
    auto* row = document->GetElementById("user_presets_row");
    ASSERT_NE(row, nullptr);
    ASSERT_EQ(row->GetNumChildren(), static_cast<int>(store.size()));
    for (const auto* tag : {"b", "i"}) {
        Rml::ElementList markup;
        row->GetElementsByTagName(markup, tag);
        EXPECT_TRUE(markup.empty()) << tag;
    }

    int index = 0;
    for (const auto& [name, type] : store) {
        SCOPED_TRACE(name);
        auto* chip = row->GetChild(index++);
        ASSERT_NE(chip, nullptr);
        EXPECT_TRUE(chip->IsClassSet("user-preset-chip"));
        EXPECT_EQ(chip->GetAttribute<Rml::String>("data-preset", ""), type);
        ExpectLiteralRmlText(chip, name);
        auto* delete_control = chip->GetElementById("del_" + type);
        ASSERT_NE(delete_control, nullptr);
        EXPECT_EQ(delete_control->GetParentNode(), chip);
        EXPECT_TRUE(delete_control->IsClassSet("preset-delete"));
        ClickAndUpdate(ui, delete_control);
        auto* modal = document->GetElementById("preset_delete_modal");
        ASSERT_NE(modal, nullptr);
        EXPECT_FALSE(modal->IsClassSet("hidden"));
        ExpectLiteralRmlText(document->GetElementById("preset_delete_name"), name);
        ClickAndUpdate(ui, document->GetElementById("cancel_delete_preset_btn"));
        EXPECT_TRUE(modal->IsClassSet("hidden"));

        SetControlValue(document, "save_preset_name", name);
        ClickAndUpdate(ui, document->GetElementById("save_preset_btn"));
        auto* overwrite = document->GetElementById("preset_overwrite_modal");
        ASSERT_NE(overwrite, nullptr);
        EXPECT_FALSE(overwrite->IsClassSet("hidden"));
        ExpectLiteralRmlText(document->GetElementById("preset_overwrite_name"), name);
        EXPECT_EQ(saves, 0);
        ClickAndUpdate(ui, document->GetElementById("cancel_overwrite_btn"));
    }
    ui.Shutdown();
}

// token-based Subscribe/Unsubscribe on Property<T> (no GL needed).
TEST(UiSmokeTest, PropertyTokenUnsubscribeStopsCallbacks) {
    using Luminumbra::Client::UI::Property;
    using Luminumbra::Client::UI::ScopedSubscription;
    using Luminumbra::Client::UI::SubscriptionToken;

    Property<int> property(0);
    int first_calls = 0;
    int second_calls = 0;

    const SubscriptionToken first =
        property.Subscribe([&](const int&, const int&) { ++first_calls; });
    const SubscriptionToken second =
        property.Subscribe([&](const int&, const int&) { ++second_calls; });
    EXPECT_NE(first, second);
    EXPECT_EQ(property.SubscriberCount(), 2u);

    property.Set(1);
    EXPECT_EQ(first_calls, 1);
    EXPECT_EQ(second_calls, 1);

    EXPECT_TRUE(property.Unsubscribe(first));
    EXPECT_FALSE(property.Unsubscribe(first)) << "double unsubscribe must be a safe no-op";
    EXPECT_EQ(property.SubscriberCount(), 1u);

    property.Set(2);
    EXPECT_EQ(first_calls, 1) << "unsubscribed callback must not fire";
    EXPECT_EQ(second_calls, 2);

    // RAII handle unsubscribes when it goes out of scope.
    {
        ScopedSubscription scoped(property, second);
        EXPECT_TRUE(scoped.Active());
    }
    EXPECT_EQ(property.SubscriberCount(), 0u);
    property.Set(3);
    EXPECT_EQ(second_calls, 2);
}

// destroy-then-mutate regression — a destroyed UIComponent must not
// be reachable from later Property::Set calls (use-after-free guard).
TEST(UiSmokeTest, DestroyedComponentReceivesNoPropertyMutations) {
    using Luminumbra::Client::UI::Property;
    using Luminumbra::Client::UI::UIComponent;

    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    Rml::ElementDocument* main_menu = LoadDocumentAndFind(ui, "main_menu.rml", "main_menu");
    ASSERT_NE(main_menu, nullptr);
    Rml::Element* notification_text = main_menu->GetElementById("notification_text");
    ASSERT_NE(notification_text, nullptr);

    Property<std::string> text_property(std::string("bound-initial"));
    int callback_fires = 0;
    const auto counter_token =
        text_property.Subscribe([&](const std::string&, const std::string&) { ++callback_fires; });

    {
        auto component = std::make_unique<UIComponent>("notification_text");
        component->Initialize(main_menu);
        ASSERT_TRUE(component->IsValid());

        component->BindText(text_property);
        EXPECT_EQ(text_property.SubscriberCount(), 2u) << "counter + component binding";
        EXPECT_EQ(notification_text->GetInnerRML(), "bound-initial");

        // Callback fires while the component is alive.
        text_property.Set("before-destroy");
        EXPECT_EQ(callback_fires, 1);
        EXPECT_EQ(notification_text->GetInnerRML(), "before-destroy");

        // Destruction alone (no explicit Destroy call) must unsubscribe.
        component.reset();
    }
    EXPECT_EQ(text_property.SubscriberCount(), 1u)
        << "component binding must be gone after destruction";

    // Mutating after destroy must not crash and must not touch the element
    // through the dead component's binding.
    text_property.Set("after-destroy");
    EXPECT_EQ(callback_fires, 2);
    EXPECT_EQ(notification_text->GetInnerRML(), "before-destroy");

    // Callback count returns to zero once the remaining subscriber leaves.
    EXPECT_TRUE(text_property.Unsubscribe(counter_token));
    EXPECT_EQ(text_property.SubscriberCount(), 0u);
    text_property.Set("nobody-listens");
    EXPECT_EQ(callback_fires, 2);

    ui.Shutdown();
}

// BuildCustomPreset is the merge below the create callback (no GL): it must apply ONLY the
// overrides that differ from the base, leave the rest byte-identical, and special-case the
// biomes toggle (which has no flag — it maps to biomes.table). This is the unit that the e2e
// can only observe up to the callback boundary.
TEST(WorldgenOverrideTest, BuildCustomPresetAppliesOnlyRealDeltas) {
    using Luminumbra::Client::BuildCustomPreset;
    using P = Luminumbra::Client::WorldGenParam;

    nlohmann::json base = {
        {"generation_params",
         {
             {"terrain", {{"base_amplitude", 34.0}, {"octaves", 5}}},
             {"features", {{"caves_enabled", true}}},
             {"biomes", {{"table", "common/biomes.json"}}},
         }},
    };

    // amplitude unchanged (34), octaves 5->8, caves on->off, biomes on->off (clears table).
    std::vector<P> params = {
        {"terrain.base_amplitude", "34.000000", "float"},
        {"terrain.octaves", "8.000000", "int"},
        {"features.caves_enabled", "false", "bool"},
        {"biomes.enabled", "false", "bool"},
    };
    auto r = BuildCustomPreset(base, params);
    EXPECT_TRUE(r.changed);
    EXPECT_EQ(r.applied, 3) << "the unchanged amplitude must not count as an override";
    EXPECT_DOUBLE_EQ(r.json["generation_params"]["terrain"]["base_amplitude"].get<double>(), 34.0);
    EXPECT_EQ(r.json["generation_params"]["terrain"]["octaves"].get<int>(), 8);
    EXPECT_EQ(r.json["generation_params"]["features"]["caves_enabled"].get<bool>(), false);
    EXPECT_EQ(r.json["generation_params"]["biomes"]["table"].get<std::string>(), "");

    // Nothing actually different from the base -> no customization at all.
    std::vector<P> noop = {
        {"terrain.base_amplitude", "34.0", "float"},
        {"terrain.octaves", "5", "int"},
        {"features.caves_enabled", "true", "bool"},
        {"biomes.enabled", "true", "bool"},
    };
    EXPECT_FALSE(BuildCustomPreset(base, noop).changed) << "an untouched form must not customize";

    // Unparseable numeric is skipped, not silently zeroed.
    std::vector<P> bad = {{"terrain.base_amplitude", "not-a-number", "float"}};
    auto rb = BuildCustomPreset(base, bad);
    EXPECT_FALSE(rb.changed);
    EXPECT_EQ(rb.skipped, 1);
}

TEST(WorldgenOverrideTest, NumericOverridesRejectPartialNonfiniteAndOutOfRangeValues) {
    using Luminumbra::Client::BuildCustomPreset;
    using namespace Luminumbra::world;
    const nlohmann::json base = {
        {"generation_params", {{"terrain", {{"base_amplitude", 34.0}, {"octaves", 5}}}}}};
    const auto unchanged = BuildCustomPreset(base, {}).json;
    const auto knobs = NeutralKnobVector();
    const auto resolved_base = ResolveEffectivePreset(base, TerrainPresetUse::NewWorld);
    // The persisted layer snapshots generation_params; schema_rev belongs to the preset.
    const auto baseline = ApplyKnobLayer(resolved_base, knobs).at("generation_params");
    const auto reopened = [&](const char* path, const char* value, const char* type) {
        nlohmann::json persisted;
        WriteKnobLayer(persisted, resolved_base, knobs, {{path, value, type}});
        EXPECT_EQ(persisted.at("schema_rev"), resolved_base.at("schema_rev"));
        const auto layer = ReadKnobLayer(nlohmann::json::parse(persisted.dump()));
        EXPECT_TRUE(layer.present);
        const auto resolved = ResolveKnobLayer(layer.baseline, layer.knobs, layer.overrides);
        auto saved_params = persisted.at("generation_params");
        saved_params.erase("knob_layer");
        EXPECT_EQ(saved_params, resolved.at("generation_params"));
        return resolved;
    };
    for (const auto* value : {"", "0suffix", "nan", "inf", "-inf", "1e999"}) {
        SCOPED_TRACE(value);
        for (const auto* type : {"float", "int"}) {
            SCOPED_TRACE(type);
            const auto result = BuildCustomPreset(base, {{"terrain.base_amplitude", value, type}});
            EXPECT_FALSE(result.changed);
            EXPECT_EQ(result.applied, 0);
            EXPECT_EQ(result.skipped, 1);
            EXPECT_EQ(result.json, unchanged);
            EXPECT_EQ(reopened("terrain.base_amplitude", value, type).at("generation_params"),
                      baseline);
        }
    }
    for (const auto* value : {"1e38",
                              "-1e38",
                              "1e1",
                              "6.5",
                              "6.",
                              "9223372036854775808",
                              "-9223372036854775809",
                              "9223372036854775808.0"}) {
        SCOPED_TRACE(value);
        const auto result = BuildCustomPreset(base, {{"terrain.octaves", value, "int"}});
        EXPECT_FALSE(result.changed);
        EXPECT_EQ(result.skipped, 1);
        EXPECT_EQ(result.json, unchanged);
        EXPECT_EQ(reopened("terrain.octaves", value, "int").at("generation_params"), baseline);
    }
    for (const auto& [value, expected] :
         {std::pair{"0", 0LL},
          std::pair{"0.000000", 0LL},
          std::pair{"8.000000", 8LL},
          std::pair{"123456789.000000", 123456789LL},
          std::pair{"9223372036854775807", std::numeric_limits<long long>::max()},
          std::pair{"9223372036854775807.0", std::numeric_limits<long long>::max()},
          std::pair{"-9223372036854775808", std::numeric_limits<long long>::lowest()}}) {
        SCOPED_TRACE(value);
        const auto result = BuildCustomPreset(base, {{"terrain.octaves", value, "int"}});
        EXPECT_TRUE(result.changed);
        EXPECT_EQ(result.applied, 1);
        EXPECT_EQ(result.skipped, 0);
        EXPECT_EQ(result.json["generation_params"]["terrain"]["octaves"].get<long long>(),
                  expected);
        EXPECT_EQ(
            reopened("terrain.octaves", value, "int")["generation_params"]["terrain"]["octaves"]
                .get<long long>(),
            expected);
    }
    const auto zero = BuildCustomPreset(base, {{"terrain.base_amplitude", "0", "float"}});
    EXPECT_TRUE(zero.changed);
    EXPECT_EQ(zero.json["generation_params"]["terrain"]["base_amplitude"], 0.0);
    EXPECT_EQ(reopened("terrain.base_amplitude",
                       "0",
                       "float")["generation_params"]["terrain"]["base_amplitude"],
              0.0);
}

TEST(WorldgenOverrideTest, NumericBaselineComparisonIsExactAndRangeChecked) {
    using Luminumbra::Client::BuildCustomPreset;
    for (const auto& initial : {nlohmann::json(),
                                nlohmann::json("unknown"),
                                nlohmann::json(5.5),
                                nlohmann::json(1e38),
                                nlohmann::json(-1e38),
                                nlohmann::json(std::numeric_limits<unsigned long long>::max())}) {
        SCOPED_TRACE(initial.dump());
        const nlohmann::json base = {{"generation_params", {{"custom_integer", initial}}}};
        const auto result = BuildCustomPreset(base, {{"custom_integer", "5", "int"}});
        EXPECT_TRUE(result.changed);
        EXPECT_EQ(result.json["generation_params"]["custom_integer"], 5);
    }
    for (const auto& initial : {nlohmann::json(5LL), nlohmann::json(5ULL), nlohmann::json(5.0)}) {
        const nlohmann::json base = {{"generation_params", {{"custom_integer", initial}}}};
        EXPECT_FALSE(BuildCustomPreset(base, {{"custom_integer", "5", "int"}}).changed);
    }
    const auto maximum = std::to_string(std::numeric_limits<long long>::max());
    const auto added =
        BuildCustomPreset(nlohmann::json::object(), {{"custom_integer", maximum, "int"}});
    EXPECT_TRUE(added.changed);
    EXPECT_EQ(added.json["generation_params"]["custom_integer"].get<long long>(),
              std::numeric_limits<long long>::max());
    for (const auto& initial :
         {nlohmann::json("unknown"), nlohmann::json(std::numeric_limits<double>::quiet_NaN())}) {
        const nlohmann::json base = {{"generation_params", {{"custom_float", initial}}}};
        const auto result = BuildCustomPreset(base, {{"custom_float", "1e38", "float"}});
        EXPECT_TRUE(result.changed);
        EXPECT_EQ(result.applied, 1);
        EXPECT_EQ(result.json["generation_params"]["custom_float"].get<float>(), 1e38f);
    }
}

TEST(WorldgenOverrideTest, KnobsRejectInvalidNumbersAndRetainFiniteClamping) {
    using Luminumbra::Client::BuildKnobResolvedPreset;
    const nlohmann::json base = {
        {"generation_params", {{"terrain", {{"base_amplitude", 34.0}, {"octaves", 5}}}}}};
    const auto neutral = BuildKnobResolvedPreset(base, {});
    for (const auto* value : {"", "0suffix", "nan", "inf", "-inf", "1e999"}) {
        SCOPED_TRACE(value);
        const auto result =
            BuildKnobResolvedPreset(base, {{"knob.mountainousness", value, "knob"}});
        EXPECT_FALSE(result.changed);
        EXPECT_EQ(result.knob_count, 0);
        EXPECT_EQ(result.json, neutral.json);
    }
    for (const auto* value : {"0", "1", "-4", "4"}) {
        SCOPED_TRACE(value);
        const auto result =
            BuildKnobResolvedPreset(base, {{"knob.mountainousness", value, "knob"}});
        EXPECT_TRUE(result.changed);
        EXPECT_EQ(result.knob_count, 1);
        const auto expected = BuildKnobResolvedPreset(
            base,
            {{"knob.mountainousness", value[0] == '-' || value[0] == '0' ? "0" : "1", "knob"}});
        EXPECT_EQ(result.json, expected.json);
    }
}

TEST(WorldgenOverrideTest, ReopeningStoredKnobsDoesNotCompoundTheirEffects) {
    using namespace Luminumbra::Client;
    const auto base =
        nlohmann::json::parse(ReadTextFile(SourceRoot() / "worlds/atlas/presets/default.json"));
    const std::vector<WorldGenParam> knobs{{"knob.mountainousness", "0.75", "knob"}};
    const auto first =
        BuildKnobResolvedPreset(base, {knobs.front(), {"terrain.octaves", "7", "int"}});
    const auto again = BuildKnobResolvedPreset(first.json, knobs);
    EXPECT_EQ(first.json, again.json);
    const auto moved =
        BuildKnobResolvedPreset(first.json, {{"knob.mountainousness", "0.9", "knob"}});
    const auto direct = BuildKnobResolvedPreset(
        base, {{"knob.mountainousness", "0.9", "knob"}, {"terrain.octaves", "7", "int"}});
    EXPECT_EQ(moved.json, direct.json);
    const auto cleared = BuildKnobResolvedPreset(first.json, {{"terrain.octaves", "6", "int"}});
    EXPECT_EQ(cleared.json, BuildKnobResolvedPreset(base, knobs).json);
}

TEST(WorldgenOverrideTest, InvalidToggleDoesNotSilentlyDisableFeatures) {
    const nlohmann::json base = {{"schema_rev", 9},
                                 {"generation_params",
                                  {{"terrain", {{"surface_sampling_revision", 3}}},
                                   {"features", {{"caves_enabled", true}}}}}};
    const auto result = Luminumbra::Client::BuildCustomPreset(
        base,
        {{"features.caves_enabled", "invalid", "bool"}, {"biomes.enabled", "invalid", "bool"}});
    EXPECT_EQ(result.skipped, 2);
    EXPECT_FALSE(result.changed);
}

TEST(WorldgenOverrideTest, CustomizationKeepsExplicitSamplingAndItsSchemaGate) {
    for (const int revision : {1, 2, 3}) {
        const nlohmann::json base = {{"schema_rev", 7},
                                     {"generation_params",
                                      {{"terrain", {{"surface_sampling_revision", revision}}},
                                       {"features", nlohmann::json::object()}}}};
        const auto custom = Luminumbra::Client::BuildCustomPreset(base, {});
        const auto knobs = Luminumbra::Client::BuildKnobResolvedPreset(base, {});
        for (const auto* preset : {&custom.json, &knobs.json}) {
            EXPECT_EQ(preset->at("schema_rev"), revision + 6);
            EXPECT_EQ(preset->at("generation_params").at("terrain").at("surface_sampling_revision"),
                      revision);
        }
    }
}

// Drift guard: every worldgen-param data-path authored in world_creation.rml must be a real
// generation_params key (present in some curated preset, or a known default-only key). Catches a
// typo'd path that would silently no-op both seeding and the override.
TEST(WorldgenOverrideTest, EveryCustomizeParamPathIsAKnownWorldgenKey) {
    const fs::path root = SourceRoot();

    std::set<std::string> known;
    std::function<void(const nlohmann::json&, const std::string&)> walk =
        [&](const nlohmann::json& node, const std::string& prefix) {
            if (node.is_object()) {
                for (auto it = node.begin(); it != node.end(); ++it) {
                    walk(it.value(), prefix.empty() ? it.key() : prefix + "." + it.key());
                }
            } else if (!prefix.empty()) {
                known.insert(prefix);
            }
        };
    for (const auto& entry : fs::directory_iterator(root / "worlds/atlas/presets")) {
        if (entry.path().extension() != ".json")
            continue;
        std::ifstream f(entry.path());
        if (!f)
            continue;
        nlohmann::json j;
        try {
            f >> j;
        } catch (...) {
            continue;
        }
        if (j.contains("generation_params"))
            walk(j["generation_params"], "");
    }
    // Keys the loader reads with defaults that the curated presets may omit, plus the synthetic
    // biomes toggle (maps to biomes.table).
    for (const char* k : {"terrain.island_mask_enabled",
                          "terrain.hydro.iterations",
                          "terrain.hydro.thermal_rate",
                          "features.lakes_enabled",
                          "features.lake_depth",
                          "features.lake_frequency",
                          "features.cliffs_enabled",
                          "features.cliff_step",
                          "features.cliff_frequency",
                          "biomes.relief_enabled",
                          "biomes.relief_strength",
                          "biomes.enabled"}) {
        known.insert(k);
    }

    const std::string rml = ReadTextFile(root / "data/ui/world_creation.rml");
    ASSERT_FALSE(rml.empty());
    const std::regex path_regex(R"(data-path\s*=\s*\"([^\"]+)\")");
    int checked = 0;
    for (std::sregex_iterator it(rml.begin(), rml.end(), path_regex), end; it != end; ++it) {
        const std::string path = (*it)[1].str();
        EXPECT_GT(known.count(path), 0u) << "RML data-path is not a known worldgen key: " << path;
        ++checked;
    }
    EXPECT_GE(checked, 25) << "expected the full customize param set";
}

//   e2e: the SEMANTIC KNOBS are the default surface. They seed
// from the preset's persisted knob layer via the WorldParamGetter (neutral 0.5
// when a curated preset carries none), moving a knob reaches the create callback
// as a "knob.<id>" entry, and the knob is exposed in the live-preview state so
// the diorama regenerates. Drives the REAL Rml_UIManager headless.
TEST(UiSmokeTest, SemanticKnobsSeedDriveCallbackAndPreview) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const fs::path source_root = SourceRoot();
    Luminumbra::Client::Rml_UIManager ui((source_root.string() + "/"));
    ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui.Documents()));
    ui.Init(context.window(), nullptr);
    ASSERT_NE(ui.GetContext(), nullptr);

    // The getter serves one knob ("wetness"=0.8) from a "persisted" layer; every
    // other knob has no persisted value -> the control keeps its NEUTRAL 0.5.
    ui.SetWorldParamGetter([&](const std::string&, const std::string& path) -> std::string {
        if (path == "knob.wetness")
            return "0.8";
        return std::string(); // curated -> neutral
    });
    std::optional<std::vector<Luminumbra::Client::WorldGenParam>> created_params;
    ui.SetWorldCreationCallback([&](const std::string&,
                                    const std::string&,
                                    const std::string&,
                                    const std::vector<Luminumbra::Client::WorldGenParam>& params) {
        created_params = params;
    });

    Rml::ElementDocument* wc = LoadDocumentAndFind(ui, "world_creation.rml", "world_creation");
    ASSERT_NE(wc, nullptr);

    // Six knobs render as the default surface.
    Rml::ElementList knobs;
    wc->GetElementsByClassName(knobs, "worldgen-knob");
    ASSERT_EQ(knobs.size(), 6u) << "exactly the six outcome knobs are the default surface";

    auto knob_by_id = [&](const std::string& id) -> Rml::Element* {
        for (auto* el : knobs)
            if (el->GetAttribute<Rml::String>("data-knob", "") == id)
                return el;
        return nullptr;
    };

    // wetness seeds from the persisted layer (0.8); a knob with no persisted value
    // stays neutral (0.5) — NEVER inverse-lerped.
    Rml::Element* wetness = knob_by_id("wetness");
    Rml::Element* mountains = knob_by_id("mountainousness");
    ASSERT_NE(wetness, nullptr);
    ASSERT_NE(mountains, nullptr);
    EXPECT_NEAR(std::stof(dynamic_cast<Rml::ElementFormControl*>(wetness)->GetValue()), 0.8f, 0.01f)
        << "wetness must seed from the persisted knob layer";
    EXPECT_NEAR(
        std::stof(dynamic_cast<Rml::ElementFormControl*>(mountains)->GetValue()), 0.5f, 0.01f)
        << "an unset knob stays neutral, not inverse-lerped";

    // Move the mountainousness knob, then create -> a knob.mountainousness entry
    // with the moved value reaches the callback (bound through the bridge, not raw).
    dynamic_cast<Rml::ElementFormControl*>(mountains)->SetValue("0.9");
    ClickAndUpdate(ui, wc->GetElementById("create_btn"));
    ASSERT_TRUE(created_params.has_value());
    if (!created_params.has_value())
        return;
    bool found_mtn = false, found_wet = false;
    for (const auto& p : *created_params) {
        if (p.path == "knob.mountainousness") {
            EXPECT_EQ(p.type, "knob");
            EXPECT_NEAR(std::stof(p.value), 0.9f, 0.01f);
            found_mtn = true;
        }
        if (p.path == "knob.wetness" && std::abs(std::stof(p.value) - 0.8f) < 0.01f)
            found_wet = true;
    }
    EXPECT_TRUE(found_mtn) << "the moved knob must reach the create callback as knob.<id>";
    EXPECT_TRUE(found_wet) << "the seeded knob must travel too";
    EXPECT_EQ(created_params->size(), 6u) << "Untouched sliders must not cancel knob responses";
    const auto base =
        nlohmann::json::parse(ReadTextFile(SourceRoot() / "worlds/atlas/presets/default.json"));
    const auto resolved = Luminumbra::Client::BuildKnobResolvedPreset(base, *created_params);
    EXPECT_EQ(resolved.override_count, 0);
    EXPECT_GT(resolved.json["generation_params"]["terrain"]["base_amplitude"].get<float>(), 34.f);

    // The knob is also exposed in the live-preview state, so the host rebuilds the
    // diorama when it moves (this is what regenerates the preview).
    auto pv = ui.GetWorldCreationPreviewState();
    EXPECT_TRUE(pv.active);
    bool preview_has_knob = false;
    for (const auto& p : pv.params)
        if (p.path == "knob.mountainousness" && std::abs(std::stof(p.value) - 0.9f) < 0.01f)
            preview_has_knob = true;
    EXPECT_TRUE(preview_has_knob) << "the knob must drive the live preview state";

    ui.Shutdown();
}

TEST(WorldgenOverrideTest, OmittedShippingBiomesCanBeExplicitlyDisabled) {
    nlohmann::json base = {
        {"schema_rev", 7},
        {"generation_params",
         {{"terrain", nlohmann::json::object()}, {"features", nlohmann::json::object()}}}};
    const std::vector<Luminumbra::Client::WorldGenParam> off = {
        {"biomes.enabled", "false", "bool"}};
    const auto custom = Luminumbra::Client::BuildCustomPreset(base, off);
    EXPECT_TRUE(custom.changed);
    EXPECT_TRUE(
        custom.json.at("generation_params").at("biomes").at("table").get<std::string>().empty());
    const auto knobs = Luminumbra::Client::BuildKnobResolvedPreset(base, off);
    EXPECT_TRUE(knobs.changed);
    EXPECT_EQ(knobs.override_count, 1);
    EXPECT_TRUE(
        knobs.json.at("generation_params").at("biomes").at("table").get<std::string>().empty());
}
