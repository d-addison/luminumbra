#include "app/GameScreens.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>

#include <initializer_list>
#include <memory>
#include <string>

namespace {
using Luminumbra::Client::Rml_UIManager;

// Drives the production GLFW character callback into the real world-creation page, so a
// code point that loses bits on its way into RmlUi shows up in the field's value.
class TextInputCodepoints : public testing::Test {
protected:
    GLFWwindow* window = nullptr;
    bool glfw_initialized = false;
    std::unique_ptr<Rml_UIManager> ui;
    Rml::ElementDocument* document = nullptr;

    void SetUp() override {
        ASSERT_TRUE(glfwInit());
        glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window = glfwCreateWindow(800, 600, "text_input_codepoint_test", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        glfwMakeContextCurrent(window);
        ASSERT_TRUE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)));
        ui = std::make_unique<Rml_UIManager>(std::string(LUMINUMBRA_SOURCE_ROOT) + "/");
        ASSERT_TRUE(Luminumbra::Client::App::RegisterGameScreens(ui->Documents()));
        ui->Init(window, nullptr);
        ASSERT_NE(ui->GetContext(), nullptr);
        ui->RequestLoadDocument("world_creation.rml");
        ui->Update();
        document = ui->GetContext()->GetDocument("world_creation");
        ASSERT_NE(document, nullptr);
    }

    void TearDown() override {
        if (ui) {
            ui->Shutdown();
            ui.reset();
        }
        if (window) {
            glfwDestroyWindow(window);
        }
        if (glfw_initialized) {
            glfwTerminate();
        }
    }

    // Empties the named text field, focuses it and returns it.
    Rml::ElementFormControlInput* FocusedEmptyField(const char* id) {
        auto* field = dynamic_cast<Rml::ElementFormControlInput*>(document->GetElementById(id));
        if (field == nullptr) {
            ADD_FAILURE() << "missing text field " << id;
            return nullptr;
        }
        field->SetValue("");
        EXPECT_TRUE(field->Focus());
        return field;
    }

    void Type(std::initializer_list<unsigned int> codepoints) {
        for (const unsigned int codepoint : codepoints) {
            Rml_UIManager::CharCallback(window, codepoint);
        }
    }
};

TEST_F(TextInputCodepoints, WorldNameFieldReceivesFullCodePointsAsUtf8) {
    auto* field = FocusedEmptyField("world_name");
    ASSERT_NE(field, nullptr);
    // U+00E9 (2 bytes), U+0436 (2 bytes; its low byte alone is '6'), U+65E5 (3 bytes),
    // U+1F600 (4 bytes, outside the BMP), then plain ASCII.
    Type({0xe9u, 0x436u, 0x65e5u, 0x1f600u, 'a'});
    EXPECT_EQ(field->GetValue(),
              "\xc3\xa9"
              "\xd0\xb6"
              "\xe6\x97\xa5"
              "\xf0\x9f\x98\x80"
              "a");
}

TEST_F(TextInputCodepoints, SeedFieldKeepsEveryTypedCharacter) {
    auto* field = FocusedEmptyField("world_seed");
    ASSERT_NE(field, nullptr);
    Type({'s', 0xe9u, 0x65e5u});
    EXPECT_EQ(field->GetValue(),
              "s\xc3\xa9"
              "\xe6\x97\xa5");
}

TEST_F(TextInputCodepoints, InvalidScalarValuesAreDropped) {
    auto* field = FocusedEmptyField("world_name");
    ASSERT_NE(field, nullptr);
    Type({0xd800u, 0xdfffu, 0x110000u, 0xffffffffu, 'z'});
    EXPECT_EQ(field->GetValue(), "z");
}
} // namespace
