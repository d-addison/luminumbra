#pragma once
#include "luminumbra_common/core/MixPresets.h"
#include "player/BindingRules.h"
#include "ui/ScreenText.h"
#include "ui/core/ScreenRegistry.h"

namespace Luminumbra::Client::App {
inline UI::Parameter Choice(std::string id,
                            std::string label,
                            std::string base,
                            std::vector<std::string> choices,
                            bool restart = false) {
    return {std::move(id),
            std::move(label),
            std::move(base),
            0,
            1,
            1,
            "",
            "",
            restart,
            std::move(choices)};
}

// The mix presets of luminumbra_common/core/MixPresets.h, each under its own name.
inline UI::Parameter MixPresetChoice() {
    namespace presets = luminumbra::core::mix_presets;
    std::vector<std::string> names;
    std::vector<std::string> labels;
    for (const auto& entry : presets::kList) {
        names.emplace_back(entry.name);
        labels.emplace_back(entry.label);
    }
    auto choice = Choice("setting_audio_preset",
                         "Mix",
                         std::string(presets::EntryOf(presets::kDefault).name),
                         std::move(names));
    choice.choice_labels = std::move(labels);
    return choice;
}

inline std::vector<UI::Parameter>
SettingsParameters(const std::vector<UI::Language>& languages = {}) {
    std::vector<UI::Parameter> result;
    const auto page = [&](const char* name, std::vector<UI::Parameter> parameters) {
        for (auto& p : parameters) {
            p.page = name;
            result.push_back(std::move(p));
        }
    };
    page("display",
         {Choice("setting_window_mode",
                 "Window mode",
                 "borderless",
                 {"windowed", "borderless", "fullscreen"},
                 true),
          Choice("setting_resolution",
                 "Windowed resolution",
                 "",
                 {"", "1280x720", "1920x1080", "2560x1440", "3440x1440", "3840x1600", "3840x2160"},
                 true),
          {"setting_vsync", "Vertical sync", true},
          Choice(
              "setting_frame_cap", "Frame cap", "0", {"0", "30", "60", "120", "144", "165", "240"}),
          {"setting_fov",
           "Field of view",
           45.0,
           30,
           110,
           1,
           "deg",
           "Vertical camera field of view"}});
    page("graphics",
         {Choice("graphics_preset", "Base preset", "ultra", {"low", "medium", "high", "ultra"}),
          {"graphics_render_scale", "Render scale", 1.0, 0.5, 1, 0.01, "x"},
          Choice("graphics_texture_pool_mib",
                 "Texture pool (MiB)",
                 "0",
                 {"0", "64", "128", "256", "512", "1024", "2048", "4096", "8192", "16384"}),
          {"graphics_shared_tree_impostors", "Share tree impostors per species", false},
          {"graphics_texture_overlay", "Texture VRAM overlay", false},
          {"graphics_mip_debug", "Mip debug view", false},
          {"graphics_grass_density", "Grass density", 1.6, 0.1, 2, 0.01, "x"},
          {"graphics_grass_fade_start_m", "Grass fade start", 48.0, 0, 160, 1, "m"},
          {"graphics_grass_fade_end_m", "Grass fade end", 92.0, 1, 160, 1, "m"},
          {"graphics_far_terrain_radius_m", "Far terrain distance", 3000.0, 768, 3000, 1, "m"},
          {"graphics_grass_enabled", "Grass", true},
          {"graphics_terrain_near_refinement", "Near terrain refinement", false},
          Choice(
              "graphics_shadow_resolution", "Shadow resolution", "2048", {"1024", "1536", "2048"}),
          {"graphics_shadow_distance", "Shadow distance", 250.0, 50, 250, 1, "m"},
          Choice("graphics_volumetric_quality", "Froxel volumetrics", "1", {"0", "1"}),
          Choice("graphics_bloom_quality", "HDR bloom", "0", {"0", "1", "2"}),
          {"graphics_live_menu_preview", "Live menu background", true},
          Choice("graphics_ui_blur", "UI backdrop blur", "full", {"off", "half", "full"}),
          Choice("graphics_backend", "Renderer", "gl", {"gl", "vulkan"}, true),
          {"graphics_temporal_aa", "Temporal anti-aliasing", true},
          Choice("graphics_lighting", "Lighting quality", "high", {"low", "high", "ultra-rt"}),
          Choice("graphics_look", "Picture style", "natural", {"natural", "film", "painterly"}),
          Choice("graphics_upscaler", "Upscaler", "off", {"off", "fsr", "dlss"}),
          Choice("graphics_ray_tracing", "Ray tracing", "off", {"off", "reduced", "full"}),
          Choice("graphics_hdr", "HDR output", "off", {"off", "on"}, true),
          Choice("graphics_latency", "Latency reduction", "off", {"off"})});
    page("audio",
         {{"setting_audio_master", "Master volume", 1.0, 0, 1, 0.01},
          {"setting_audio_music", "Music", 1.0, 0, 1, 0.01},
          {"setting_audio_ambient", "Ambient", 1.0, 0, 1, 0.01},
          {"setting_audio_sfx", "Sound effects", 1.0, 0, 1, 0.01},
          Choice("setting_audio_output",
                 "Listening on",
                 "automatic",
                 {"automatic", "speakers", "headphones"}),
          MixPresetChoice(),
          {"setting_audio_doppler", "Doppler (pitch of moving sounds)", false}});
    auto death_cost =
        Choice("setting_death_cost", "When you die", "drop", {"drop", "keep", "lose"});
    death_cost.choice_labels = {
        "Drop what you carry", "Keep what you carry", "Lose what you carry"};
    page("controls",
         {std::move(death_cost),
          {"setting_mouse_sensitivity", "Look sensitivity", 0.025, 0.01, 1, 0.005},
          {"setting_invert_look", "Invert look up and down", false}});
    auto color_vision = Choice("setting_color_vision",
                               "Colour vision",
                               "default",
                               {"default", "protanopia", "deuteranopia", "tritanopia"});
    color_vision.choice_labels = {"Standard colours",
                                  "Protanopia (weak red)",
                                  "Deuteranopia (weak green)",
                                  "Tritanopia (weak blue)"};
    // Every catalog in data/locales is offered under its own name.
    auto language = Choice("setting_language", "Language", "en-US", {});
    for (const auto& found : languages) {
        language.choices.push_back(found.tag);
        language.choice_labels.push_back(found.name);
    }
    if (language.choices.empty())
        language.choices.push_back("en-US");
    page("accessibility", {std::move(language), std::move(color_vision)});
    page("accessibility",
         {Choice("setting_theme_id", "Theme", "C", {"C", "A", "B"}),
          {"setting_ui_scale",
           "Interface scale",
           1.0,
           0.5,
           2.5,
           0.05,
           "x",
           "Scale menus and the in-game display together"},
          {"setting_hud_scale",
           "In-game display size",
           1.0,
           0.5,
           2.0,
           0.05,
           "x",
           "Size the in-game display without changing menus"},
          {"setting_text_scale",
           "Text size",
           1.0,
           0.85,
           1.5,
           0.05,
           "x",
           "Adjust text independently of the interface"},
          {"setting_high_contrast", "High contrast", false},
          {"setting_reduced_motion", "Reduce motion", false}});
    // Every action that is held gets the choice to press once instead.
    for (const auto& def : kInputActionDefs) {
        if (ListedInSettings(def.action) && BodyToggleable(def.action))
            page("accessibility",
                 {{std::string("setting_toggle_") + def.name,
                   "Press once to keep on: " + ActionLabel(def.action),
                   false}});
    }
    return result;
}

inline bool RegisterGameScreens(UI::ScreenRegistry& registry) {
    if (!registry.RegisterMount("game", "data/ui"))
        return false;
    bool registered = true;
    auto add = [&](const char* path,
                   const char* title,
                   const char* focus,
                   const char* back,
                   std::vector<std::string> elements = {},
                   std::vector<UI::Parameter> parameters = {}) {
        Debug::WidgetDef screen;
        screen.id = path;
        screen.title = title;
        screen.category = "Game";
        screen.icon = ">";
        screen.description = std::string("Open ") + title;
        screen.first_focus = focus;
        screen.back = back;
        screen.elements = std::move(elements);
        screen.parameters = std::move(parameters);
        if (!registry.RegisterScreen(std::move(screen), "game", path))
            registered = false;
    };
    add("main_menu.rml", "Main menu", "new_world_btn", "", {"play_together_btn"});
    add("world_selection.rml", "Saved worlds", "new_world_btn", "main_menu.rml");
    add("world_creation.rml", "Create world", "world_name", "main_menu.rml");
    add("play_together.rml", "Play together", "back_btn", "main_menu.rml", {"together_status"});
    add("pause.rml", "Pause", "resume_btn", "");
    add("container.rml", "Container", "container_close", "", {"container_slots"});
    std::vector<std::string> settings_elements{"perf_hud_toggle",
                                               "open_developer_console",
                                               "developer_help_btn",
                                               "window_mode_prev",
                                               "window_mode_next",
                                               "vsync_toggle",
                                               "edit_display_btn",
                                               "graphics_reset",
                                               "graphics_detect",
                                               "graphics_retry_save",
                                               "settings_defaults",
                                               "settings_revert",
                                               "apply_settings_btn",
                                               "back_btn"};
    for (const auto& def : kInputActionDefs) {
        if (!ListedInSettings(def.action))
            continue;
        settings_elements.push_back(std::string("kb_") + def.name);
        settings_elements.push_back(std::string("pad_") + def.name);
    }
    add("settings.rml",
        "Settings",
        "tab_display",
        "main_menu.rml",
        std::move(settings_elements),
        SettingsParameters(UI::FindLanguages(registry.ResolveFile("data/locales"))));
    add("hud.rml",
        "Heads-up display",
        "",
        "",
        {"farming_panel",
         "farm_inv",
         "farm_crop",
         "farm_hint",
         "use_prompt",
         "needs_panel",
         "down_notice"});
    add("hud_layout.rml", "Edit display", "hud_scale", "settings.rml");
    // Elements of the in-game display: name, default place and expected size in dp. A new
    // element needs only an entry here and its markup in hud.rml. Mark a warning the player
    // must see `.essential = true`: it can be moved and resized but never hidden.
    for (auto& element : std::vector<UI::HudElement>{
             {"perf.hud", "Performance", {-1, -1, 10, 10}, {330, 190}},
             {"version", "Version", {1, -1, 28, 24}, {120, 48}},
             {"farming_panel", "Farming", {1, -1, 28, 92}, {352, 170}},
             {"use_prompt", "Use prompt", {0, 1, 0, 96}, {260, 70}},
             {.id = "needs_panel",
              .name = "Needs",
              .anchor = {-1, 1, 28, 28},
              .size = {200, 124},
              .essential = true},
             {.id = "down_notice",
              .name = "Death notice",
              .anchor = {0, -1, 0, 200},
              .size = {360, 90},
              .essential = true},
             {"texture_pool_meter", "Texture memory", {-1, -1, 28, 24}, {340, 50}}}) {
        if (!registry.Hud().Register(std::move(element)))
            registered = false;
    }
    add("window.rml", "Content window", "", "main_menu.rml");
    return registered;
}
} // namespace Luminumbra::Client::App
