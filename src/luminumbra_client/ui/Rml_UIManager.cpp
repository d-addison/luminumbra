#include "ui/Rml_UIManager.h"
#include "PhotographicArt.h"
#include "app/FrameAttribution.h"
#include "audio/AudioAcceptance.h"
#include "audio/IAudioManager.h"
#include "core/EngineVersion.h"
#include "core/StrictNumeric.h"
#include "debug/widgets/DeveloperWidgetUi.h"
#include "input/UiInputSettings.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/FramePacing.h"
#include "rendering/passes/PassGlHelpers.h"
#include "ui/CharacterPickerPage.h"
#include "ui/ControlRows.h"
#include "ui/WorldTypes.h"
#include <GLFW/glfw3.h>
#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Debugger.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

// --- Helper Functions to map GLFW input to RmlUi ---
// ADDED: These functions were missing, causing 'not declared in this scope' errors.
static Rml::Input::KeyIdentifier GlfwToRmlKey(int glfw_key) {
    // clang-format off
    switch (glfw_key) {
        case GLFW_KEY_UNKNOWN: return Rml::Input::KI_UNKNOWN;
        case GLFW_KEY_SPACE: return Rml::Input::KI_SPACE;
        case GLFW_KEY_APOSTROPHE: return Rml::Input::KI_OEM_7;
        case GLFW_KEY_COMMA: return Rml::Input::KI_OEM_COMMA;
        case GLFW_KEY_MINUS: return Rml::Input::KI_OEM_MINUS;
        case GLFW_KEY_PERIOD: return Rml::Input::KI_OEM_PERIOD;
        case GLFW_KEY_SLASH: return Rml::Input::KI_OEM_2;
        case GLFW_KEY_0: return Rml::Input::KI_0;
        case GLFW_KEY_1: return Rml::Input::KI_1;
        case GLFW_KEY_2: return Rml::Input::KI_2;
        case GLFW_KEY_3: return Rml::Input::KI_3;
        case GLFW_KEY_4: return Rml::Input::KI_4;
        case GLFW_KEY_5: return Rml::Input::KI_5;
        case GLFW_KEY_6: return Rml::Input::KI_6;
        case GLFW_KEY_7: return Rml::Input::KI_7;
        case GLFW_KEY_8: return Rml::Input::KI_8;
        case GLFW_KEY_9: return Rml::Input::KI_9;
        case GLFW_KEY_SEMICOLON: return Rml::Input::KI_OEM_1;
        case GLFW_KEY_EQUAL: return Rml::Input::KI_OEM_PLUS;
        case GLFW_KEY_A: return Rml::Input::KI_A;
        case GLFW_KEY_B: return Rml::Input::KI_B;
        case GLFW_KEY_C: return Rml::Input::KI_C;
        case GLFW_KEY_D: return Rml::Input::KI_D;
        case GLFW_KEY_E: return Rml::Input::KI_E;
        case GLFW_KEY_F: return Rml::Input::KI_F;
        case GLFW_KEY_G: return Rml::Input::KI_G;
        case GLFW_KEY_H: return Rml::Input::KI_H;
        case GLFW_KEY_I: return Rml::Input::KI_I;
        case GLFW_KEY_J: return Rml::Input::KI_J;
        case GLFW_KEY_K: return Rml::Input::KI_K;
        case GLFW_KEY_L: return Rml::Input::KI_L;
        case GLFW_KEY_M: return Rml::Input::KI_M;
        case GLFW_KEY_N: return Rml::Input::KI_N;
        case GLFW_KEY_O: return Rml::Input::KI_O;
        case GLFW_KEY_P: return Rml::Input::KI_P;
        case GLFW_KEY_Q: return Rml::Input::KI_Q;
        case GLFW_KEY_R: return Rml::Input::KI_R;
        case GLFW_KEY_S: return Rml::Input::KI_S;
        case GLFW_KEY_T: return Rml::Input::KI_T;
        case GLFW_KEY_U: return Rml::Input::KI_U;
        case GLFW_KEY_V: return Rml::Input::KI_V;
        case GLFW_KEY_W: return Rml::Input::KI_W;
        case GLFW_KEY_X: return Rml::Input::KI_X;
        case GLFW_KEY_Y: return Rml::Input::KI_Y;
        case GLFW_KEY_Z: return Rml::Input::KI_Z;
        case GLFW_KEY_LEFT_BRACKET: return Rml::Input::KI_OEM_4;
        case GLFW_KEY_BACKSLASH: return Rml::Input::KI_OEM_5;
        case GLFW_KEY_RIGHT_BRACKET: return Rml::Input::KI_OEM_6;
        case GLFW_KEY_GRAVE_ACCENT: return Rml::Input::KI_OEM_3;
        case GLFW_KEY_ESCAPE: return Rml::Input::KI_ESCAPE;
        case GLFW_KEY_ENTER: return Rml::Input::KI_RETURN;
        case GLFW_KEY_TAB: return Rml::Input::KI_TAB;
        case GLFW_KEY_BACKSPACE: return Rml::Input::KI_BACK;
        case GLFW_KEY_INSERT: return Rml::Input::KI_INSERT;
        case GLFW_KEY_DELETE: return Rml::Input::KI_DELETE;
        case GLFW_KEY_RIGHT: return Rml::Input::KI_RIGHT;
        case GLFW_KEY_LEFT: return Rml::Input::KI_LEFT;
        case GLFW_KEY_DOWN: return Rml::Input::KI_DOWN;
        case GLFW_KEY_UP: return Rml::Input::KI_UP;
        case GLFW_KEY_PAGE_UP: return Rml::Input::KI_PRIOR;
        case GLFW_KEY_PAGE_DOWN: return Rml::Input::KI_NEXT;
        case GLFW_KEY_HOME: return Rml::Input::KI_HOME;
        case GLFW_KEY_END: return Rml::Input::KI_END;
        case GLFW_KEY_CAPS_LOCK: return Rml::Input::KI_CAPITAL;
        case GLFW_KEY_SCROLL_LOCK: return Rml::Input::KI_SCROLL;
        case GLFW_KEY_NUM_LOCK: return Rml::Input::KI_NUMLOCK;
        case GLFW_KEY_PRINT_SCREEN: return Rml::Input::KI_SNAPSHOT;
        case GLFW_KEY_PAUSE: return Rml::Input::KI_PAUSE;
        case GLFW_KEY_F1: return Rml::Input::KI_F1;
        case GLFW_KEY_F2: return Rml::Input::KI_F2;
        case GLFW_KEY_F3: return Rml::Input::KI_F3;
        case GLFW_KEY_F4: return Rml::Input::KI_F4;
        case GLFW_KEY_F5: return Rml::Input::KI_F5;
        case GLFW_KEY_F6: return Rml::Input::KI_F6;
        case GLFW_KEY_F7: return Rml::Input::KI_F7;
        case GLFW_KEY_F8: return Rml::Input::KI_F8;
        case GLFW_KEY_F9: return Rml::Input::KI_F9;
        case GLFW_KEY_F10: return Rml::Input::KI_F10;
        case GLFW_KEY_F11: return Rml::Input::KI_F11;
        case GLFW_KEY_F12: return Rml::Input::KI_F12;
        case GLFW_KEY_KP_0: return Rml::Input::KI_NUMPAD0;
        case GLFW_KEY_KP_1: return Rml::Input::KI_NUMPAD1;
        case GLFW_KEY_KP_2: return Rml::Input::KI_NUMPAD2;
        case GLFW_KEY_KP_3: return Rml::Input::KI_NUMPAD3;
        case GLFW_KEY_KP_4: return Rml::Input::KI_NUMPAD4;
        case GLFW_KEY_KP_5: return Rml::Input::KI_NUMPAD5;
        case GLFW_KEY_KP_6: return Rml::Input::KI_NUMPAD6;
        case GLFW_KEY_KP_7: return Rml::Input::KI_NUMPAD7;
        case GLFW_KEY_KP_8: return Rml::Input::KI_NUMPAD8;
        case GLFW_KEY_KP_9: return Rml::Input::KI_NUMPAD9;
        case GLFW_KEY_KP_DECIMAL: return Rml::Input::KI_DECIMAL;
        case GLFW_KEY_KP_DIVIDE: return Rml::Input::KI_DIVIDE;
        case GLFW_KEY_KP_MULTIPLY: return Rml::Input::KI_MULTIPLY;
        case GLFW_KEY_KP_SUBTRACT: return Rml::Input::KI_SUBTRACT;
        case GLFW_KEY_KP_ADD: return Rml::Input::KI_ADD;
        case GLFW_KEY_KP_ENTER: return Rml::Input::KI_NUMPADENTER;
        case GLFW_KEY_LEFT_SHIFT: return Rml::Input::KI_LSHIFT;
        case GLFW_KEY_LEFT_CONTROL: return Rml::Input::KI_LCONTROL;
        case GLFW_KEY_LEFT_ALT: return Rml::Input::KI_LMENU;
        case GLFW_KEY_RIGHT_SHIFT: return Rml::Input::KI_RSHIFT;
        case GLFW_KEY_RIGHT_CONTROL: return Rml::Input::KI_RCONTROL;
        case GLFW_KEY_RIGHT_ALT: return Rml::Input::KI_RMENU;
        default: break;
    }
    // clang-format on
    return Rml::Input::KI_UNKNOWN;
}

static int GlfwToRmlMods(int glfw_mods) {
    int rml_mods = 0;
    if (glfw_mods & GLFW_MOD_SHIFT)
        rml_mods |= Rml::Input::KM_SHIFT;
    if (glfw_mods & GLFW_MOD_CONTROL)
        rml_mods |= Rml::Input::KM_CTRL;
    if (glfw_mods & GLFW_MOD_ALT)
        rml_mods |= Rml::Input::KM_ALT;
    if (glfw_mods & GLFW_MOD_CAPS_LOCK)
        rml_mods |= Rml::Input::KM_CAPSLOCK;
    if (glfw_mods & GLFW_MOD_NUM_LOCK)
        rml_mods |= Rml::Input::KM_NUMLOCK;
    return rml_mods;
}

// --- Lambda Event Listener Wrapper ---
class LambdaEventListener : public Rml::EventListener {
public:
    using Callback = std::function<void(Rml::Event&)>;
    explicit LambdaEventListener(Callback callback)
        : m_callback(std::move(callback)) {}
    void ProcessEvent(Rml::Event& event) override {
        if (m_callback)
            m_callback(event);
    }
    void OnDetach(Rml::Element*) override {
        delete this;
    }

private:
    Callback m_callback;
};

static std::string ReadFormControlValue(Rml::Element* element, const std::string& fallback) {
    if (auto* control = dynamic_cast<Rml::ElementFormControl*>(element)) {
        return control->GetValue();
    }
    return element ? element->GetAttribute<Rml::String>("value", fallback) : fallback;
}

// Send all semantic knobs and only advanced controls changed since seeding.
// An untouched slider would otherwise override the response to a moved knob.
static std::vector<WorldGenParam> CollectWorldGenParams(Rml::ElementDocument* document) {
    std::vector<WorldGenParam> out;
    if (!document)
        return out;
    //  the SEMANTIC KNOBS travel first, as WorldGenParam entries
    // with path "knob.<id>" + type "knob" (value in [0,1]). The host splits these
    // off and feeds them to the engine-side KnobLayer; the raw.worldgen-param
    // entries below are the sparse advanced-panel OVERRIDE diff overlaid on top.
    Rml::ElementList knobs;
    document->GetElementsByClassName(knobs, "worldgen-knob");
    for (Rml::Element* el : knobs) {
        if (!el)
            continue;
        const std::string id = el->GetAttribute<Rml::String>("data-knob", "");
        if (id.empty())
            continue;
        WorldGenParam p;
        p.path = "knob." + id;
        p.type = "knob";
        p.value = ReadFormControlValue(el, "0.5");
        out.push_back(std::move(p));
    }
    Rml::ElementList controls;
    document->GetElementsByClassName(controls, "worldgen-param");
    for (Rml::Element* el : controls) {
        if (!el)
            continue;
        WorldGenParam p;
        p.path = el->GetAttribute<Rml::String>("data-path", "");
        p.type = el->GetAttribute<Rml::String>("data-type", "float");
        if (p.path.empty())
            continue;
        if (p.type == "bool") {
            p.value = el->IsClassSet("on") ? "true" : "false";
        } else {
            p.value = ReadFormControlValue(el, "");
            if (p.value.empty())
                continue;
        }
        if (p.value != el->GetAttribute<Rml::String>("data-seeded-value", ""))
            out.push_back(std::move(p));
    }
    return out;
}

// --- Static Instance for Callbacks ---
RmlUiManager* RmlUiManager::s_active_manager = nullptr;

RmlUiManager::PreviewState RmlUiManager::GetWorldCreationPreviewState() const {
    PreviewState st;
    if (!m_context)
        return st;
    // Find the loaded, VISIBLE create-world document. The live diorama renders
    // FULL-SCREEN behind the form (cinematic backdrop), so the form itself — not a
    // bounded preview box — is the active marker.
    Rml::ElementDocument* doc = nullptr;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        Rml::ElementDocument* d = m_context->GetDocument(i);
        if (!d || !d->IsVisible())
            continue;
        if (d->GetElementById("world_creation_form")) {
            doc = d;
            break;
        }
    }
    if (!doc)
        return st;

    st.active = true;
    st.params = CollectWorldGenParams(doc);
    st.seed = ReadFormControlValue(doc->GetElementById("world_seed"), "");
    st.worldType = ReadFormControlValue(doc->GetElementById("world_type"), "default");
    st.wildfire = ReadFormControlValue(doc->GetElementById("world_wildfire"), "off") == "on";
    st.survival = ReadFormControlValue(doc->GetElementById("world_needs"), "gentle") == "survival";
    st.players_hurt =
        ReadFormControlValue(doc->GetElementById("world_players_hurt"), "on") != "off";
    st.hunters_attack =
        ReadFormControlValue(doc->GetElementById("world_hunters_attack"), "on") != "off";

    // Selected weather pill (defaults to clear).
    Rml::ElementList pills;
    doc->GetElementsByClassName(pills, "preview-weather");
    for (Rml::Element* p : pills) {
        if (p && p->IsClassSet("selected")) {
            st.weather = p->GetAttribute<Rml::String>("data-weather", "clear");
            break;
        }
    }
    // Time-of-day slider.
    if (Rml::Element* tod = doc->GetElementById("preview_tod")) {
        const std::string v = ReadFormControlValue(tod, "0.24");
        st.tod = 0.24f;
        Core::ParseNumber(v, st.tod); // Malformed input keeps the preview default.
    }

    // The diorama is full-screen, so there is no bounded pane rect to report; the
    // host orbits when the cursor is over the world backdrop (outside the form
    // panel), not over a fixed box. Leave pane_* at 0.
    return st;
}

bool RmlUiManager::ConsumeWorldCreationResetView() {
    if (!m_context)
        return false;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        Rml::ElementDocument* d = m_context->GetDocument(i);
        if (!d || !d->IsVisible())
            continue;
        if (Rml::Element* btn = d->GetElementById("preview_reset_btn")) {
            if (btn->IsClassSet("reset-pending")) {
                btn->SetClass("reset-pending", false);
                return true;
            }
        }
    }
    return false;
}

// --- Constructor / Destructor ---
Rml::TextureHandle RmlUiManager::GameRenderer::LoadTexture(Rml::Vector2i& dimensions,
                                                           const Rml::String& source) {
    const auto name = std::string_view(source).substr(source.find_last_of('/') + 1);
    if (name == UI::kLiveCharacterTexture) {
        // Made once at the size of the first picture (or blank), then swapped in place.
        const int width = m_liveWidth > 0 ? m_liveWidth : 1;
        const int height = m_liveHeight > 0 ? m_liveHeight : 1;
        const std::vector<unsigned char> blank(static_cast<std::size_t>(width * height) * 4, 0);
        const auto& pixels = m_live.empty() ? blank : m_live;
        dimensions = {width, height};
        m_liveTexture = GenerateTexture({pixels.data(), pixels.size()}, dimensions);
        return m_liveTexture;
    }
    auto mask = UiTexture::Mask(name);
    if (mask.pixels.empty())
        return RenderInterface_GL3::LoadTexture(dimensions, source);
    dimensions = {mask.width, mask.height};
    return GenerateTexture({mask.pixels.data(), mask.pixels.size()}, dimensions);
}

void RmlUiManager::GameRenderer::ReleaseTexture(Rml::TextureHandle texture_handle) {
    if (texture_handle == m_liveTexture)
        m_liveTexture = 0;
    RenderInterface_GL3::ReleaseTexture(texture_handle);
}

bool RmlUiManager::GameRenderer::SetLive(std::span<const unsigned char> rgba,
                                         int width,
                                         int height) {
    if (width < 1 || height < 1 ||
        rgba.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4)
        return false;
    // The texture the page holds can only be swapped at its own size.
    if (m_liveTexture != 0 &&
        !UpdateTexture(m_liveTexture, {rgba.data(), rgba.size()}, {width, height}))
        return false;
    m_live.assign(rgba.begin(), rgba.end());
    m_liveWidth = width;
    m_liveHeight = height;
    return true;
}

void RmlUiManager::GameRenderer::ClearLive() {
    m_live.clear();
}

RmlUiManager::CharacterPreviewState RmlUiManager::TakeCharacterPreviewState() {
    CharacterPreviewState state;
    if (!m_context || !m_characterPicker || !m_characterPicker->Shown())
        return state;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        Rml::ElementDocument* document = m_context->GetDocument(i);
        if (!document || !document->IsVisible() || document->GetId() != "world_creation")
            continue;
        const Rml::Element* group = document->GetElementById("character_group");
        if (!group || group->IsClassSet("hidden"))
            break;
        state.active = true;
        state.race = m_characterPicker->Shown()->id;
        state.drag_pixels = m_characterDrag;
        m_characterDrag = 0.0f;
        break;
    }
    return state;
}

void RmlUiManager::SetCharacterPreviewImage(std::span<const unsigned char> rgba,
                                            int width,
                                            int height) {
    if (!m_context)
        return;
    const bool kept = m_renderInterface.SetLive(rgba, width, height);
    for (int i = 0; i < m_context->GetNumDocuments(); ++i)
        if (auto* figure = m_context->GetDocument(i)->GetElementById("character_figure"))
            figure->SetClass("live", kept);
}

void RmlUiManager::ClearCharacterPreviewImage() {
    m_renderInterface.ClearLive();
    if (!m_context)
        return;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i)
        if (auto* figure = m_context->GetDocument(i)->GetElementById("character_figure"))
            figure->SetClass("live", false);
}

RmlUiManager::RmlUiManager(const std::string& asset_root_path)
    : RmlUiManager(asset_root_path, {}) {}
RmlUiManager::RmlUiManager(
    const std::string& asset_root_path,
    const std::function<void(Debug::DeveloperWidgetRegistry&)>& register_screens)
    : m_documents(asset_root_path)
    , m_fileInterface(m_documents)
    , m_assetRoot(asset_root_path) {
    if (register_screens)
        register_screens(Screens());
}

RmlUiManager::~RmlUiManager() {
    if (s_active_manager == this)
        s_active_manager = nullptr;
}

// --- Core Functions ---
void RmlUiManager::Init(GLFWwindow* window, IAudioManager* audioManager) {
    m_window = window;
    m_audioManager = audioManager;

    if (!static_cast<bool>(m_renderInterface)) {
        LUMINUMBRA_CORE_ERROR("RmlUi GL3 render interface failed to construct (GL not ready?).");
        return;
    }

    Rml::SetSystemInterface(&m_systemInterface);
    Rml::SetFileInterface(&m_fileInterface);
    Rml::SetRenderInterface(&m_renderInterface);

    if (!Rml::Initialise()) {
        LUMINUMBRA_CORE_ERROR("Failed to initialize RmlUi!");
        return;
    }

    // It's better to load fonts relative to the assets path specified in the file interface
    Rml::LoadFontFace("data/fonts/Lora/Lora-VariableFont_wght.ttf");
    Rml::LoadFontFace("data/fonts/Lora/Lora-Italic-VariableFont_wght.ttf");

    int width, height;
    glfwGetWindowSize(m_window, &width, &height);
    m_context = Rml::CreateContext("main", Rml::Vector2i(width, height));

    if (!m_context) {
        LUMINUMBRA_CORE_ERROR("Failed to create RmlUi context!");
        Rml::Shutdown();
        return;
    }

    s_active_manager = this;
    Rml::Debugger::Initialise(m_context);
    SetThemeId(m_settingsBridge.GetThemeId ? m_settingsBridge.GetThemeId() : "");

    LUMINUMBRA_CORE_INFO("UI Manager Initialized.");
}

void RmlUiManager::Shutdown() {
    if (s_active_manager == this)
        s_active_manager = nullptr;
    m_developerDebuggerVisible = false;
    // Stop and join the optional provider before releasing host callbacks.
    m_savedWorldScan.reset();
    m_worldScanPending = false;
    if (m_context) {
        Rml::RemoveContext("main");
        m_context = nullptr;
        Rml::Shutdown();
    }
    m_actions.Clear();
    m_documents.Shutdown();
    m_settingsBridge = {};
    m_navigationAwayCallback = {};
    m_stack = {};
    m_pendingStack.reset();
    m_activeDocument.clear();
    m_activeBodyId.clear();
    m_checkpoint.clear();
    m_pendingPresetOverwrite.reset();
    m_selectedWorldId.clear();
    m_settingsSaveFailed = false;
    m_notificationUntil = 0;
    m_standingMessage.clear();
    m_density = 0;
    m_lastWidth = m_lastHeight = -1;
    m_audioManager = nullptr;
    m_window = nullptr;
    LUMINUMBRA_CORE_INFO("UI Manager Shutdown.");
}

void RmlUiManager::Update() {
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::UiUpdate);
    if (m_context) {
        //  only push dimensions on an actual size change — a per-frame SetDimensions can
        // needlessly dirty layout even when the size is unchanged.
        int width, height;
        glfwGetWindowSize(m_window, &width, &height);
        if (width != m_lastWidth || height != m_lastHeight) {
            m_context->SetDimensions(Rml::Vector2i(width, height));
            m_lastWidth = width;
            m_lastHeight = height;
        }
        UpdateDensity(width, height);
        ProcessDocumentLoadRequest();
        UpdateDensity(width, height); // The in-game display has its own size.
        PollWorldScan();
        RefreshAudioSettings();
        if (m_settingsBridge.TexturePoolText) {
            for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
                auto* document = m_context->GetDocument(i);
                if (auto* meter = document->GetElementById("texture_pool_meter")) {
                    const auto text =
                        m_settingsBridge.TexturePoolText(meter->IsClassSet("texture-overlay"));
                    meter->SetClass("hidden", text.empty());
                    if (meter->GetInnerRML() != text)
                        meter->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
                }
            }
        }
        if (m_notificationUntil > 0 && m_systemInterface.GetElapsedTime() >= m_notificationUntil) {
            for (int i = 0; i < m_context->GetNumDocuments(); ++i)
                if (auto* note = m_context->GetDocument(i)->GetElementById("notification"))
                    note->SetClass("hidden", true);
            m_notificationUntil = 0;
        }
        ApplyStandingMessage();
        m_context->Update();
        if (UpdateHudLayout())
            m_context->Update();
    }
}

void RmlUiManager::Render() {
    Luminumbra::Rendering::PassGl::ScopedDebugGroup group("rml_ui");
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::UiRender);
    if (!m_context)
        return;

    int width, height;
    glfwGetFramebufferSize(m_window, &width, &height);
    // BeginFrame asserts a >=1 viewport; skip minimised frames.
    if (width < 1 || height < 1)
        return;

    m_renderInterface.SetViewport(width, height);

    // The GL3 backend's BeginFrame/EndFrame fully manage GL state (blend, depth, stencil,
    // scissor, viewport, FBO bindings) and restore the caller's state on EndFrame — so the
    // world and ImGui passes around this call are unaffected. It composites the UI (with its
    // layer/filter stack) into its own MSAA framebuffer and blits the result onto the default
    // backbuffer with premultiplied-alpha blend, so the world shows through transparent UI.
    //  time the UI draw submission (CPU side; the UI is off the deterministic sim path).
    const auto ui_t0 = std::chrono::high_resolution_clock::now();
    m_renderInterface.BeginFrame();
    m_context->Render();
    m_renderInterface.EndFrame();
    const auto ui_t1 = std::chrono::high_resolution_clock::now();
    m_lastUiFrameMs = std::chrono::duration<double, std::milli>(ui_t1 - ui_t0).count();
}

void RmlUiManager::QueueScreen(UI::ScreenStack next) {
    const auto path = next.Current().path;
    const auto* screen = m_documents.Widgets().Find(path);
    if (!screen || screen->presentation != Debug::Presentation::Screen) {
        ShowMessage("Screen not registered");
        return;
    }
    if (screen->available) {
        const auto state = screen->available();
        if (!state.available) {
            ShowMessage(state.reason);
            return;
        }
    }
    if (m_activeDocument == "settings.rml" && path != m_activeDocument &&
        m_settingsBridge.CancelRebind)
        m_settingsBridge.CancelRebind();
    if (path != m_activeDocument && m_navigationAwayCallback)
        m_navigationAwayCallback();
    m_pendingStack = std::move(next);
}

void RmlUiManager::RequestLoadDocument(std::string path) {
    UI::ScreenStack next;
    next.Replace(std::move(path));
    QueueScreen(std::move(next));
}

void RmlUiManager::PushScreen(const std::string& path, const std::string& focus) {
    auto next = m_stack;
    const auto* current = m_context ? m_context->GetFocusElement() : nullptr;
    next.Push(path, focus.empty() && current ? current->GetId() : focus);
    QueueScreen(std::move(next));
}

void RmlUiManager::ReplaceScreen(const std::string& path) {
    auto next = m_stack;
    next.Replace(path);
    QueueScreen(std::move(next));
}

bool RmlUiManager::Back() {
    if (std::exchange(m_hudGrabbed, false))
        return true; // Put the picked-up element down first.
    auto next = m_stack;
    const auto* screen = m_documents.Widgets().Find(m_activeDocument);
    if (!next.Pop()) {
        if (!screen || screen->back.empty())
            return false;
        next.Replace(screen->back);
    }
    if ((m_activeDocument == "settings.rml" || m_activeDocument == UI::kHudLayoutDocument) &&
        m_settingsBridge.Save)
        m_settingsSaveFailed = !m_settingsBridge.Save();
    QueueScreen(std::move(next));
    return true;
}

Rml::Element* RmlUiManager::HostedElement(const std::string& id) const {
    const auto* screen = m_documents.Widgets().Find(m_activeDocument);
    if (!m_context || !screen ||
        std::find(screen->elements.begin(), screen->elements.end(), id) == screen->elements.end())
        return nullptr;
    auto* doc = m_context->GetDocument(m_activeBodyId);
    return doc ? doc->GetElementById(id) : nullptr;
}

void RmlUiManager::ReloadActiveDocument() {
    if (!m_context || m_activeDocument.empty())
        return;
    // Drop cached stylesheets/templates so edited.rcss/.rml is re-read from disk.
    Rml::Factory::ClearStyleSheetCache();
    Rml::Factory::ClearTemplateCache();
    const std::string doc = m_activeDocument;
    LoadDocument(doc, true);
}

// REMOVED: GetContext is now in the header.

// --- Private Implementation ---

void RmlUiManager::ProcessDocumentLoadRequest() {
    if (!m_pendingStack)
        return;
    auto next = std::move(*m_pendingStack);
    m_pendingStack.reset();
    const auto target = next.Current();
    LoadDocument(target.path);
    if (m_activeDocument != target.path)
        return;
    const bool transition = !m_stack.Current().path.empty() &&
                            m_stack.Current().path != target.path &&
                            (m_stack.HasParent() || next.HasParent());
    const bool returning = m_stack.Depth() > next.Depth();
    m_stack = std::move(next);
    const auto* screen = m_documents.Widgets().Find(target.path);
    auto* doc = m_context->GetDocument(m_activeBodyId);
    if (doc && screen) {
        if (transition && !Filesystem::capture_content_paths().active() &&
            !doc->IsClassSet("reduced-motion"))
            doc->SetClass(returning ? "screen-return" : "screen-enter", true);
        const auto& id = target.focus.empty() ? screen->first_focus : target.focus;
        if (!id.empty())
            if (auto* element = doc->GetElementById(id))
                element->Focus(true);
    }
}

void RmlUiManager::LoadDocument(const std::string& rml_path, bool reload) {
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::DocumentLoad);
    if (!m_context || (!reload && rml_path == m_activeDocument))
        return;

    const auto path = m_documents.DocumentPath(rml_path);
    if (path.empty())
        return;
    Rml::ElementDocument* document = m_context->LoadDocument(path);
    // RmlUi can return an empty document after a parse failure.
    if (!document || document->GetNumChildren() == 0) {
        if (document)
            document->Close();
        LUMINUMBRA_CORE_ERROR("Failed to load RML document: {}", rml_path);
        return;
    }

    ++m_documentGeneration;
    if (m_savedWorldScan)
        m_savedWorldScan->Cancel();
    m_worldScanPending = false;
    m_pendingPresetOverwrite.reset();
    // Retire existing documents only after the replacement loads (except the debugger).
    for (int i = m_context->GetNumDocuments() - 1; i >= 0; --i) {
        Rml::ElementDocument* doc = m_context->GetDocument(i);
        if (doc && doc != document && doc->GetId().find("rmlui-debug") == Rml::String::npos) {
            doc->Close();
        }
    }

    m_activeDocument = rml_path;
    m_activeBodyId = document->GetId();
    m_hudStyles.clear();
    m_selectedWorldId.clear();
    ApplyBackdropClass(document);
    if (auto* version = document->GetElementById("version_label"))
        version->SetInnerRML(std::string(luminumbra::core::kEngineVersion));
    if (document->GetId() == "world_selection")
        StartWorldScan(document);
    BindEventListeners(document);
    m_screenText.Apply(*document);
    document->Show();
    ApplyTheme();
    if (m_settingsSaveFailed) {
        ShowMessage("Settings could not be saved. Reopen settings for details.");
        m_settingsSaveFailed = false;
    }
    if (reload)
        LUMINUMBRA_CORE_INFO("UI hot-reloaded: {}", rml_path);
}

void RmlUiManager::ApplyStandingMessage() {
    if (m_standingMessage.empty() || m_notificationUntil > 0)
        return;
    const auto encoded = Rml::StringUtilities::EncodeRml(m_standingMessage);
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (auto* note = document->GetElementById("notification")) {
            note->SetClass("hidden", false);
            auto* text = document->GetElementById("notification_text");
            if (text && text->GetInnerRML() != encoded)
                text->SetInnerRML(encoded);
        }
    }
}

void RmlUiManager::SetStandingMessage(const std::string& message) {
    if (message == m_standingMessage)
        return;
    m_standingMessage = message;
    if (m_context && message.empty() && m_notificationUntil == 0) {
        for (int i = 0; i < m_context->GetNumDocuments(); ++i)
            if (auto* note = m_context->GetDocument(i)->GetElementById("notification"))
                note->SetClass("hidden", true);
    }
}

void RmlUiManager::ShowMessage(const std::string& message) {
    if (!m_context)
        return;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (auto* note = document->GetElementById("notification")) {
            m_notificationUntil = m_systemInterface.GetElapsedTime() + 7.0;
            note->SetClass("hidden", false);
            if (auto* text = document->GetElementById("notification_text"))
                text->SetInnerRML(Rml::StringUtilities::EncodeRml(message));
        }
    }
}

void RmlUiManager::StartWorldScan(Rml::ElementDocument* document) {
    if (auto* load = document->GetElementById("load_selected_btn"))
        load->SetAttribute("disabled", "");
    auto scan = m_actions.Find(GameUi::kListWorlds);
    if (!scan) {
        Persistence::SavedWorldCatalog unavailable;
        unavailable.error = "Saved worlds are unavailable: no save location is configured.";
        PopulateWorlds(document, unavailable);
        return;
    }
    m_worldScanPending = true;
    document->SetAttribute("data-worlds-pending", "true");
    if (auto* items = document->GetElementById("world_list_items"))
        items->SetInnerRML("");
    if (auto* empty = document->GetElementById("no_worlds"))
        empty->SetClass("hidden", true);
    if (auto* status = document->GetElementById("world_list_status")) {
        status->SetInnerRML("Validating saved worlds…");
        status->SetClass("hidden", false);
    }
    if (!m_savedWorldScan)
        m_savedWorldScan = std::make_unique<Persistence::AsyncSavedWorldCatalog>();
    m_savedWorldScan->Request(std::move(scan));
}

void RmlUiManager::PollWorldScan() {
    if (!m_worldScanPending || !m_savedWorldScan)
        return;
    auto catalog = m_savedWorldScan->Poll();
    if (!catalog)
        return;
    m_worldScanPending = false;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (document->GetId() == "world_selection") {
            document->RemoveAttribute("data-worlds-pending");
            PopulateWorlds(document, *catalog);
            BindWorldItems(document);
            break;
        }
    }
}

void RmlUiManager::PopulateWorlds(Rml::ElementDocument* document,
                                  const Persistence::SavedWorldCatalog& catalog) {
    auto* items = document->GetElementById("world_list_items");
    if (!items)
        return;
    items->SetInnerRML("");
    if (auto* empty = document->GetElementById("no_worlds"))
        empty->SetClass("hidden", !catalog.worlds.empty() || !catalog.error.empty());
    if (auto* status = document->GetElementById("world_list_status")) {
        status->SetInnerRML(Rml::StringUtilities::EncodeRml(catalog.error));
        status->SetClass("hidden", catalog.error.empty());
    }
    for (const auto& world : catalog.worlds) {
        auto item = document->CreateElement("button");
        item->SetClassNames("list-item");
        item->SetAttribute("data-world-id", world.metadata.worldId);
        item->SetAttribute("data-world-error", world.error);
        item->SetClass("unavailable", !world.error.empty());
        std::string description;
        if (world.error.empty()) {
            description = world.metadata.worldType + " · seed " + world.metadata.seed;
            const auto created = world.metadata.creationTime;
            if (const auto* time = std::localtime(&created)) {
                char date[32]{};
                if (std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M", time))
                    description += " · created " + std::string(date);
            }
            if (!world.payloads_verified)
                description += " · payloads unverified; checked when opened";
        } else {
            description = world.error;
        }
        item->SetInnerRML("<h3 class=\"list-item-title\">" +
                          Rml::StringUtilities::EncodeRml(world.metadata.name) +
                          "</h3><p class=\"list-item-description\">" +
                          Rml::StringUtilities::EncodeRml(description) + "</p>");
        items->AppendChild(std::move(item));
    }
}

void RmlUiManager::AddClickSoundListener(Rml::Element* element,
                                         std::function<void(Rml::Event&)> callback) {
    if (element) {
        element->AddEventListener(
            "click", new LambdaEventListener([this, cb = std::move(callback)](Rml::Event& event) {
                if (m_audioManager)
                    m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                if (cb)
                    cb(event);
            }));
        element->AddEventListener("mouseover", new LambdaEventListener([this](Rml::Event&) {
                                      if (m_audioManager)
                                          m_audioManager->PlayOneShot2D("ui_button_hover",
                                                                        BusId::Ui);
                                  }));
    }
}

void RmlUiManager::BindWorldItems(Rml::ElementDocument* document) {
    Rml::ElementList world_items;
    document->GetElementsByClassName(world_items, "list-item");
    for (Rml::Element* item : world_items) {
        if (!item) {
            continue;
        }
        AddClickSoundListener(item, [this, document](Rml::Event& event) {
            Rml::Element* selected = event.GetTargetElement();
            while (selected && selected->GetAttribute<Rml::String>("data-world-id", "").empty()) {
                selected = selected->GetParentNode();
            }
            if (!selected) {
                return;
            }

            Rml::ElementList all_items;
            document->GetElementsByClassName(all_items, "list-item");
            for (Rml::Element* item_to_clear : all_items) {
                if (item_to_clear) {
                    item_to_clear->RemoveAttribute("data-selected");
                    item_to_clear->SetClass("selected", false);
                }
            }

            m_selectedWorldId = selected->GetAttribute<Rml::String>("data-world-id", "");
            selected->SetAttribute("data-selected", "true");
            selected->SetClass("selected", true);
            const auto error = selected->GetAttribute<Rml::String>("data-world-error", "");
            if (auto* load_button = document->GetElementById("load_selected_btn")) {
                if (error.empty()) {
                    load_button->RemoveAttribute("disabled");
                } else {
                    load_button->SetAttribute("disabled", "");
                    m_selectedWorldId.clear();
                }
            }
            if (auto* note = document->GetElementById("notification"))
                note->SetClass("hidden", error.empty());
            if (!error.empty())
                ShowMessage(error);
        });
    }
}

void RmlUiManager::BindEventListeners(Rml::ElementDocument* document) {
    Rml::ElementList links;
    document->GetElementsByTagName(links, "button");
    for (auto* element : links) {
        const auto action = element->GetAttribute<Rml::String>("data-ui-action", "");
        if (!action.empty()) {
            UI::ButtonEvent payload{m_activeDocument,
                                    element->GetId(),
                                    element->GetAttribute<Rml::String>("data-value", "")};
            AddClickSoundListener(element, [this, action, payload](Rml::Event& event) {
                if (event.GetCurrentElement()->HasAttribute("disabled"))
                    return;
                m_actions.Dispatch(UI::ActionKey<UI::ButtonCallback>{action}, payload);
            });
            continue;
        }
        const auto target = element->GetAttribute<Rml::String>("data-screen", "");
        if (!target.empty())
            AddClickSoundListener(element, [this, target, id = element->GetId()](Rml::Event&) {
                PushScreen(target, id);
            });
    }
    if (auto* e = document->GetElementById("back_btn"); e && !e->HasAttribute("data-ui-action"))
        AddClickSoundListener(e, [this](Rml::Event&) { Back(); });
    if (auto* e = document->GetElementById("quit_btn");
        e && m_activeDocument == "main_menu.rml" && !e->HasAttribute("data-ui-action"))
        AddClickSoundListener(e, [this](Rml::Event&) {
            if (m_navigationAwayCallback)
                m_navigationAwayCallback();
            glfwSetWindowShouldClose(this->m_window, true);
        });
    // Pause menu (pause.rml): route resume / quit-to-menu back to main_client (it owns cursor +
    // state).
    if (document->GetId() == "pause") {
        for (const auto& [id, action] : {std::pair{"resume_btn", "resume"},
                                         std::pair{"free_camera_btn", "freecamera"},
                                         std::pair{"quit_menu_btn", "quit"}}) {
            if (auto* button = document->GetElementById(id);
                button && !button->HasAttribute("data-ui-action"))
                AddClickSoundListener(button, [this, command = action](Rml::Event&) {
                    m_actions.Dispatch(GameUi::kPause, command);
                });
        }
    }

    // settings.rml: populate widgets from current settings, then wire live change + Apply.
    BindSettingsListeners(document);
    BindHudEditor(document);

    if (document->GetId() == "world_selection" || document->GetId() == "world_creation")
        BindWorldListeners(document);
}

void RmlUiManager::BindWorldListeners(Rml::ElementDocument* document) {
    if (auto* load_button = document->GetElementById("load_selected_btn")) {
        AddClickSoundListener(load_button, [this](Rml::Event&) {
            const auto m_loadWorldCallback = m_actions.Find(GameUi::kLoadWorld);
            if (m_loadWorldCallback && !m_selectedWorldId.empty()) {
                m_loadWorldCallback(m_selectedWorldId);
            }
        });
    }

    if (document->GetId() == "world_creation") {
        m_characterPicker = std::make_shared<UI::CharacterPicker>();
        if (const auto options = m_actions.Find(GameUi::kCharacterOptions))
            m_characterPicker->Reset(options());
        UI::BindCharacter(
            *document,
            m_characterPicker,
            [this] {
                if (m_audioManager)
                    m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
            },
            [this](float pixels) { m_characterDrag += pixels; });
    }

    if (auto* e = document->GetElementById("create_btn")) {
        AddClickSoundListener(e, [this](Rml::Event& event) {
            if (const auto create = m_actions.Find(GameUi::kCreateWorld)) {
                auto* doc = event.GetTargetElement()->GetOwnerDocument();
                Rml::Element* name_input = doc->GetElementById("world_name");
                Rml::Element* seed_input = doc->GetElementById("world_seed");
                Rml::Element* type_select = doc->GetElementById("world_type");
                std::string name = ReadFormControlValue(name_input, "New World");
                std::string seed = ReadFormControlValue(seed_input, "");
                std::string type = ReadFormControlValue(type_select, "default");
                // The character shown is the one the new world begins as.
                if (m_characterPicker && m_characterPicker->Shown()) {
                    const auto choose = m_actions.Find(GameUi::kChooseCharacter);
                    if (choose && !choose(m_characterPicker->Shown()->id))
                        LUMINUMBRA_CORE_WARN(
                            "The character was not kept; the world begins as before");
                }
                // Gather the customize-form overrides; the host merges them onto the base preset.
                create(name, seed, type, CollectWorldGenParams(doc));
            }
        });
    }

    // Landscape preset chips (world_creation): clicking a chip selects it, drives the hidden
    // #world_type select that create_btn reads, and re-seeds the customize form from that preset.
    ListWorldTypes(document);
    {
        Rml::ElementList chips;
        document->GetElementsByClassName(chips, "preset-chip");
        for (Rml::Element* chip : chips) {
            AddClickSoundListener(chip, [this, document](Rml::Event& event) {
                Rml::Element* c = event.GetTargetElement();
                while (c && c->GetAttribute<Rml::String>("data-preset", "").empty())
                    c = c->GetParentNode();
                if (!c)
                    return;
                Rml::ElementList all;
                document->GetElementsByClassName(all, "preset-chip");
                for (Rml::Element* x : all)
                    x->SetClass("selected", false);
                c->SetClass("selected", true);
                const std::string preset = c->GetAttribute<Rml::String>("data-preset", "default");
                if (auto* sel = document->GetElementById("world_type")) {
                    if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(sel))
                        fc->SetValue(preset);
                }
                this->SeedWorldGenParams(document, preset);
            });
        }
    }

    // Customize section: expand/collapse the advanced worldgen params.
    if (auto* toggle = document->GetElementById("customize_toggle")) {
        toggle->AddEventListener(
            "click", new LambdaEventListener([this, document](Rml::Event&) {
                if (m_audioManager)
                    m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                auto* body = document->GetElementById("customize_body");
                const bool collapsed = body && body->IsClassSet("collapsed");
                if (body)
                    body->SetClass("collapsed", !collapsed);
                if (auto* caret = document->GetElementById("customize_caret")) {
                    caret->SetInnerRML(collapsed ? "&#8211;"
                                                 : "+"); // "–" when open, "+" when closed
                }
            }));
    }

    // advanced-param TAB strip. Clicking a tab chip activates its pane
    // (and only its pane), so the long advanced column is split into terrain /
    // water / biomes / features groups shown one at a time (cuts the scroll).
    {
        Rml::ElementList tabs;
        document->GetElementsByClassName(tabs, "param-tab");
        for (Rml::Element* tab : tabs) {
            AddClickSoundListener(tab, [document](Rml::Event& event) {
                Rml::Element* t = event.GetTargetElement();
                while (t && t->GetAttribute<Rml::String>("data-tab", "").empty())
                    t = t->GetParentNode();
                if (!t)
                    return;
                const std::string which = t->GetAttribute<Rml::String>("data-tab", "");
                Rml::ElementList all_tabs;
                document->GetElementsByClassName(all_tabs, "param-tab");
                for (Rml::Element* x : all_tabs)
                    x->SetClass("active", x->GetAttribute<Rml::String>("data-tab", "") == which);
                Rml::ElementList panes;
                document->GetElementsByClassName(panes, "param-pane");
                for (Rml::Element* p : panes)
                    p->SetClass("active", p->GetAttribute<Rml::String>("data-pane", "") == which);
            });
        }
    }

    // Worldgen sliders: live-update the adjacent.param-value label as they move.
    {
        Rml::ElementList sliders;
        document->GetElementsByClassName(sliders, "worldgen-param");
        for (Rml::Element* el : sliders) {
            if (el->GetAttribute<Rml::String>("data-type", "") == "bool")
                continue;
            el->AddEventListener("change", new LambdaEventListener([](Rml::Event& ev) {
                                     Rml::Element* slider = ev.GetTargetElement();
                                     if (!slider || !slider->GetParentNode())
                                         return;
                                     Rml::ElementList vals;
                                     slider->GetParentNode()->GetElementsByClassName(vals,
                                                                                     "param-value");
                                     if (!vals.empty())
                                         vals[0]->SetInnerRML(ReadFormControlValue(slider, ""));
                                 }));
        }
    }

    //  semantic-knob sliders — live-update the adjacent
    //.knob-value label (the host reads the knob positions each frame to drive
    // the engine KnobLayer + the live preview rebuild).
    {
        Rml::ElementList kslid;
        document->GetElementsByClassName(kslid, "worldgen-knob");
        for (Rml::Element* el : kslid) {
            el->AddEventListener("change", new LambdaEventListener([](Rml::Event& ev) {
                                     Rml::Element* slider = ev.GetTargetElement();
                                     if (!slider || !slider->GetParentNode())
                                         return;
                                     Rml::ElementList vals;
                                     slider->GetParentNode()->GetElementsByClassName(vals,
                                                                                     "knob-value");
                                     if (!vals.empty())
                                         vals[0]->SetInnerRML(ReadFormControlValue(slider, "0.5"));
                                 }));
        }
    }

    // Save a new preset without replacement. An existing slug needs explicit
    // overwrite consent, bound to the name shown when the modal opens.
    if (auto* save_btn = document->GetElementById("save_preset_btn")) {
        AddClickSoundListener(save_btn, [this, document](Rml::Event&) {
            if (!m_actions.Find(GameUi::kSavePreset))
                return;
            const std::string name =
                ReadFormControlValue(document->GetElementById("save_preset_name"), "");
            m_pendingPresetOverwrite.reset();
            if (const auto exists = m_actions.Find(GameUi::kPresetExists); exists && exists(name)) {
                m_pendingPresetOverwrite = name;
                // Show the overwrite-confirm modal; the confirm button commits the save.
                if (auto* modal = document->GetElementById("preset_overwrite_modal"))
                    modal->SetClass("hidden", false);
                if (auto* label = document->GetElementById("preset_overwrite_name"))
                    label->SetInnerRML(Rml::StringUtilities::EncodeRml(name));
                return;
            }
            this->CommitSavePreset(document, name);
        });
    }

    // Overwrite-confirm modal: confirm commits the (overwriting) save; cancel just dismisses.
    if (auto* confirm = document->GetElementById("confirm_overwrite_btn")) {
        AddClickSoundListener(confirm, [this, document](Rml::Event&) {
            if (auto* modal = document->GetElementById("preset_overwrite_modal"))
                modal->SetClass("hidden", true);
            if (!m_pendingPresetOverwrite)
                return;
            const std::string name = *m_pendingPresetOverwrite;
            m_pendingPresetOverwrite.reset();
            this->CommitSavePreset(document, name, true);
        });
    }
    if (auto* cancel = document->GetElementById("cancel_overwrite_btn")) {
        AddClickSoundListener(cancel, [this, document](Rml::Event&) {
            m_pendingPresetOverwrite.reset();
            if (auto* modal = document->GetElementById("preset_overwrite_modal"))
                modal->SetClass("hidden", true);
        });
    }

    // Rename the currently-selected USER preset to the typed name. Curated presets have no
    // user-type id, so the renamer no-ops on them. Confirm/cancel reuse the rename flow inline.
    if (auto* rename_btn = document->GetElementById("rename_preset_btn")) {
        AddClickSoundListener(rename_btn, [this, document](Rml::Event&) {
            const auto renamePreset = m_actions.Find(GameUi::kRenamePreset);
            if (!renamePreset)
                return;
            const std::string worldType =
                ReadFormControlValue(document->GetElementById("world_type"), "default");
            const std::string newName =
                ReadFormControlValue(document->GetElementById("save_preset_name"), "");
            if (worldType.rfind("user_", 0) != 0) {
                ShowMessage("Select a saved preset to rename");
                return;
            }
            if (newName.empty()) {
                ShowMessage("Enter a new name");
                return;
            }
            const std::string renamed = renamePreset(worldType, newName);
            if (renamed.empty()) {
                ShowMessage("Could not rename preset; choose an unused name or check file access");
                return;
            }
            ShowMessage("Preset renamed");
            // Point #world_type at the (possibly new) id and refresh the chip row.
            if (auto* sel = document->GetElementById("world_type")) {
                if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(sel))
                    fc->SetValue(renamed);
            }
            this->PopulateUserPresets(document);
        });
    }

    // Delete-confirm modal: confirm deletes the pending preset; cancel dismisses.
    if (auto* confirm = document->GetElementById("confirm_delete_preset_btn")) {
        AddClickSoundListener(confirm, [this, document](Rml::Event&) {
            Rml::Element* modal = document->GetElementById("preset_delete_modal");
            const std::string worldType =
                modal ? modal->GetAttribute<Rml::String>("data-pending", "") : "";
            if (modal)
                modal->SetClass("hidden", true);
            const auto deletePreset = m_actions.Find(GameUi::kDeletePreset);
            if (!deletePreset || worldType.empty())
                return;
            const bool ok = deletePreset(worldType);
            ShowMessage(ok ? "Preset deleted" : "Could not delete preset");
            if (ok)
                this->PopulateUserPresets(document);
        });
    }
    if (auto* cancel = document->GetElementById("cancel_delete_preset_btn")) {
        AddClickSoundListener(cancel, [document](Rml::Event&) {
            if (auto* modal = document->GetElementById("preset_delete_modal"))
                modal->SetClass("hidden", true);
        });
    }

    //  live-preview weather pills. Clicking one selects it (the
    // host reads.preview-weather.selected each frame and drives set_weather).
    {
        Rml::ElementList pills;
        document->GetElementsByClassName(pills, "preview-weather");
        for (Rml::Element* pill : pills) {
            AddClickSoundListener(pill, [document](Rml::Event& event) {
                Rml::Element* p = event.GetTargetElement();
                while (p && p->GetAttribute<Rml::String>("data-weather", "").empty())
                    p = p->GetParentNode();
                if (!p)
                    return;
                Rml::ElementList all;
                document->GetElementsByClassName(all, "preview-weather");
                for (Rml::Element* x : all)
                    x->SetClass("selected", false);
                p->SetClass("selected", true);
            });
        }
    }
    // Live-preview reset-view: a marker class the host polls + clears (orbit reset
    // lives host-side in WorldgenPreview). Toggling.reset-pending signals it.
    if (auto* reset = document->GetElementById("preview_reset_btn")) {
        AddClickSoundListener(reset, [](Rml::Event& event) {
            if (Rml::Element* e = event.GetTargetElement())
                e->SetClass("reset-pending", true);
        });
    }

    // If this is the create-world screen, seed the customize form from the selected preset and
    // list any saved user presets as chips.
    if (document->GetElementById("customize_body")) {
        std::string preset = "default";
        Rml::ElementList chips;
        document->GetElementsByClassName(chips, "preset-chip");
        for (Rml::Element* c : chips) {
            if (c->IsClassSet("selected")) {
                preset = c->GetAttribute<Rml::String>("data-preset", "default");
                break;
            }
        }
        SeedWorldGenParams(document, preset);
        PopulateUserPresets(document);
    }
}

void RmlUiManager::SeedWorldGenParams(Rml::ElementDocument* document,
                                      const std::string& worldType) {
    const auto readParam = m_actions.Find(GameUi::kReadParam);
    if (!document || !readParam)
        return;

    //  seed the semantic knobs from the preset's persisted knob
    // layer (path convention "knob.<id>"). A curated preset has none -> the
    // getter returns "" and the knob keeps its NEUTRAL 0.5 (never inverse-lerped).
    Rml::ElementList knobs;
    document->GetElementsByClassName(knobs, "worldgen-knob");
    for (Rml::Element* el : knobs) {
        const std::string id = el->GetAttribute<Rml::String>("data-knob", "");
        if (id.empty())
            continue;
        const std::string value = readParam(worldType, "knob." + id);
        const std::string v = value.empty() ? std::string("0.5") : value;
        if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(el)) {
            fc->SetValue(v);
            if (el->GetParentNode()) {
                Rml::ElementList vals;
                el->GetParentNode()->GetElementsByClassName(vals, "knob-value");
                if (!vals.empty())
                    vals[0]->SetInnerRML(v);
            }
        }
    }

    Rml::ElementList controls;
    document->GetElementsByClassName(controls, "worldgen-param");
    for (Rml::Element* el : controls) {
        const std::string path = el->GetAttribute<Rml::String>("data-path", "");
        const std::string type = el->GetAttribute<Rml::String>("data-type", "float");
        if (path.empty())
            continue;
        auto read = [&]() -> std::string {
            if (type == "bool")
                return el->IsClassSet("on") ? "true" : "false";
            return ReadFormControlValue(el, "");
        };
        if (!el->HasAttribute("data-initial-value"))
            el->SetAttribute("data-initial-value", read());
        std::string value = readParam(worldType, path);
        if (value.empty())
            value = el->GetAttribute<Rml::String>("data-initial-value", "");
        if (type == "bool") {
            el->SetClass("on", value == "true" || value == "1");
        } else if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(el)) {
            fc->SetValue(value);
            // Mirror into the adjacent value label.
            if (el->GetParentNode()) {
                Rml::ElementList vals;
                el->GetParentNode()->GetElementsByClassName(vals, "param-value");
                if (!vals.empty())
                    vals[0]->SetInnerRML(value);
            }
        }
        // Read back RmlUi's formatted value, including any slider rounding.
        el->SetAttribute("data-seeded-value", read());
    }
}

void RmlUiManager::ListWorldTypes(Rml::ElementDocument* document) {
    auto* row = document->GetElementById("world_type_chips");
    auto* select =
        dynamic_cast<Rml::ElementFormControlSelect*>(document->GetElementById("world_type"));
    const auto types = UI::FindWorldTypes(m_documents.ResolveFile("worlds/atlas/presets"));
    if (!row || types.empty())
        return; // the authored chips stay
    while (row->GetNumChildren() > 0)
        row->RemoveChild(row->GetChild(0));
    if (select)
        select->RemoveAll();
    for (const auto& type : types) {
        const auto label = Rml::StringUtilities::EncodeRml(type.label);
        auto chip = document->CreateElement("span");
        if (!chip)
            continue;
        chip->SetClassNames(type.id == "default" ? "preset-chip selected" : "preset-chip");
        chip->SetAttribute("data-preset", type.id);
        chip->SetInnerRML(label);
        if (type.experimental) {
            // A small tag inside the chip, like the delete control of a player's own chip. Its
            // English text is translated through the catalog (key world_creation.experimental).
            if (auto tag = document->CreateElement("span")) {
                tag->SetClassNames("preset-tag");
                tag->SetInnerRML("Experimental");
                chip->AppendChild(std::move(tag));
            }
        }
        row->AppendChild(std::move(chip));
        if (select)
            select->Add(label, type.id);
    }
    if (select)
        select->SetValue("default");
}

void RmlUiManager::PopulateUserPresets(Rml::ElementDocument* document) {
    const auto listPresets = m_actions.Find(GameUi::kListPresets);
    if (!document || !listPresets)
        return;
    Rml::Element* row = document->GetElementById("user_presets_row");
    if (!row)
        return;
    // Rebuild from scratch (avoids duplicates on re-entry).
    while (row->GetNumChildren() > 0)
        row->RemoveChild(row->GetChild(0));

    for (const auto& [name, type] : listPresets()) {
        Rml::ElementPtr chip = document->CreateElement("span");
        if (!chip)
            continue;
        chip->SetClassNames("preset-chip user-preset-chip");
        chip->SetAttribute("data-preset", type);
        chip->SetInnerRML(Rml::StringUtilities::EncodeRml(name));
        // A small delete affordance per user chip (curated chips have none). The id encodes
        // the preset type so the e2e can target a specific chip's delete control.
        Rml::ElementPtr delete_control = document->CreateElement("span");
        if (delete_control) {
            delete_control->SetClassNames("preset-delete");
            delete_control->SetId("del_" + type);
            delete_control->SetAttribute("data-delete", type);
            delete_control->SetInnerRML("&#10005;"); // ✕
            chip->AppendChild(std::move(delete_control));
        }
        Rml::Element* added = row->AppendChild(std::move(chip));
        // Same behaviour as the curated chips: select + drive #world_type + re-seed the form.
        // A click on the inner delete control opens the delete-confirm modal instead.
        added->AddEventListener(
            "click", new LambdaEventListener([this, document](Rml::Event& event) {
                if (m_audioManager)
                    m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                Rml::Element* target = event.GetTargetElement();
                // Delete affordance: walk up looking for a data-delete before the chip's
                // data-preset.
                for (Rml::Element* t = target; t; t = t->GetParentNode()) {
                    const std::string del = t->GetAttribute<Rml::String>("data-delete", "");
                    if (!del.empty()) {
                        std::string disp = del;
                        if (const auto currentPresets = m_actions.Find(GameUi::kListPresets)) {
                            for (const auto& [n, ty] : currentPresets())
                                if (ty == del) {
                                    disp = n;
                                    break;
                                }
                        }
                        if (auto* modal = document->GetElementById("preset_delete_modal")) {
                            modal->SetClass("hidden", false);
                            modal->SetAttribute("data-pending", del);
                        }
                        if (auto* lbl = document->GetElementById("preset_delete_name"))
                            lbl->SetInnerRML(Rml::StringUtilities::EncodeRml(disp));
                        return;
                    }
                    if (!t->GetAttribute<Rml::String>("data-preset", "").empty())
                        break;
                }
                Rml::Element* c = target;
                while (c && c->GetAttribute<Rml::String>("data-preset", "").empty())
                    c = c->GetParentNode();
                if (!c)
                    return;
                Rml::ElementList all;
                document->GetElementsByClassName(all, "preset-chip");
                for (Rml::Element* x : all)
                    x->SetClass("selected", false);
                c->SetClass("selected", true);
                const std::string preset = c->GetAttribute<Rml::String>("data-preset", "default");
                if (auto* sel = document->GetElementById("world_type")) {
                    if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(sel))
                        fc->SetValue(preset);
                }
                this->SeedWorldGenParams(document, preset);
            }));
    }
}

void RmlUiManager::CommitSavePreset(Rml::ElementDocument* document,
                                    const std::string& name,
                                    bool overwrite_confirmed) {
    const auto m_worldPresetSaver = m_actions.Find(GameUi::kSavePreset);
    if (!document || !m_worldPresetSaver)
        return;
    const std::string baseType =
        ReadFormControlValue(document->GetElementById("world_type"), "default");
    const std::string saved =
        m_worldPresetSaver(name, baseType, CollectWorldGenParams(document), overwrite_confirmed);
    ShowMessage(saved.empty() ? "Could not save preset" : "Preset saved");
    if (!saved.empty())
        this->PopulateUserPresets(document);
}

// --- settings.rml support ---

void RmlUiManager::ApplyBackdropClass(Rml::ElementDocument* document) {
    document->SetClass("backdrop-off", m_backdropBlur.radius(1.0f) == 0.0f);
    document->SetClass("backdrop-half", m_backdropBlur.radius(1.0f) == 0.5f);
}

void RmlUiManager::SetBackdropBlurQuality(luminumbra::core::UiBlurQuality quality) {
    m_backdropBlur.set(quality);
    if (m_context) {
        for (int i = 0; i < m_context->GetNumDocuments(); ++i)
            ApplyBackdropClass(m_context->GetDocument(i));
    }
}

AudioControlState RmlUiManager::AudioControlsState() const {
    if (!m_context) {
        return {};
    }
    auto* document = m_context->GetDocument("settings");
    if (!document) {
        return {};
    }
    AudioControlState state;
    // Fixed bound: the three shipped volume controls, never the document tree.
    for (const char* id : {"setting_audio_master", "setting_audio_sfx", "setting_audio_music"}) {
        if (const auto* control =
                dynamic_cast<Rml::ElementFormControl*>(document->GetElementById(id))) {
            ++state.present;
            if (control->HasAttribute("disabled")) {
                ++state.disabled;
            }
        }
    }
    return state;
}

void RmlUiManager::RefreshGraphicsSettings() {
    if (m_context) {
        for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
            auto* document = m_context->GetDocument(i);
            if (document->GetId() == "settings")
                PopulateGraphicsForm(document);
        }
    }
}
namespace {

// Set a form control's value (works for <select>, <input type=range>, etc.).
void SetControlValue(Rml::Element* element, const std::string& value) {
    if (auto* control = dynamic_cast<Rml::ElementFormControl*>(element)) {
        control->SetValue(value);
    } else if (element) {
        element->SetAttribute("value", value);
    }
}

// Update the little "value" label next to a slider, if present.
void SetValueLabel(Rml::ElementDocument* doc,
                   const std::string& label_id,
                   const std::string& text) {
    if (auto* label = doc->GetElementById(label_id)) {
        label->SetInnerRML(text);
    }
}

std::string FormatFloat(float v, int decimals) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, static_cast<double>(v));
    return buf;
}

std::string FormatPercent(float v01) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(v01 * 100.0f + 0.5f));
    return buf;
}

} // namespace

bool RmlUiManager::SetThemeId(const std::string& id) {
    if (!m_context)
        return false;
    std::string bytes;
    if (!m_fileInterface.LoadFile("data/ui/themes.json", bytes))
        return false;
    const auto profile = nlohmann::json::parse(bytes, nullptr, false);
    if (!profile.is_object() || !profile.contains("schema_version") ||
        profile.at("schema_version") != 1 || !profile.contains("theme_id") ||
        !profile.at("theme_id").is_string() || !profile.contains("themes"))
        return false;
    UI::Theme theme;
    theme.id = id.empty() ? profile.at("theme_id").get<std::string>() : id;
    const auto& themes = profile.at("themes");
    if ((theme.id != "A" && theme.id != "B" && theme.id != "C") || !themes.contains(theme.id))
        return false;
    const auto& palette = themes.at(theme.id);
    for (auto& [key, value] : theme.colors) {
        if (!palette.contains(key) || !palette.at(key).is_string())
            return false;
        value = palette.at(key).get<std::string>();
        if (value.size() != 7 || value.front() != '#' ||
            value.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
            return false;
    }
    m_fileInterface.theme = UI::BuildAccessibleTheme(theme, m_colorVision, false);
    for (const std::string name : {"A", "B", "C"})
        m_context->ActivateTheme(name, name == CurrentTheme().id);
    if (ImGui::GetCurrentContext())
        Debug::ApplyDeveloperTheme(CurrentTheme(), m_assetRoot);
    Rml::Factory::ClearStyleSheetCache();
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* doc = m_context->GetDocument(i);
        if (doc && !doc->GetId().starts_with("rmlui-debug"))
            doc->ReloadStyleSheet();
    }
    return true;
}

void RmlUiManager::SetColorVision(const std::string& id) {
    if (!UI::ParseColorVisionPalette(id, m_colorVision))
        m_colorVision = UI::ColorVisionPalette::Default;
    // The current theme is rebuilt from its file with the new colours.
    (void)SetThemeId(CurrentTheme().id);
}

void RmlUiManager::SetLanguage(const std::string& tag) {
    m_screenText.SetLanguage(m_documents.ResolveFile("data/locales"), tag);
    for (int i = 0; m_context && i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (document && !document->GetId().starts_with("rmlui-debug"))
            m_screenText.Apply(*document);
    }
}

void RmlUiManager::ApplyTheme() {
    if (!m_context)
        return;
    const auto& bridge = m_settingsBridge;
    const float scale = bridge.GetTextScale ? bridge.GetTextScale() : 1.0f;
    const bool contrast = bridge.GetContrast && bridge.GetContrast();
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (!document || document->GetId().starts_with("rmlui-debug"))
            continue;
        document->SetProperty("font-size", std::to_string(scale * 16.0f) + "dp");
        document->SetClass("contrast", contrast);
        document->SetClass("large-type", scale > 1.1f);
        document->SetClass("reduced-motion", bridge.GetReducedMotion && bridge.GetReducedMotion());
    }
}

std::span<const UI::Parameter> RmlUiManager::SettingsSchema() const {
    if (const auto* screen = m_documents.Widgets().Find("settings.rml"))
        return screen->parameters;
    return {};
}

void RmlUiManager::GenerateSettings(Rml::ElementDocument* document) {
    const auto schema = SettingsSchema();
    std::vector<std::string> pages;
    std::map<std::string, std::string> rows;
    for (const auto& p : schema) {
        if (std::find(pages.begin(), pages.end(), p.page) == pages.end())
            pages.push_back(p.page);
        if (auto* authored = document->GetElementById(p.id)) {
            // Authored steppers and graphics/session annotations retain their layout.
            if (authored->GetAttribute<Rml::String>("type", "") == "range") {
                authored->SetAttribute("min", UI::Format(p.minimum));
                authored->SetAttribute("max", UI::Format(p.maximum));
                authored->SetAttribute("step", UI::Format(p.step));
            }
            continue;
        }
        auto& html = rows[p.page];
        html += "<div class=\"form-group settings-row\"><label for=\"" + p.id + "\">" +
                Rml::StringUtilities::EncodeRml(p.label);
        if (p.restart)
            html += " (restart required)";
        html += " <span class=\"settings-value\" id=\"" + p.id + "_value\"></span></label>";
        if (!p.choices.empty() || std::holds_alternative<bool>(p.initial)) {
            html += "<select class=\"form-control\" id=\"" + p.id + "\">";
            const auto choices =
                p.choices.empty() ? std::vector<std::string>{"on", "off"} : p.choices;
            for (std::size_t i = 0; i < choices.size(); ++i) {
                const auto& option = choices[i];
                const auto& shown = i < p.choice_labels.size() ? p.choice_labels[i] : option;
                html += "<option value=\"" + Rml::StringUtilities::EncodeRml(option) + "\">" +
                        (shown.empty() ? "Default" : Rml::StringUtilities::EncodeRml(shown)) +
                        "</option>";
            }
            html += "</select>";
        } else {
            html += "<input type=\"range\" class=\"form-control settings-slider\" id=\"" + p.id +
                    "\" min=\"" + UI::Format(p.minimum) + "\" max=\"" + UI::Format(p.maximum) +
                    "\" step=\"" + UI::Format(p.step) + "\" value=\"" + UI::Format(p.initial) +
                    "\" />";
        }
        html += "</div>";
    }
    const auto displayName = [](std::string name) {
        if (!name.empty() && name[0] >= 'a' && name[0] <= 'z')
            name[0] = static_cast<char>(name[0] - 'a' + 'A');
        return name;
    };
    std::string tabs;
    for (const auto& page : pages) {
        tabs += "<button id=\"tab_" + page + "\"><img class=\"icon\" src=\"glyph-" + page + "\"/>" +
                displayName(page) + "</button>";
        if (auto* fields = document->GetElementById("fields_" + page))
            fields->SetInnerRML(rows[page]);
    }
    if (auto* rows_host = document->GetElementById("keybind_rows"))
        rows_host->SetInnerRML(UI::ControlRowsRml());
    document->GetElementById("settings_tabs")->SetInnerRML(tabs);
    const auto select = [document, pages, displayName](const std::string& selected) {
        for (const auto& page : pages) {
            document->GetElementById("tab_" + page)->SetClass("selected", page == selected);
            if (auto* content = document->GetElementById("page_" + page))
                content->SetClass("hidden", page != selected);
        }
        document->GetElementById("settings_body")->SetScrollTop(0);
        if (auto* heading = document->GetElementById("section_title"))
            heading->SetInnerRML(displayName(selected));
    };
    for (const auto& page : pages)
        AddClickSoundListener(document->GetElementById("tab_" + page),
                              [select, page](Rml::Event&) { select(page); });
    select(pages.front());
}

UI::ParameterAccess RmlUiManager::SettingsAccess() {
    UI::ParameterAccess access;
    access.read = [this](const std::string& id) -> UI::Value {
        const auto& b = m_settingsBridge;
        if (const auto it = b.fields.find(id); it != b.fields.end() && it->second.read)
            return it->second.read(id);
        if (id == "setting_resolution" && b.GetResolution)
            return b.GetResolution();
        if (id == "setting_window_mode" && b.GetWindowMode)
            return b.GetWindowMode();
        if (id == "setting_vsync" && b.GetVSync)
            return b.GetVSync();
        if (id == "setting_frame_cap" && b.GetFrameCap)
            return std::to_string(b.GetFrameCap());
        if (id == "setting_fov" && b.GetFov)
            return static_cast<double>(b.GetFov());
        if (id == "setting_mouse_sensitivity" && b.GetMouseSensitivity)
            return static_cast<double>(b.GetMouseSensitivity());
        if (id == "setting_ui_scale" && b.GetUiScale)
            return static_cast<double>(b.GetUiScale());
        if (id == "setting_hud_scale")
            return static_cast<double>(HudState().scale);
        if (id == "setting_theme_id")
            return CurrentTheme().id;
        if (id == "setting_reduced_motion" && b.GetReducedMotion)
            return b.GetReducedMotion();
        if (id == "setting_text_scale" && b.GetTextScale)
            return static_cast<double>(b.GetTextScale());
        if (id == "setting_high_contrast" && b.GetContrast)
            return b.GetContrast();
        if (id == "setting_audio_master" && b.GetAudioMaster)
            return static_cast<double>(b.GetAudioMaster());
        if (id == "setting_audio_sfx" && b.GetAudioSfx)
            return static_cast<double>(b.GetAudioSfx());
        if (id == "setting_audio_music" && b.GetAudioMusic)
            return static_cast<double>(b.GetAudioMusic());
        if (id == "setting_audio_ambient" && b.GetAudioAmbient)
            return static_cast<double>(b.GetAudioAmbient());
        for (const auto& field : SettingsSchema())
            if (field.id == id)
                return field.initial;
        return false;
    };
    access.write = [this](const std::string& id, const UI::Value& next) {
        auto& b = m_settingsBridge;
        if (const auto it = b.fields.find(id); it != b.fields.end() && it->second.write)
            return it->second.write(id, next);
        if (id == "setting_resolution" && b.SetResolution)
            b.SetResolution(std::get<std::string>(next));
        if (id == "setting_window_mode" && b.SetWindowMode)
            b.SetWindowMode(std::get<std::string>(next));
        if (id == "setting_vsync" && b.SetVSync)
            b.SetVSync(std::get<bool>(next));
        if (id == "setting_frame_cap" && b.SetFrameCap) {
            int cap = 0;
            if (Core::ParseNumber(std::get<std::string>(next), cap) &&
                luminumbra::core::IsValidFrameCap(cap))
                b.SetFrameCap(cap);
        }
        if (id == "setting_fov" && b.SetFov)
            b.SetFov(static_cast<float>(std::get<double>(next)));
        if (id == "setting_mouse_sensitivity" && b.SetMouseSensitivity)
            b.SetMouseSensitivity(static_cast<float>(std::get<double>(next)));
        if (id == "setting_ui_scale" && b.SetUiScale)
            b.SetUiScale(static_cast<float>(std::get<double>(next)));
        if (id == "setting_hud_scale")
            HudState().scale = static_cast<float>(std::get<double>(next));
        if (id == "setting_theme_id") {
            const auto& theme = std::get<std::string>(next);
            if (CurrentTheme().id != theme && SetThemeId(theme) && b.SetThemeId)
                b.SetThemeId(theme);
        }
        if (id == "setting_reduced_motion" && b.SetReducedMotion)
            b.SetReducedMotion(std::get<bool>(next));
        if (id == "setting_text_scale" && b.SetTextScale)
            b.SetTextScale(static_cast<float>(std::get<double>(next)));
        if (id == "setting_high_contrast" && b.SetContrast)
            b.SetContrast(std::get<bool>(next));
        if (id == "setting_audio_master" && b.SetAudioMaster)
            b.SetAudioMaster(static_cast<float>(std::get<double>(next)));
        if (id == "setting_audio_sfx" && b.SetAudioSfx)
            b.SetAudioSfx(static_cast<float>(std::get<double>(next)));
        if (id == "setting_audio_music" && b.SetAudioMusic)
            b.SetAudioMusic(static_cast<float>(std::get<double>(next)));
        if (id == "setting_audio_ambient" && b.SetAudioAmbient)
            b.SetAudioAmbient(static_cast<float>(std::get<double>(next)));
        if (id == "setting_text_scale" || id == "setting_high_contrast" ||
            id == "setting_reduced_motion")
            ApplyTheme();
    };
    access.unavailable = [this](const std::string& id) -> std::string {
        if (const auto it = m_settingsBridge.fields.find(id); it != m_settingsBridge.fields.end()) {
            if (!it->second.read || !it->second.write)
                return "Setting service unavailable";
            if (it->second.unavailable) {
                if (auto reason = it->second.unavailable(id); !reason.empty())
                    return reason;
            }
        }
        if ((id == "setting_vsync" || id == "setting_frame_cap") &&
            m_settingsBridge.FramePacingOverridden && m_settingsBridge.FramePacingOverridden())
            return "Off for this measurement run";
        if (id.starts_with("setting_audio_"))
            return AudioUnavailableReason();
        return {};
    };
    return access;
}

void RmlUiManager::Checkpoint() {
    const auto access = SettingsAccess();
    m_checkpoint.clear();
    for (const auto& p : SettingsSchema())
        if (p.page != "graphics")
            m_checkpoint[p.id] = access.read(p.id);
    if (m_settingsBridge.GraphicsCheckpoint)
        m_settingsBridge.GraphicsCheckpoint(false);
    if (m_settingsBridge.ControlsCheckpoint)
        m_settingsBridge.ControlsCheckpoint(false);
}

void RmlUiManager::PopulateSettingsForm(Rml::ElementDocument* document) {
    if (!document)
        return;
    m_syncing = true;
    const SettingsBridge& b = m_settingsBridge;
    PopulateGraphicsForm(document);

    if (auto* toggle = document->GetElementById("perf_hud_toggle"))
        toggle->SetClass("on", !b.GetPerfHud || b.GetPerfHud());
    if (auto* help = document->GetElementById("developer_help")) {
        if (b.GetDeveloperHelp)
            help->SetInnerRML(Rml::StringUtilities::EncodeRml(b.GetDeveloperHelp()));
    }

    const auto access = SettingsAccess();
    for (const auto& field : SettingsSchema()) {
        if (field.page == "graphics")
            continue;
        PopulateSettingsField(document, field, access);
    }
    PopulateAudioStatus(document);
    // Custom widgets mirror the hidden controls: vsync toggle.on state, window-mode stepper
    // label, and each keybind chip filled from the live bindings.
    if (b.GetVSync) {
        if (auto* toggle = document->GetElementById("vsync_toggle"))
            toggle->SetClass("on", b.GetVSync());
    }
    if (b.GetWindowMode) {
        if (auto* val = document->GetElementById("window_mode_value"))
            val->SetInnerRML(b.GetWindowMode());
    }
    if (b.GetKeybind) {
        Rml::ElementList rows;
        document->GetElementsByClassName(rows, "keybind-rebind");
        for (Rml::Element* row : rows) {
            const std::string action = row->GetAttribute<Rml::String>("data-action", "");
            if (action.empty())
                continue;
            if (auto* chip = document->GetElementById("kb_" + action)) {
                const std::string label = b.GetKeybind(action);
                chip->SetInnerRML(Rml::StringUtilities::EncodeRml(label));
            }
            ShowPadBinding(document, action);
        }
    }
    if (b.GetKeybindStatus) {
        if (auto* status = document->GetElementById("keybind_status"))
            status->SetInnerRML(Rml::StringUtilities::EncodeRml(b.GetKeybindStatus()));
    }
    m_syncing = false;
}

void RmlUiManager::PopulateSettingsField(Rml::ElementDocument* document,
                                         const UI::Parameter& field,
                                         const UI::ParameterAccess& access) {
    const auto value = access.read(field.id);
    auto* control = document->GetElementById(field.id);
    SetControlValue(control, UI::Format(value));
    const auto reason = access.unavailable(field.id);
    if (control && !reason.empty()) {
        control->SetAttribute("disabled", "");
        SetValueLabel(document, field.id + "_value", Rml::StringUtilities::EncodeRml(reason));
        return;
    }
    if (control)
        control->RemoveAttribute("disabled");
    if (const auto* number = std::get_if<double>(&value)) {
        const float f = static_cast<float>(*number);
        SetValueLabel(document,
                      field.id + "_value",
                      field.page == "audio" || field.page == "accessibility"
                          ? FormatPercent(f)
                          : FormatFloat(f, field.id == "setting_fov" ? 0 : 3));
    } else if (field.page == "audio") {
        SetValueLabel(document, field.id + "_value", ""); // Clears an old reason.
    }
}

// A host without an audio manager can still edit saved levels through the bridge.
std::string RmlUiManager::AudioUnavailableReason() const {
    return m_audioManager ? m_audioManager->OutputUnavailableReason() : std::string();
}

void RmlUiManager::PopulateAudioStatus(Rml::ElementDocument* document) {
    m_audioReason = AudioUnavailableReason();
    if (auto* status = document->GetElementById("setting_audio_status"))
        status->SetInnerRML(!m_audioReason.empty()
                                ? Rml::StringUtilities::EncodeRml(m_audioReason) + "."
                            : m_audioManager ? "Audio playback enabled."
                                             : "Saved audio levels.");
}

// Devices come and go while the settings screen is open. Only the audio fields are
// refilled, so nothing else the player is editing changes.
void RmlUiManager::RefreshAudioSettings() {
    if (m_activeDocument != "settings.rml" || !m_audioManager ||
        AudioUnavailableReason() == m_audioReason)
        return;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (!document->GetElementById("setting_audio_status"))
            continue;
        const bool syncing = std::exchange(m_syncing, true);
        const auto access = SettingsAccess();
        for (const auto& field : SettingsSchema())
            if (field.page == "audio")
                PopulateSettingsField(document, field, access);
        PopulateAudioStatus(document);
        m_syncing = syncing;
    }
}

void RmlUiManager::PopulateGraphicsForm(Rml::ElementDocument* document) {
    if (m_populatingGraphics || !m_settingsBridge.GetGraphics)
        return;
    m_populatingGraphics = true;
    const auto display = m_settingsBridge.GetGraphics();
    const auto& values = display.effective.values;
    // Hardware identity and error text are data, never authored markup.
    SetValueLabel(
        document, "graphics_state", Rml::StringUtilities::EncodeRml(display.preset_label));
    if (auto* state = document->GetElementById("graphics_state"))
        state->SetClass("hidden",
                        display.preset_label == luminumbra::core::GraphicsPresetDisplayName(
                                                    display.effective.base_preset));
    SetValueLabel(document, "graphics_hardware", Rml::StringUtilities::EncodeRml(display.hardware));
    SetValueLabel(document, "graphics_status", Rml::StringUtilities::EncodeRml(display.status));
    SetControlValue(
        document->GetElementById("graphics_preset"),
        std::string(luminumbra::core::GraphicsPresetName(display.effective.base_preset)));
    const auto numeric = [&](const char* key, double value) {
        const std::string id = std::string("graphics_") + key;
        // Validated values are at most 3000; 32 bytes covers fixed-point text and sign.
        char buffer[32];
        const auto formatted =
            std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, 2);
        const std::string text(buffer, formatted.ptr);
        SetControlValue(document->GetElementById(id), text);
        SetValueLabel(document, id + "_value", text);
    };
    SetControlValue(document->GetElementById("graphics_texture_pool_mib"),
                    std::to_string(values.texture_pool_mib));
    SetControlValue(document->GetElementById("graphics_shared_tree_impostors"),
                    values.shared_tree_impostors ? "on" : "off");
    SetControlValue(document->GetElementById("graphics_texture_overlay"),
                    values.texture_overlay ? "on" : "off");
    SetControlValue(document->GetElementById("graphics_mip_debug"),
                    values.mip_debug ? "on" : "off");
    numeric("render_scale", values.render_scale);
    numeric("grass_density", values.grass_density);
    numeric("grass_fade_start_m", values.grass_fade_start_m);
    numeric("grass_fade_end_m", values.grass_fade_end_m);
    numeric("far_terrain_radius_m", values.far_terrain_radius_m);
    SetControlValue(document->GetElementById("graphics_shadow_resolution"),
                    std::to_string(values.shadow_resolution));
    SetControlValue(document->GetElementById("graphics_volumetric_quality"),
                    std::to_string(values.volumetric_quality));
    SetControlValue(document->GetElementById("graphics_bloom_quality"),
                    std::to_string(values.bloom_quality));
    SetControlValue(document->GetElementById("graphics_grass_enabled"),
                    values.grass_enabled ? "on" : "off");
    SetControlValue(document->GetElementById("graphics_terrain_near_refinement"),
                    values.terrain_near_refinement ? "on" : "off");
    SetControlValue(document->GetElementById("graphics_ui_blur"),
                    values.ui_blur == luminumbra::core::UiBlurQuality::Off    ? "off"
                    : values.ui_blur == luminumbra::core::UiBlurQuality::Half ? "half"
                                                                              : "full");
    for (const auto& [key, value] : GraphicsFeatureValues(display.features))
        SetControlValue(document->GetElementById("graphics_" + key), value);
    SetValueLabel(document,
                  "graphics_shadow_distance_value",
                  std::to_string(std::lround(display.features.shadow_distance_m)));
    SetControlValue(document->GetElementById("graphics_live_menu_preview"),
                    values.live_menu_preview ? "on" : "off");
    const auto enable = [](Rml::Element* element, bool enabled) {
        if (enabled)
            element->RemoveAttribute("disabled");
        else
            element->SetAttribute("disabled", "");
    };
    Rml::ElementList controls;
    document->GetElementsByClassName(controls, "graphics-control");
    for (auto* control : controls) {
        const auto key = control->GetAttribute<Rml::String>("data-key", "");
        const bool session = display.effective.session_overrides.contains(key);
        const auto found = display.rows.find(key);
        const GraphicsRow row = found == display.rows.end() ? GraphicsRow{} : found->second;
        enable(control, !session && !row.locked);
        if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(control)) {
            for (int index = 0; index < select->GetNumOptions(); ++index) {
                auto* option = select->GetOption(index);
                const auto value = option->GetAttribute<Rml::String>("value", "");
                enable(option,
                       std::ranges::find(row.unavailable_options, value) ==
                           row.unavailable_options.end());
            }
        }
        SetValueLabel(document,
                      "graphics_" + key + "_session",
                      session              ? " (session override)"
                      : row.reason.empty() ? ""
                                           : " " + Rml::StringUtilities::EncodeRml(row.reason));
    }
    const auto preset = display.rows.find("preset");
    SetValueLabel(document,
                  "graphics_preset_session",
                  preset == display.rows.end()
                      ? ""
                      : " " + Rml::StringUtilities::EncodeRml(preset->second.reason));
    m_populatingGraphics = false;
}

void RmlUiManager::ApplySettingFromElement(Rml::Element* element) {
    if (!element)
        return;
    const std::string id = element->GetId();
    if (id.starts_with("setting_audio_") && !AudioUnavailableReason().empty())
        return;
    const std::string value = ReadFormControlValue(element, "");
    SettingsBridge& b = m_settingsBridge;
    Rml::ElementDocument* doc = element->GetOwnerDocument();

    if (m_syncing)
        return;
    if (id.empty())
        return;
    if (id == "setting_vsync") {
        if (b.SetVSync && (value == "on" || value == "off" || value == "1" || value == "0" ||
                           value == "true" || value == "false"))
            b.SetVSync(value == "on" || value == "1" || value == "true");
    } else if (id == "setting_frame_cap") {
        // Match the complete token, rather than accepting numeric prefixes.
        if (b.SetFrameCap) {
            for (const int cap : luminumbra::core::kFrameCaps) {
                if (value == std::to_string(cap)) {
                    b.SetFrameCap(cap);
                    break;
                }
            }
        }
    } else {
        for (const auto& p : SettingsSchema()) {
            if (p.id != id)
                continue;
            auto next = p.Parse(value);
            if (next) {
                if (const auto* base = std::get_if<double>(&p.initial)) {
                    const auto read_slider = [&value](float fallback) {
                        float parsed = fallback;
                        Core::ParseNumber(value, parsed);
                        return parsed;
                    };
                    next = p.Normalize(static_cast<double>(read_slider(static_cast<float>(*base))));
                }
                SettingsAccess().write(id, *next);
                if (const auto* number = std::get_if<double>(&*next)) {
                    const float f = static_cast<float>(*number);
                    SetValueLabel(doc,
                                  id + "_value",
                                  p.page == "audio" || p.page == "accessibility"
                                      ? FormatPercent(f)
                                      : FormatFloat(f, id == "setting_fov" ? 0 : 3));
                }
            }
            break;
        }
    }
}

void RmlUiManager::BindSettingsListeners(Rml::ElementDocument* document) {
    if (!document || m_activeDocument != "settings.rml" || SettingsSchema().empty() ||
        !document->GetElementById("settings_tabs") || !document->GetElementById("settings_body"))
        return;
    // Only wire the settings screen.
    if (!document->GetElementById("setting_resolution") &&
        !document->GetElementById("apply_settings_btn")) {
        return;
    }

    GenerateSettings(document);
    Checkpoint();
    // Seed widgets from the current settings.
    PopulateSettingsForm(document);

    const auto edit_graphics = [this, document](const GraphicsEdit& edit) {
        if (m_populatingGraphics)
            return;
        if (m_settingsBridge.EditGraphics)
            m_settingsBridge.EditGraphics(edit);
        PopulateGraphicsForm(document);
    };
    if (auto* save = document->GetElementById("graphics_retry_save")) {
        AddClickSoundListener(save, [this](Rml::Event&) {
            if (m_settingsBridge.SaveGraphics)
                m_settingsBridge.SaveGraphics();
            RefreshGraphicsSettings();
        });
    }
    if (auto* preset = document->GetElementById("graphics_preset")) {
        preset->AddEventListener(
            "change", new LambdaEventListener([edit_graphics](Rml::Event& event) {
                GraphicsEdit edit;
                edit.kind = GraphicsEditKind::Preset;
                if (luminumbra::core::ParseGraphicsPreset(
                        ReadFormControlValue(event.GetTargetElement(), ""), edit.preset))
                    edit_graphics(edit);
            }));
    }
    for (const auto& [id, kind] : {std::pair{"graphics_reset", GraphicsEditKind::Reset},
                                   std::pair{"graphics_detect", GraphicsEditKind::DetectApply}}) {
        if (auto* button = document->GetElementById(id)) {
            AddClickSoundListener(button, [edit_graphics, kind](Rml::Event&) {
                GraphicsEdit edit;
                edit.kind = kind;
                edit_graphics(edit);
            });
        }
    }
    Rml::ElementList graphics_controls;
    document->GetElementsByClassName(graphics_controls, "graphics-control");
    for (auto* control : graphics_controls) {
        control->AddEventListener(
            "change", new LambdaEventListener([edit_graphics](Rml::Event& event) {
                auto* target = event.GetTargetElement();
                if (target->HasAttribute("disabled"))
                    return;
                GraphicsEdit edit;
                edit.kind = GraphicsEditKind::Override;
                edit.key = target->GetAttribute<Rml::String>("data-key", "");
                const auto text = ReadFormControlValue(target, "");
                if (IsGraphicsFeature(edit.key)) {
                    edit.kind = GraphicsEditKind::Feature;
                    edit.value = text;
                } else if (edit.key == "ui_blur") {
                    edit.value = text;
                } else if (edit.key == "grass_enabled" || edit.key == "terrain_near_refinement" ||
                           edit.key == "texture_overlay" || edit.key == "mip_debug" ||
                           edit.key == "shared_tree_impostors" || edit.key == "live_menu_preview") {
                    if (text != "on" && text != "off")
                        return;
                    edit.value = text == "on";
                } else {
                    double number = 0.0;
                    const auto parsed =
                        std::from_chars(text.data(), text.data() + text.size(), number);
                    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
                        return;
                    edit.value = number;
                }
                edit_graphics(edit);
            }));
    }

    // Live-apply every control on "change" (sliders, selects).
    for (const auto& field : SettingsSchema()) {
        if (field.page == "graphics")
            continue;
        const auto& control_id = field.id;
        if (auto* el = document->GetElementById(control_id)) {
            el->AddEventListener("change", new LambdaEventListener([this](Rml::Event& event) {
                                     this->ApplySettingFromElement(event.GetTargetElement());
                                 }));
        }
    }

    for (const auto& [id, defaults] :
         {std::pair{"settings_defaults", true}, std::pair{"settings_revert", false}}) {
        AddClickSoundListener(
            document->GetElementById(id), [this, document, defaults](Rml::Event&) {
                const auto access = SettingsAccess();
                for (const auto& field : SettingsSchema()) {
                    if (field.page != "graphics" && access.unavailable(field.id).empty())
                        access.write(field.id,
                                     defaults ? field.initial : m_checkpoint.at(field.id));
                }
                if (defaults && m_settingsBridge.EditGraphics) {
                    GraphicsEdit edit;
                    edit.kind = GraphicsEditKind::Preset;
                    edit.preset = luminumbra::core::GraphicsPreset::Ultra;
                    m_settingsBridge.EditGraphics(edit);
                    edit.kind = GraphicsEditKind::ResetFeatures;
                    m_settingsBridge.EditGraphics(edit);
                } else if (!defaults && m_settingsBridge.GraphicsCheckpoint)
                    m_settingsBridge.GraphicsCheckpoint(true);
                if (defaults && m_settingsBridge.ResetControls)
                    m_settingsBridge.ResetControls();
                if (!defaults && m_settingsBridge.ControlsCheckpoint)
                    m_settingsBridge.ControlsCheckpoint(true);
                PopulateSettingsForm(document);
            });
    }
    AddClickSoundListener(document->GetElementById("apply_settings_btn"), [this](Rml::Event&) {
        const bool saved = m_settingsBridge.Save && m_settingsBridge.Save();
        if (saved)
            Checkpoint();
        ShowMessage(saved ? "Settings saved" : "Save failed");
    });

    // --- Custom widgets that drive the hidden form controls (settings apply live + persist) ---
    if (auto* toggle = document->GetElementById("perf_hud_toggle")) {
        toggle->AddEventListener(
            "click", new LambdaEventListener([this, document](Rml::Event&) {
                const bool visible = !m_settingsBridge.GetPerfHud || m_settingsBridge.GetPerfHud();
                if (m_settingsBridge.SetPerfHud)
                    m_settingsBridge.SetPerfHud(
                        !visible); // Registry performs immediate persistence.
                if (auto* control = document->GetElementById("perf_hud_toggle"))
                    control->SetClass("on",
                                      m_settingsBridge.GetPerfHud && m_settingsBridge.GetPerfHud());
            }));
    }
    if (auto* open = document->GetElementById("open_developer_console")) {
        open->AddEventListener("click", new LambdaEventListener([this](Rml::Event&) {
                                   if (m_settingsBridge.OpenDeveloperConsole)
                                       m_settingsBridge.OpenDeveloperConsole();
                               }));
    }

    if (auto* help = document->GetElementById("developer_help_btn")) {
        help->AddEventListener("click", new LambdaEventListener([document](Rml::Event&) {
                                   if (auto* text = document->GetElementById("developer_help"))
                                       text->SetClass("hidden", !text->IsClassSet("hidden"));
                               }));
    }

    // vsync toggle: flip.on, mirror to hidden #setting_vsync, apply + save.
    if (auto* toggle = document->GetElementById("vsync_toggle")) {
        toggle->AddEventListener("click", new LambdaEventListener([this, document](Rml::Event&) {
                                     if (m_audioManager)
                                         m_audioManager->PlayOneShot2D("ui_button_click",
                                                                       BusId::Ui);
                                     auto* t = document->GetElementById("vsync_toggle");
                                     if (auto* sel = document->GetElementById("setting_vsync");
                                         sel && sel->HasAttribute("disabled"))
                                         return;
                                     const bool now_on = !(t && t->IsClassSet("on"));
                                     if (t)
                                         t->SetClass("on", now_on);
                                     if (auto* sel = document->GetElementById("setting_vsync")) {
                                         SetControlValue(sel, now_on ? "on" : "off");
                                         this->ApplySettingFromElement(sel);
                                     }
                                 }));
    }

    // window-mode stepper: cycle windowed/borderless/fullscreen, mirror to hidden select.
    auto cycle_window = [this, document](int dir) {
        static const char* kModes[] = {"windowed", "borderless", "fullscreen"};
        auto* val = document->GetElementById("window_mode_value");
        std::string cur = val ? val->GetInnerRML() : std::string("borderless");
        int idx = 1;
        for (int i = 0; i < 3; ++i)
            if (cur == kModes[i])
                idx = i;
        idx = (idx + dir + 3) % 3;
        const std::string next = kModes[idx];
        if (val)
            val->SetInnerRML(next);
        if (auto* sel = document->GetElementById("setting_window_mode")) {
            SetControlValue(sel, next);
            this->ApplySettingFromElement(sel);
        }
    };
    if (auto* prev = document->GetElementById("window_mode_prev")) {
        prev->AddEventListener("click", new LambdaEventListener([this, cycle_window](Rml::Event&) {
                                   if (m_audioManager)
                                       m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                                   cycle_window(-1);
                               }));
    }
    if (auto* next = document->GetElementById("window_mode_next")) {
        next->AddEventListener("click", new LambdaEventListener([this, cycle_window](Rml::Event&) {
                                   if (m_audioManager)
                                       m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                                   cycle_window(+1);
                               }));
    }

    // Capture the next key and show a prompt until capture ends.
    Rml::ElementList kb_rows;
    document->GetElementsByClassName(kb_rows, "keybind-rebind");
    for (Rml::Element* row : kb_rows) {
        row->AddEventListener(
            "click", new LambdaEventListener([this, document](Rml::Event& ev) {
                if (m_audioManager)
                    m_audioManager->PlayOneShot2D("ui_button_click", BusId::Ui);
                Rml::Element* r = ev.GetTargetElement();
                while (r && r->GetAttribute<Rml::String>("data-action", "").empty())
                    r = r->GetParentNode();
                if (!r)
                    return;
                const bool pad = !ev.GetTargetElement()
                                      ->GetAttribute<Rml::String>("data-pad-action", "")
                                      .empty();
                const std::string action = r->GetAttribute<Rml::String>("data-action", "");
                Rml::ElementList all;
                document->GetElementsByClassName(all, "keybind-rebind");
                for (Rml::Element* x : all)
                    x->SetClass("selected", false);
                r->SetClass("selected", true);
                if (auto* chip = document->GetElementById((pad ? "pad_" : "kb_") + action))
                    chip->SetInnerRML(pad ? "press a button" : "press a key");
                if (auto* status = document->GetElementById("keybind_status"))
                    status->SetInnerRML(
                        pad ? "Press a button or hold a bumper for a chord. Hold Back and press "
                              "B to cancel or X to clear. Escape cancels, Delete clears."
                            : "Press a key or a mouse button. Delete removes the mouse button, "
                              "Escape or B on the controller cancels.");
                const auto& begin =
                    pad ? m_settingsBridge.BeginPadRebind : m_settingsBridge.BeginRebind;
                if (begin)
                    begin(action);
            }));
    }
}

void RmlUiManager::SetDeveloperDebuggerVisible(bool visible) {
    visible = visible && m_context;
    if (m_developerDebuggerVisible == visible)
        return;
    m_developerDebuggerVisible = visible;
    Rml::Debugger::SetVisible(visible);
}
bool RmlUiManager::DeveloperDebuggerVisible() const {
    return m_developerDebuggerVisible;
}
void RmlUiManager::DrawDeveloperDebuggerContents() {
    ImGui::TextWrapped("The RmlUi inspector renders in its own context. Close the console and "
                       "other developer panels to interact with it. Escape closes this adapter.");
}
void RmlUiManager::ShowPadBinding(Rml::ElementDocument* document, const std::string& action) {
    if (!m_settingsBridge.GetPadBinding)
        return;
    if (auto* chip = document->GetElementById("pad_" + action))
        chip->SetInnerRML(Rml::StringUtilities::EncodeRml(m_settingsBridge.GetPadBinding(action)));
}

void RmlUiManager::RefreshDeveloperSettings() {
    if (!m_context)
        return;
    for (int i = 0; i < m_context->GetNumDocuments(); ++i) {
        auto* document = m_context->GetDocument(i);
        if (!document || document->GetId() != "settings")
            continue;
        if (m_settingsBridge.GetKeybind) {
            Rml::ElementList rows;
            document->GetElementsByClassName(rows, "keybind-rebind");
            for (auto* row : rows) {
                row->SetClass("selected", false);
                const auto action = row->GetAttribute<Rml::String>("data-action", "");
                if (auto* chip = document->GetElementById("kb_" + action))
                    chip->SetInnerRML(
                        Rml::StringUtilities::EncodeRml(m_settingsBridge.GetKeybind(action)));
                ShowPadBinding(document, action);
            }
        }
        if (auto* status = document->GetElementById("keybind_status")) {
            if (m_settingsBridge.GetKeybindStatus)
                status->SetInnerRML(
                    Rml::StringUtilities::EncodeRml(m_settingsBridge.GetKeybindStatus()));
        }
        if (auto* toggle = document->GetElementById("perf_hud_toggle")) {
            const bool visible = !m_settingsBridge.GetPerfHud || m_settingsBridge.GetPerfHud();
            toggle->SetClass("on", visible);
        }
        if (auto* help = document->GetElementById("developer_help")) {
            if (m_settingsBridge.GetDeveloperHelp) {
                const auto text = m_settingsBridge.GetDeveloperHelp();
                help->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
            }
        }
    }
}

namespace {
enum class KeyboardFocus {
    Passive,
    Control,
    Text
};

KeyboardFocus ClassifyKeyboardFocus(const Rml::Element* focus) {
    // Show() gives even a passive HUD document focus. Only a modal owns keys by itself.
    const auto* document = focus ? focus->GetOwnerDocument() : nullptr;
    if (!document)
        return KeyboardFocus::Passive;

    // A child can hold focus inside a control. The nearest contenteditable declaration
    // determines whether that child inherits editing from its ancestors.
    bool inherit_editing = true;
    for (const auto* element = focus; element; element = element->GetParentNode()) {
        if (inherit_editing && element->HasAttribute("contenteditable")) {
            const auto value = element->GetAttribute<Rml::String>("contenteditable", "");
            if (value.empty() || value == "true" || value == "plaintext-only")
                return KeyboardFocus::Text;
            if (value == "false")
                inherit_editing = false;
        }
        const auto& tag = element->GetTagName();
        if (tag == "textarea")
            return KeyboardFocus::Text;
        if (tag == "input") {
            const auto type = element->GetAttribute<Rml::String>("type", "text");
            const bool text = type == "text" || type == "password" || type == "number" ||
                              type == "search" || type == "email" || type == "url" || type == "tel";
            return text ? KeyboardFocus::Text : KeyboardFocus::Control;
        }
        if (tag == "select" || tag == "button" || tag == "a")
            return KeyboardFocus::Control;
        if (element == document)
            break;
    }
    return document->IsModal() ? KeyboardFocus::Control : KeyboardFocus::Passive;
}
} // namespace

bool RmlUiManager::HasInputInteraction() const {
    return m_context &&
           ClassifyKeyboardFocus(m_context->GetFocusElement()) != KeyboardFocus::Passive;
}

bool RmlUiManager::HasTextInputFocus() const {
    return m_context && ClassifyKeyboardFocus(m_context->GetFocusElement()) == KeyboardFocus::Text;
}

// --- Static GLFW Callbacks ---
void RmlUiManager::KeyCallback(GLFWwindow*, int key, int, int action, int mods) {
    if (!s_active_manager || !s_active_manager->m_context)
        return;

    auto& ui = *s_active_manager;
    if (action == GLFW_PRESS && key == GLFW_KEY_ESCAPE) {
        if (!ui.Back() && ui.m_activeDocument == "pause.rml")
            ui.m_actions.Dispatch(GameUi::kPause, "resume");
        return;
    }
    if (ui.HudEditorKey(key, action))
        return;
    if (action != GLFW_RELEASE) {
        auto* focused = ui.m_context->GetFocusElement();
        if (key == GLFW_KEY_ENTER && focused && !ui.HasTextInputFocus() &&
            focused->GetTagName() != "select") {
            if (action == GLFW_PRESS)
                focused->Click();
            return;
        }
        // An element with `nav` in its style moves the focus by itself, in all four directions.
        const bool own_way = focused && focused->GetLocalProperty(Rml::PropertyId::NavUp);
        if ((key == GLFW_KEY_DOWN || key == GLFW_KEY_UP) && !own_way &&
            (!focused || focused->GetTagName() != "select")) {
            if (key == GLFW_KEY_UP)
                mods |= GLFW_MOD_SHIFT;
            key = GLFW_KEY_TAB;
        }
    }
    Rml::Input::KeyIdentifier rml_key = GlfwToRmlKey(key);
    int rml_mods = GlfwToRmlMods(mods);

    if (rml_key != Rml::Input::KI_UNKNOWN) {
        if (action == GLFW_PRESS || action == GLFW_REPEAT) {
            s_active_manager->m_context->ProcessKeyDown(rml_key, rml_mods);
        } else if (action == GLFW_RELEASE) {
            s_active_manager->m_context->ProcessKeyUp(rml_key, rml_mods);
        }
    }
}
void RmlUiManager::CharCallback(GLFWwindow*, unsigned int codepoint) {
    // GLFW delivers a Unicode scalar value. A bare unsigned int would bind to the
    // ProcessTextInput(char) overload and truncate everything above U+007F to its low byte.
    const bool surrogate = codepoint >= 0xd800u && codepoint <= 0xdfffu;
    if (codepoint > 0x10ffffu || surrogate)
        return;
    if (s_active_manager && s_active_manager->m_context) {
        s_active_manager->m_context->ProcessTextInput(static_cast<Rml::Character>(codepoint));
    }
}
void RmlUiManager::MouseButtonCallback(GLFWwindow*, int button, int action, int mods) {
    if (s_active_manager && s_active_manager->m_context) {
        int rml_mods = GlfwToRmlMods(mods);
        if (action == GLFW_PRESS)
            s_active_manager->m_context->ProcessMouseButtonDown(button, rml_mods);
        else
            s_active_manager->m_context->ProcessMouseButtonUp(button, rml_mods);
    }
}
void RmlUiManager::CursorPosCallback(GLFWwindow*, double xpos, double ypos) {
    if (s_active_manager && s_active_manager->m_context) {
        s_active_manager->m_context->ProcessMouseMove((int)xpos, (int)ypos, GlfwToRmlMods(0));
    }
}
void RmlUiManager::ScrollCallback(GLFWwindow*, double, double yoffset) {
    if (s_active_manager && s_active_manager->m_context) {
        s_active_manager->m_context->ProcessMouseWheel((float)-yoffset, GlfwToRmlMods(0));
    }
}

} // namespace Luminumbra::Client
