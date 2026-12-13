#include "app/AuthoringTools.h"
#include "app/GameScreens.h"
#include "core/SystemConfig.h"
#include "debug/PresetParameters.h"
#include "ui/core/Parameter.h"
#include "ui/core/ScreenStack.h"
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <set>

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

TEST(Shell, SettingsSchemaAndRoutes) {
    Debug::DeveloperBindings bindings;
    Debug::DeveloperWidgetRegistry registry(bindings);
    App::RegisterGameScreens(registry);
    ASSERT_EQ(registry.List().size(), 10u);
    for (auto def : registry.List()) {
        EXPECT_FALSE(def.category.empty());
        EXPECT_FALSE(def.description.empty());
        EXPECT_FALSE(def.icon.empty());
        EXPECT_FALSE(registry.Register(def));
        if (!def.back.empty()) {
            EXPECT_NE(registry.Find(def.back), nullptr);
        } else {
            EXPECT_TRUE(def.id == "main_menu.rml" || def.id == "hud.rml" || def.id == "pause.rml");
        }
    }
    CheckSchema(registry.Find("settings.rml")->parameters);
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
}
