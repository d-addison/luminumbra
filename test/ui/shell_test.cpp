#include "app/AuthoringTools.h"
#include "app/GameScreens.h"
#include "core/SystemConfig.h"
#include "debug/PresetParameters.h"
#include "input/UiInputSettings.h"
#include "ui/core/Parameter.h"
#include "ui/core/ScreenRegistry.h"
#include "ui/core/ScreenStack.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <set>
#include <string_view>
#include <utility>

using namespace Luminumbra::Client;
namespace {
void CheckSchema(const std::vector<UI::Parameter>& schema) {
    std::set<std::string> ids;
    ASSERT_FALSE(schema.empty());
    for (const auto& p : schema) {
        SCOPED_TRACE(p.id);
        EXPECT_TRUE(ids.insert(p.id).second);
        EXPECT_FALSE(p.label.empty());
        EXPECT_FALSE(p.tooltip.empty());
        auto value = p.initial;
        EXPECT_EQ(p.Parse(UI::Format(value)), value);
        auto replacement = value;
        if (auto* number = std::get_if<double>(&replacement)) {
            EXPECT_EQ(p.Normalize(p.maximum + 1), UI::Value(p.maximum));
            EXPECT_EQ(p.Normalize(p.minimum - 1), UI::Value(p.minimum));
            EXPECT_FALSE(p.Parse("nan"));
            *number = *number == p.maximum ? p.minimum : p.maximum;
        } else if (auto* integer = std::get_if<int>(&replacement)) {
            EXPECT_EQ(p.Normalize(std::numeric_limits<int>::max()),
                      UI::Value(static_cast<int>(p.maximum)));
            EXPECT_EQ(p.Normalize(std::numeric_limits<int>::min()),
                      UI::Value(static_cast<int>(p.minimum)));
            *integer = static_cast<int>(*integer == p.maximum ? p.minimum : p.maximum);
        } else if (auto* flag = std::get_if<bool>(&replacement))
            *flag = !*flag;
        else {
            replacement = p.choices.empty()                                   ? "changed"
                          : p.choices.front() == std::get<std::string>(value) ? p.choices.back()
                                                                              : p.choices.front();
            if (!p.choices.empty()) {
                EXPECT_FALSE(p.Parse("invalid choice"));
            }
            // A setting with one supported choice has nothing to change to.
            if (p.choices.size() == 1)
                continue;
        }
        UI::Edits edits;
        ASSERT_TRUE(edits.Set(p, value, replacement));
        EXPECT_EQ(value, replacement);
        ASSERT_TRUE(edits.Set(p, value, p.initial));
        EXPECT_EQ(value, p.initial);
        ASSERT_TRUE(edits.Undo([&](const auto& id, const auto& old) {
            EXPECT_EQ(id, p.id);
            value = old;
        }));
        EXPECT_EQ(value, replacement);
    }
}

LumStrView ScreenText(std::string_view value) {
    return {value.data(), value.size()};
}

TEST(Shell, MountedScreenAbiCopiesDataAndRejectsInvalidRegistrations) {
    UI::ScreenRegistry screens("assets");
    EXPECT_TRUE(screens.Widgets().List().empty());
    EXPECT_TRUE(screens.DocumentPath("main_menu.rml").empty());
    EXPECT_FALSE(screens.RegisterMount("../tools", "panels"));
    EXPECT_FALSE(screens.RegisterMount("tools", "../panels"));
    ASSERT_TRUE(screens.RegisterMount("tools", "panels"));
    EXPECT_FALSE(screens.RegisterMount("tools", "alternate"));
    const auto registrar = screens.Registrar();
    ASSERT_NE(registrar.register_screen, nullptr);
    EXPECT_EQ(registrar.register_screen(nullptr, nullptr), LUM_STATUS_ERROR);
    std::string name = "inspector";
    std::string field = "search";
    const LumStrView element = ScreenText(field);
    LumUiScreenDesc desc{};
    desc.id = ScreenText(name);
    desc.document = ScreenText("debug/details.rml");
    desc.mount = ScreenText("tools");
    desc.first_focus = element;
    desc.back = ScreenText("home");
    desc.title = ScreenText("Inspect");
    desc.element_count = 1;
    desc.elements = &element;
    const auto add = [&] {
        return registrar.register_screen(registrar.host, &desc);
    };
    EXPECT_EQ(add(), LUM_STATUS_ERROR);
    desc.struct_size = sizeof(desc);
    desc.elements = nullptr;
    EXPECT_EQ(add(), LUM_STATUS_ERROR);
    desc.elements = &element;
    desc.title = {nullptr, 10};
    EXPECT_EQ(add(), LUM_STATUS_ERROR);
    desc.title = ScreenText("Inspect");
    desc.mount = ScreenText("unknown");
    EXPECT_EQ(add(), LUM_STATUS_ERROR);
    desc.mount = ScreenText("tools");
    for (const auto* bad :
         {"", "a.rcss", "/a.rml", "C:/a.rml", "../a.rml", "a/../b.rml", R"(a\b.rml)", "a//b.rml"}) {
        desc.document = ScreenText(bad);
        EXPECT_EQ(add(), LUM_STATUS_ERROR) << bad;
    }
    EXPECT_TRUE(screens.Widgets().List().empty());
    desc.document = ScreenText("debug/details.rml");
    ASSERT_EQ(add(), LUM_STATUS_OK);
    EXPECT_EQ(add(), LUM_STATUS_ERROR);
    name.front() = 'X';
    field.front() = 'X';
    const auto* registered = screens.Widgets().Find("inspector");
    ASSERT_NE(registered, nullptr);
    EXPECT_EQ(registered->title, "Inspect");
    EXPECT_EQ(registered->first_focus, "search");
    EXPECT_EQ(registered->elements, std::vector<std::string>{"search"});
    EXPECT_EQ(registered->back, "home");
    const auto url = screens.DocumentPath("inspector");
    EXPECT_EQ(screens.ResolveFile(url), std::filesystem::path("assets/panels/debug/details.rml"));
    EXPECT_TRUE(screens.ResolveFile("ui-mounts/tools/../a.rml").empty());
    EXPECT_TRUE(screens.ResolveFile("ui-mounts/missing/a.rml").empty());
    screens.Shutdown();
    EXPECT_TRUE(screens.Widgets().List().empty());
    EXPECT_TRUE(screens.ResolveFile(url).empty());
    EXPECT_TRUE(screens.DocumentPath("inspector").empty());
    EXPECT_TRUE(screens.RegisterMount("tools", "other"));
}

TEST(Shell, SettingsSchemaAndRoutes) {
    UI::ScreenRegistry documents("assets");
    ASSERT_TRUE(App::RegisterGameScreens(documents));
    auto& registry = documents.Widgets();
    std::vector<std::string> ids;
    for (const auto& def : registry.List())
        ids.push_back(def.id);
    std::ranges::sort(ids);
    ASSERT_EQ(ids,
              (std::vector<std::string>{"container.rml",
                                        "hud.rml",
                                        "hud_layout.rml",
                                        "main_menu.rml",
                                        "pause.rml",
                                        "play_together.rml",
                                        "settings.rml",
                                        "window.rml",
                                        "world_creation.rml",
                                        "world_selection.rml"}));
    for (const auto& def : registry.List()) {
        ASSERT_EQ(registry.Find(def.id), &def);
        EXPECT_EQ(documents.ResolveFile(documents.DocumentPath(def.id)),
                  std::filesystem::path("assets/data/ui") / def.id);
        EXPECT_FALSE(def.category.empty());
        EXPECT_FALSE(def.description.empty());
        EXPECT_FALSE(def.icon.empty());
        ASSERT_FALSE(registry.Register(def));
        if (!def.back.empty()) {
            EXPECT_NE(registry.Find(def.back), nullptr);
        } else {
            EXPECT_TRUE(def.id == "main_menu.rml" || def.id == "hud.rml" || def.id == "pause.rml" ||
                        def.id == "container.rml");
        }
    }
    CheckSchema(registry.Find("settings.rml")->parameters);
}
TEST(Shell, InGameDisplayElementsExistInTheHudDocument) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    UI::ScreenRegistry registry(root);
    ASSERT_TRUE(App::RegisterGameScreens(registry));
    std::ifstream file(root / "data/ui/hud.rml");
    const std::string hud{std::istreambuf_iterator<char>(file), {}};
    const auto& elements = registry.Hud().List();
    ASSERT_FALSE(elements.empty());
    for (const auto& element : elements) {
        if (element.id != "perf.hud") { // Drawn by the developer overlay instead.
            EXPECT_NE(hud.find("id=\"" + element.id + "\""), std::string::npos) << element.id;
        }
    }
    EXPECT_NE(registry.Hud().Find("perf.hud"), nullptr);
}

TEST(Shell, DefaultHudPlacesFitTogetherIncludingBothPerformanceOverlays) {
    UI::ScreenRegistry registry{std::filesystem::path(LUMINUMBRA_SOURCE_ROOT)};
    ASSERT_TRUE(App::RegisterGameScreens(registry));
    ASSERT_NE(registry.Hud().Find("perf.hud"), nullptr);
    ASSERT_NE(registry.Hud().Find("texture_pool_meter"), nullptr);
    for (const auto& [width, height] : {std::pair{1280, 720},
                                        std::pair{1920, 1080},
                                        std::pair{2560, 1440},
                                        std::pair{3440, 1440},
                                        std::pair{3840, 2160}}) {
        SCOPED_TRACE(width);
        const UI::HudView view{static_cast<float>(width),
                               static_cast<float>(height),
                               Input::UiInputSettings{}.Density(width, height)};
        for (const auto& element : registry.Hud().List()) {
            SCOPED_TRACE(element.id);
            const auto box = UI::ResolveHud(element, {}, view, element.size);
            EXPECT_GE(box.x, 0);
            EXPECT_GE(box.y, 0);
            EXPECT_LE(box.x + box.width, view.width);
            EXPECT_LE(box.y + box.height, view.height);
            for (const auto& other : registry.Hud().List()) {
                if (other.id >= element.id)
                    continue;
                const auto next = UI::ResolveHud(other, {}, view, other.size);
                EXPECT_TRUE(box.x + box.width <= next.x || next.x + next.width <= box.x ||
                            box.y + box.height <= next.y || next.y + next.height <= box.y)
                    << other.id;
            }
        }
    }
}

TEST(Shell, EveryPresetLeafSurvivesSchema) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::size_t count = 0;
    for (const auto& file : std::filesystem::directory_iterator(root / "worlds/atlas/presets")) {
        if (file.path().extension() != ".json")
            continue;
        const auto original =
            nlohmann::json::parse(std::ifstream(file.path())).at("generation_params");
        const auto schema = Debug::PresetParameters(original);
        CheckSchema(schema);
        auto rebuilt = original;
        std::size_t leaves = 0;
        const auto flat = original.flatten();
        for (const auto& v : flat)
            if (!v.is_null())
                ++leaves;
        EXPECT_EQ(schema.size(), leaves);
        for (const auto& field : schema)
            Debug::WritePresetParameter(rebuilt, field.id, field.initial);
        EXPECT_EQ(rebuilt, original);
        ++count;
    }
    EXPECT_GT(count, 0u);
}
} // namespace

TEST(Shell, ReplaceDoesNotLoseParentFocusOrPopRoot) {
    UI::ScreenStack stack;
    stack.Replace("root");
    stack.Push("child", "open");
    stack.Replace("detail");
    EXPECT_EQ(stack.Current().path, "detail");
    EXPECT_TRUE(stack.Pop());
    EXPECT_EQ(stack.Current(), (UI::ScreenStack::Entry{"root", "open"}));
    EXPECT_FALSE(stack.Pop());
}

TEST(Shell, InvalidRegistrationAndConflictingChords) {
    Debug::DeveloperBindings keys;
    Debug::DeveloperWidgetRegistry modules(keys);
    Debug::WidgetDef def;
    def.id = "test";
    def.available = [] {
        return Debug::Availability{false, {}};
    };
    def.default_binding = Debug::KeyChord{292, 0};
    ASSERT_TRUE(modules.Register(def));
    EXPECT_FALSE(modules.Find(def.id)->available().reason.empty());
    EXPECT_FALSE(modules.Register(def));
    def.id = "another";
    def.default_binding.reset();
    ASSERT_TRUE(modules.Register(def));
    std::string error;
    EXPECT_FALSE(modules.Rebind(def.id, Debug::KeyChord{292, 0}, error));
    EXPECT_FALSE(error.empty());
    def.id = "bad";
    def.parameters.emplace_back("value", "bad", 2, 0, 1, 1);
    EXPECT_FALSE(modules.Register(def));
}
TEST(Shell, SystemAndEnvironmentSchemas) {
    App::AuthoringTools host({}, luminumbra::core::SystemConfig::Defaults());
    CheckSchema(host.Systems().parameters);
    CheckSchema(host.Environment({}).parameters);
}
TEST(Shell, EnvironmentPreviewExposesDraftValuesWithoutARenderer) {
    App::AuthoringTools host({}, luminumbra::core::SystemConfig::Defaults());
    auto edits = host.Environment({}).access;
    EXPECT_FALSE(host.Preview().time_of_day);
    EXPECT_EQ(host.Preview().weather_index, 0);
    edits.write("sky.override", true);
    edits.write("sky.time", 0.75);
    edits.write("weather.strength", 0.25);
    edits.write("weather.mode", std::string("Rain"));
    const auto rain = host.Preview();
    EXPECT_EQ(rain.time_of_day, 0.75f);
    EXPECT_EQ(rain.weather_index, 3);
    EXPECT_FLOAT_EQ(rain.intensity, 0.25f);
    edits.write("sky.override", false);
    edits.write("weather.mode", std::string("Clear"));
    EXPECT_FALSE(host.Preview().time_of_day);
    EXPECT_EQ(host.Preview().weather_index, 1);
    EXPECT_FLOAT_EQ(host.Preview().intensity, 0.0f);
}
TEST(Shell, ExportOnlyChangedPropertiesWithCompleteVectors) {
    Debug::ParameterDraft draft;
    draft.Add({"/enabled", "Enabled", true});
    draft.Add({"/wind/0", "X", 0.0, 0, 10, 1});
    draft.Add({"/wind/1", "Y", 1.0, 0, 10, 1});
    EXPECT_TRUE(draft.Changes().empty());
    draft.Access().write("/wind/1", 2.0);
    EXPECT_EQ(draft.Changes(), nlohmann::json::parse(R"({"wind":[0,2]})"));
    draft.Access().write("/wind/1", 1.0);
    EXPECT_TRUE(draft.Changes().empty());
    draft.Add({"/nested/limit", "Limit", 1});
    draft.Add({"/nested/mode", "Mode", std::string("Live")});
    draft.Add({"/nested/level", "Level", 0.5});
    draft.Access().write("/enabled", false);
    draft.Access().write("/nested/limit", 0);
    draft.Access().write("/nested/mode", std::string("Storm"));
    draft.Access().write("/nested/level", 0.25);
    const auto changes = draft.Changes();
    EXPECT_EQ(changes,
              nlohmann::json::parse(
                  R"({"enabled":false,"nested":{"limit":0,"mode":"Storm","level":0.25}})"));
    EXPECT_TRUE(changes.at("nested").at("limit").is_number_integer());
    EXPECT_TRUE(changes.at("nested").at("level").is_number_float());
}
