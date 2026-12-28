#pragma once

#include "BackdropBlurQuality.h"
#include "GraphicsSettingsState.h"
#include "ui/AccessibilityModel.h"
#include "ui/GameUiActions.h"
#include "ui/ScreenText.h"
#include "ui/core/ScreenRegistry.h"
#include "ui/core/ScreenStack.h"

#include "RmlInterfaces.h"          // The one true source for interface definitions
#include "gl3/RmlUi_Renderer_GL3.h" // RmlUi 6.1 reference backend: real blur/box-shadow/layers
#include <RmlUi/Core.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility> // For std::move
#include <vector>

struct GLFWwindow;

namespace Luminumbra::Client {

class IAudioManager;
struct AudioControlState;

// --- Settings bridge ---
// The UI layer must not depend on luminumbra_common's SystemConfig directly (it lives in
// main_client, which owns the global g_systemConfig). Instead the host wires this small POD
// of callbacks: the Settings screen (settings.rml) reads initial values via the getters,
// pushes live changes via the setters, and persists via Save. Every field is optional —
// any null callback is simply skipped, so the screen degrades gracefully if unwired.
struct SettingsBridge {
    // Optional game settings indexed by the registered field id.
    std::map<std::string, UI::ParameterAccess> fields;
    // Saved in-game display layout, owned by the host. Null keeps changes for this run only.
    luminumbra::core::HudSettings* hud = nullptr;
    std::function<void()> ResetControls;
    // Graphics requests are queued by the host and applied together on the render thread.
    std::function<GraphicsSettingsDisplay()> GetGraphics;
    std::function<std::string(bool overlay)> TexturePoolText;
    std::function<void(const GraphicsEdit&)> EditGraphics;
    std::function<void()> SaveGraphics;
    std::function<void(bool)> GraphicsCheckpoint;
    std::function<void(bool)> ControlsCheckpoint;
    std::function<std::string()> GetThemeId;
    std::function<void(const std::string&)> SetThemeId;
    std::function<bool()> GetReducedMotion;
    std::function<void(bool)> SetReducedMotion;
    std::function<float()> GetTextScale;
    std::function<void(float)> SetTextScale;
    std::function<bool()> GetContrast;
    std::function<void(bool)> SetContrast;
    // Video
    std::function<std::string()> GetResolution; // "" = default, else "WxH"
    std::function<void(const std::string&)> SetResolution;
    std::function<std::string()> GetWindowMode; // "windowed" | "borderless" | "fullscreen"
    std::function<void(const std::string&)> SetWindowMode;
    std::function<bool()> GetVSync;
    std::function<void(bool)> SetVSync;
    // True when this run ignores the saved VSync and frame cap.
    std::function<bool()> FramePacingOverridden;
    std::function<int()> GetFrameCap; // 0 = unlimited; choices in core::kFrameCaps.
    std::function<void(int)> SetFrameCap;
    std::function<float()> GetFov;
    std::function<void(float)> SetFov;
    std::function<float()> GetMouseSensitivity;
    std::function<void(float)> SetMouseSensitivity;
    std::function<float()> GetUiScale; // HUD/UI density-independent-pixel ratio (0.5..2.5)
    std::function<void(float)> SetUiScale;
    // Audio (0..1)
    std::function<float()> GetAudioMaster;
    std::function<void(float)> SetAudioMaster;
    std::function<float()> GetAudioSfx;
    std::function<void(float)> SetAudioSfx;
    std::function<float()> GetAudioMusic;
    std::function<void(float)> SetAudioMusic;
    std::function<float()> GetAudioAmbient;
    std::function<void(float)> SetAudioAmbient;
    // Controls: current binding label for a logical action (e.g. "MoveForward" -> "W"), and a
    // request to capture the next key press as that action's new binding. Optional/skippable.
    std::function<std::string(const std::string&)> GetKeybind;
    // Refused rebind or duplicate saved bindings; empty when there is nothing to report.
    std::function<std::string()> GetKeybindStatus;
    std::function<void(const std::string&)> BeginRebind;
    // The same for controller buttons.
    std::function<std::string(const std::string&)> GetPadBinding;
    std::function<void(const std::string&)> BeginPadRebind;
    std::function<void()> CancelRebind;
    // Developer preferences share the console registry authority.
    std::function<bool()> GetPerfHud;
    std::function<void(bool)> SetPerfHud;
    std::function<void()> OpenDeveloperConsole;
    std::function<std::string()> GetDeveloperHelp;
    // Persist the user overlay (returns true on success).
    std::function<bool()> Save;
};

class RmlUiManager {
public:
    // Changes on successful document replacement, including hot reload.
    // Menu images must not cross that boundary.
    std::uint64_t document_generation() const {
        return m_documentGeneration;
    }
    void SetBackdropBlurQuality(luminumbra::core::UiBlurQuality quality);
    void RefreshGraphicsSettings();
    // Observe the actual settings DOM. An unopened or partial form is not evidence.
    AudioControlState AudioControlsState() const;
    const BackdropBlurQuality& GetBackdropBlurQuality() const {
        return m_backdropBlur;
    }
    explicit RmlUiManager(const std::string& asset_root_path);
    RmlUiManager(const std::string& asset_root_path,
                 const std::function<void(Debug::DeveloperWidgetRegistry&)>& register_screens);
    ~RmlUiManager();

    // Prevent copying
    RmlUiManager(const RmlUiManager&) = delete;
    RmlUiManager& operator=(const RmlUiManager&) = delete;

    void Init(GLFWwindow* window, IAudioManager* audioManager);
    void Shutdown();

    void Update();
    void Render();

    // Last UI-pass submit time in ms. This is deliberately a CPU draw-submission
    // metric; whole-frame GPU timing is owned by the render-pipeline profiler.
    double GetLastUiFrameMs() const {
        return m_lastUiFrameMs;
    }

    void RequestLoadDocument(std::string path);
    void PushScreen(const std::string& path, const std::string& focus = {});
    void ReplaceScreen(const std::string& path);
    bool Back();
    void ApplyTheme();
    bool SetThemeId(const std::string& id);
    // Colours for a colour-vision difference, on top of the chosen theme.
    void SetColorVision(const std::string& id);
    // Shows the screens in a catalog of data/locales, now and for every later screen.
    void SetLanguage(const std::string& tag);
    const UI::Theme& CurrentTheme() const {
        return m_fileInterface.theme;
    }
    Debug::DeveloperWidgetRegistry& Screens() {
        return m_documents.Widgets();
    }
    UI::ScreenRegistry& Documents() {
        return m_documents;
    }
    UI::UiActionRegistry& Actions() {
        return m_actions;
    }
    Rml::Element* HostedElement(const std::string& id) const;
    UI::ParameterAccess SettingsAccess();

    // Runs synchronously when navigation is requested, before a queued entry
    // can advance in the host's next frame. Also covers the menu quit action.
    void SetNavigationAwayCallback(std::function<void()> callback) {
        m_navigationAwayCallback = std::move(callback);
    }

    // Hot reload : clear RmlUi's stylesheet/template caches and reload the active document
    // so.rml/.rcss edits show without a restart. Called from the UIHotReload watcher callback.
    void ReloadActiveDocument();

    // Fixed: GetContext is now defined inline here, solving the redefinition error.
    Rml::Context* GetContext() {
        return m_context;
    }

    //  the host reads this each frame to drive the live preview
    // diorama. `active` is true only while world_creation.rml is the loaded,
    // visible document AND its #preview_pane exists. The pane rect is in PIXELS
    // (top-left origin, matching glfw framebuffer coords). worldType + params are
    // the CURRENT form state (so sliding a knob re-derives the candidate world).
    // weather is the selected pill ("clear"|"rain"|"snow"|"fog"|"storm"), tod the
    // time-of-day slider [0,1]. The host blits its preview FBO into pane_{x,y,w,h}
    // and routes mouse drag/scroll over that rect to the orbit controller.
    struct PreviewState {
        bool active = false;
        std::string worldType = "default";
        std::string seed;
        std::vector<WorldGenParam> params;
        bool wildfire = false;      // the rule of the new world
        bool survival = false;      // stronger needs in the new world
        bool players_hurt = true;   // players hurt each other in the new world
        bool hunters_attack = true; // hunting animals attack players in it
        int pane_x = 0;
        int pane_y = 0;
        int pane_w = 0;
        int pane_h = 0;
        std::string weather = "clear";
        float tod = 0.24f;
    };
    PreviewState GetWorldCreationPreviewState() const;

    // The character page's live figure. `active` while the new-world page is the visible
    // document with a character on show; `race` is the one shown, and `drag_pixels` what the
    // pointer dragged across the figure since the last call (right is positive).
    struct CharacterPreviewState {
        bool active = false;
        std::string race;
        float drag_pixels = 0.0f;
    };
    CharacterPreviewState TakeCharacterPreviewState();
    // Shows a picture (RGBA, top row first) on the page in place of the portrait, and takes it
    // away again. Without a renderer that can swap the pixels, nothing is shown.
    void SetCharacterPreviewImage(std::span<const unsigned char> rgba, int width, int height);
    void ClearCharacterPreviewImage();
    // Returns true once after the reset-view control was clicked, clearing the
    // pending marker (the host then re-centers the orbit camera).
    bool ConsumeWorldCreationResetView();

    // Compatibility adapters for the existing world forms and host wiring.
    void SetWorldCreationCallback(WorldCreationCallback callback) {
        m_actions.Set(GameUi::kCreateWorld, std::move(callback));
    }
    void SetWorldParamGetter(WorldParamGetter getter) {
        m_actions.Set(GameUi::kReadParam, std::move(getter));
    }
    void SetWorldPresetSaver(WorldPresetSaver saver) {
        m_actions.Set(GameUi::kSavePreset, std::move(saver));
    }
    void SetWorldPresetList(WorldPresetList lister) {
        m_actions.Set(GameUi::kListPresets, std::move(lister));
    }
    void SetWorldPresetExists(WorldPresetExists exists) {
        m_actions.Set(GameUi::kPresetExists, std::move(exists));
    }
    void SetWorldPresetDeleter(WorldPresetDeleter deleter) {
        m_actions.Set(GameUi::kDeletePreset, std::move(deleter));
    }
    void SetWorldPresetRenamer(WorldPresetRenamer renamer) {
        m_actions.Set(GameUi::kRenamePreset, std::move(renamer));
    }
    void SetLoadWorldCallback(LoadWorldCallback callback) {
        m_actions.Set(GameUi::kLoadWorld, std::move(callback));
    }
    void SetServerBrowser(ServerBrowserAccess browser, ServerBrowserIdentity identity) {
        m_actions.Set(GameUi::kServerBrowser, std::move(browser));
        m_actions.Set(GameUi::kServerIdentity, std::move(identity));
    }
    void SetSavedWorldList(SavedWorldList callback) {
        m_actions.Set(GameUi::kListWorlds, std::move(callback));
    }
    // Convenience for bounded in-memory providers. Runs off-thread, too.
    void SetSavedWorldList(std::function<Persistence::SavedWorldCatalog()> callback) {
        if (!callback) {
            m_actions.Remove(GameUi::kListWorlds);
            return;
        }
        SetSavedWorldList([scan = std::move(callback)](const std::stop_token&) { return scan(); });
    }
    void ShowMessage(const std::string& message);
    // Stays in the same notification element, also across page loads, until set to "".
    // A ShowMessage takes its place for that message's lifetime.
    void SetStandingMessage(const std::string& message);
    // Place of a registered element that the host draws itself. text_px is its smallest text at
    // 100% size. Empty when the element is not registered.
    std::optional<UI::HudBox> HudOverlay(const std::string& id, float text_px);
    // Reports the drawn size of that element, so that it stays on screen and draws true to size.
    void MeasureHudOverlay(const std::string& id, const UI::HudBox& box, float width, float height);
    void SetSettingsBridge(SettingsBridge bridge) {
        m_settingsBridge = std::move(bridge);
        if (m_context && m_settingsBridge.GetThemeId)
            SetThemeId(m_settingsBridge.GetThemeId());
        ApplyTheme();
    }
    void SetPauseActionCallback(PauseActionCallback cb) {
        m_actions.Set(GameUi::kPause, std::move(cb));
    }
    void SetCharacterChoice(CharacterOptionsGetter options, CharacterChooser choose) {
        m_actions.Set(GameUi::kCharacterOptions, std::move(options));
        m_actions.Set(GameUi::kChooseCharacter, std::move(choose));
    }

    void SetDeveloperDebuggerVisible(bool visible);
    bool DeveloperDebuggerVisible() const;
    void DrawDeveloperDebuggerContents();
    void RefreshDeveloperSettings();
    bool HasInputInteraction() const;
    bool HasTextInputFocus() const;

    // Static GLFW callbacks that forward to the active manager instance
    static void KeyCallback(GLFWwindow* window, int key, int scancode, int action, int mods);
    static void CharCallback(GLFWwindow* window, unsigned int codepoint);
    static void MouseButtonCallback(GLFWwindow* window, int button, int action, int mods);
    static void CursorPosCallback(GLFWwindow* window, double xpos, double ypos);
    static void ScrollCallback(GLFWwindow* window, double xoffset, double yoffset);

private:
    // This is now a public function on the manager, called by Update.
    void ProcessDocumentLoadRequest();
    void AddClickSoundListener(Rml::Element* element, std::function<void(Rml::Event&)> callback);
    void BindEventListeners(Rml::ElementDocument* document);
    void LoadDocument(const std::string& rml_path, bool reload = false);
    void StartWorldScan(Rml::ElementDocument* document);
    void PollWorldScan();
    void PopulateWorlds(Rml::ElementDocument* document,
                        const Persistence::SavedWorldCatalog& catalog);
    void BindWorldListeners(Rml::ElementDocument* document);
    void BindWorldItems(Rml::ElementDocument* document);

    // settings.rml support: populate widgets from the bridge on load, and push a single
    // changed widget's value back through the bridge live.
    void PopulateSettingsForm(Rml::ElementDocument* document);
    void PopulateGraphicsForm(Rml::ElementDocument* document);
    void PopulateSettingsField(Rml::ElementDocument* document,
                               const UI::Parameter& field,
                               const UI::ParameterAccess& access);
    void PopulateAudioStatus(Rml::ElementDocument* document);
    void RefreshAudioSettings();
    [[nodiscard]] std::string AudioUnavailableReason() const;
    void ApplyBackdropClass(Rml::ElementDocument* document);
    void ApplySettingFromElement(Rml::Element* element);
    void BindSettingsListeners(Rml::ElementDocument* document);

    // world_creation.rml: seed every.worldgen-param control from the given preset (via the
    // WorldParamGetter), updating slider values + toggle states + value labels.
    void SeedWorldGenParams(Rml::ElementDocument* document, const std::string& worldType);

    // world_creation.rml: enumerate saved user presets and (re)build a selectable chip for each
    // in #user_presets_row, wired like the curated preset chips.
    void PopulateUserPresets(Rml::ElementDocument* document);

    // world_creation.rml: commit the current customize config as a named user preset via the
    // saver, then refresh the chip row + notification. Factored so the direct save path and the
    // overwrite-confirm path share one implementation.
    void CommitSavePreset(Rml::ElementDocument* document,
                          const std::string& name,
                          bool overwrite_confirmed = false);

    // Interfaces are now members, their lifetime is tied to the manager.
    UI::ScreenRegistry m_documents;
    UI::UiActionRegistry m_actions;
    RmlSystem m_systemInterface;
    RmlFileInterface m_fileInterface;
    // RmlUi's reference GL3 backend (replaces the hand-rolled RmlRenderer): implements the
    // layered render API (PushLayer/CompositeLayers/CompileFilter) so frosted glass, soft
    // shadows, and the live blurred backdrop actually render. Built in this ctor, so GL/glad
    // must already be initialised when the manager is constructed (main_client: glad at the
    // GLFW context, manager constructed right after).
    class GameRenderer final : public RenderInterface_GL3 {
    public:
        Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions,
                                       const Rml::String& source) override;
        void ReleaseTexture(Rml::TextureHandle texture_handle) override;
        // The picture behind the name kLiveCharacterTexture: kept here, and swapped in place
        // on the texture the page holds, so a new picture needs no new load.
        bool SetLive(std::span<const unsigned char> rgba, int width, int height);
        void ClearLive();
        [[nodiscard]] bool HasLive() const {
            return !m_live.empty();
        }

    private:
        std::vector<unsigned char> m_live;
        int m_liveWidth = 0;
        int m_liveHeight = 0;
        Rml::TextureHandle m_liveTexture = 0;
    };
    GameRenderer m_renderInterface;
    BackdropBlurQuality m_backdropBlur;

    Rml::Context* m_context = nullptr;
    GLFWwindow* m_window = nullptr;
    IAudioManager* m_audioManager = nullptr;
    std::string m_audioReason; // As the settings screen shows it.

    std::unique_ptr<Persistence::AsyncSavedWorldCatalog> m_savedWorldScan;
    bool m_worldScanPending = false;
    std::optional<std::string> m_pendingPresetOverwrite;
    SettingsBridge m_settingsBridge;
    float m_density = 0;
    double m_notificationUntil = 0;
    std::string m_standingMessage;
    void ApplyStandingMessage();
    bool m_populatingGraphics = false;
    bool m_settingsSaveFailed = false;
    bool m_developerDebuggerVisible = false;
    std::function<void()> m_navigationAwayCallback;

    UI::ScreenStack m_stack;
    std::optional<UI::ScreenStack> m_pendingStack;
    std::map<std::string, UI::Value> m_checkpoint;
    bool m_syncing = false;
    luminumbra::core::HudSettings& HudState();
    void UpdateDensity(int width, int height);
    UI::HudView HudViewport(const std::string& id) const;
    UI::HudSize HudElementSize(const UI::HudElement& element) const;
    UI::HudBox HudBoxOf(const UI::HudElement& element);
    // Returns true when the document needs another layout pass before it is drawn.
    bool UpdateHudLayout();
    bool PlaceHudElement(Rml::Element* target, const UI::HudBox& box, bool sized);
    void BindHudEditor(Rml::ElementDocument* document);
    void RefreshHudEditor(Rml::ElementDocument* document);
    void MoveHudElement(const std::string& id, float x, float y);
    bool HudEditorKey(int key, int action);
    luminumbra::core::HudSettings m_hudDefaults;
    std::map<std::string, UI::HudSize> m_hudSizes; // Measured, in dp at 100% size.
    std::map<std::string, float> m_hudOverlayText;
    std::map<std::string, std::string> m_hudStyles; // Last applied style of the open document.
    std::string m_hudSelected;
    std::pair<float, float> m_hudDragOffset{};
    bool m_hudGrabbed = false;
    bool m_hudDragging = false;
    float m_interfaceDensity = 0.0f; // Density before the in-game display's own size.
    void QueueScreen(UI::ScreenStack next);
    void Checkpoint();
    void GenerateSettings(Rml::ElementDocument* document);
    std::span<const UI::Parameter> SettingsSchema() const;
    void ListWorldTypes(Rml::ElementDocument* document);
    void ShowPadBinding(Rml::ElementDocument* document, const std::string& action);
    std::string m_activeDocument;
    std::string m_activeBodyId;
    std::uint64_t m_documentGeneration = 0;
    std::string m_selectedWorldId;
    // The character screen of the new-world page, shown while that page is.
    std::shared_ptr<UI::CharacterPicker> m_characterPicker;
    float m_characterDrag = 0.0f; // pixels, since the host last took it

    UI::ColorVisionPalette m_colorVision = UI::ColorVisionPalette::Default;
    UI::ScreenText m_screenText;

    // The asset root the file interface resolves against.
    std::string m_assetRoot;

    //  cache the last pushed context size so SetDimensions only fires on an actual resize
    // (a per-frame SetDimensions can needlessly dirty layout). -1 forces the first push.
    int m_lastWidth = -1;
    int m_lastHeight = -1;
    //  last UI-pass CPU submit time (ms).
    double m_lastUiFrameMs = 0.0;

    // Static pointer to the active instance for callbacks
    static RmlUiManager* s_active_manager;
};

// Compatibility alias for existing clients.
using Rml_UIManager = RmlUiManager;

} // namespace Luminumbra::Client
