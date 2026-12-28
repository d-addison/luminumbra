#pragma once

//  SystemConfig — data-driven feature-flag + per-system tuning registry.
// One registry (data/common/systems.json)
// queried by every system so each can be turned on/off + tuned from data, no recompile.
//
// Determinism contract (verified against persistence/WorldPersistenceRoundtrip.h):
//   * Flags split into `sim.*` and `render.*` (presentation, except circadian tuning).
//   * ComputeConfigSubHash retains the diagnostic config:v1 serialization.
//     GameSession computes effective identity for joins and replays
//     independently of the established per-tick world_hash.
//   * render.* flags never appear in the diagnostic sub-hash. The session identity
//     also covers render.circadian because its amplitude is applied to simulation.
//   * enabled is an O(1) bit test on a resolved immutable snapshot (no map lookup,
//     no string compare, no allocation) so it is safe on the 36k-entity / 30 Hz tick.

#include <array>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <string_view>

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include "ConfigRegistry.h"
#include "DeveloperBindingSetting.h"
#include "DeveloperPanelLayout.h"
#include "GraphicsPresets.h"
#include "HudSettings.h"
#include "SystemConfigRegistry.gen.h" // X-macro registry GENERATED from ConfigSchema.json

namespace luminumbra::core {

// Settings overlays have their own version, independent of world/save/protocol formats.
inline constexpr std::uint32_t kSettingsSchemaVersion = 2;

enum class SettingsLoadState : std::uint8_t {
    FirstLaunch,
    Loaded,
    MigratedLegacy,
    Recovery
};
struct SettingsLoadReport {
    SettingsLoadState state = SettingsLoadState::FirstLaunch;
    bool needs_first_launch_detection = true; // Hook only; no hardware probing here.
    std::string recovery_reason;
};

// Developer records are bounded during parsing; unknown stable ids survive overlays.
// Runtime effects and session history are deliberately absent from this model.
struct DeveloperSettings {
    static constexpr std::size_t kRecordLimit = 256;
    static constexpr std::size_t kIdLimit = 128;
    int schema_version = 1;
    std::map<std::string, bool> widgets;
    std::map<std::string, DeveloperBindingSetting> bindings;
    std::map<std::string, DeveloperPanelLayout> layouts;
    bool WidgetVisible(const std::string& id, bool default_visible) const {
        const auto it = widgets.find(id);
        return it == widgets.end() ? default_visible : it->second;
    }
    bool PerfHudVisible() const {
        return WidgetVisible("perf.hud", true);
    }
};

// Player-facing settings (client-only; NEVER hashed). Persisted to a writable per-user
// overlay (%APPDATA%/Luminumbra/settings.json).
struct UserSettings {
    DeveloperSettings developer;
    HudSettings hud;
    // video
    std::string resolution;                 // "" = 1280x720; else windowed "WxH"
    std::string window_mode = "borderless"; // windowed | borderless | fullscreen
    bool vsync = true;                      // Saved user choices override this default.
    bool lod_crossfade_all = false;
    int frame_cap = 0; // 0 = unlimited; choices in kFrameCaps.
    float fov = 45.0f;
    float render_scale = 1.0f; // Compatibility mirror on load; graphics owns persistence.
    float text_scale = 1.0f;
    bool high_contrast = false;
    std::string theme_id = "C";
    bool reduced_motion = false;
    float ui_scale = 1.0f; // HUD/UI density-independent-pixel ratio (0.5..2.5); 1.0 = native px.
                           // Lets players scale the HUD up on big/4K/ultrawide displays.
    float mouse_sensitivity = 0.025f; // 25% of the prior 0.1 default (owner request 2026-06-18)
    // audio (0..1)
    float audio_master = 1.0f;
    float audio_sfx = 1.0f;
    float audio_music = 1.0f;
    float audio_ambient = 1.0f; // the ambient bus (wind, rain, water, biome beds); 1 = as authored
    // automatic (from the output device), speakers or headphones
    std::string audio_listening = "automatic";
    std::string audio_preset = "stylised_readable"; // a name in core/MixPresets.h
    bool audio_doppler = false;                     // pitch change of moving sounds and listener
    // controls: logical InputAction name -> GLFW key code. Ordered for deterministic save.
    std::map<std::string, int> keybinds;
    // Changed controls only: action name -> mouse button (-1 = none), and action name ->
    // controller buttons as text ("LeftBumper+A", "" = none).
    std::map<std::string, int> mouse_binds;
    std::map<std::string, std::string> pad_binds;
    // Action name -> press once to switch (true) or hold (false). Absent = the action's default.
    std::map<std::string, bool> toggle_actions;
    bool invert_look = false;
    std::string death_cost = "drop"; // what dying costs this player: drop, keep or lose
    // accessibility and language
    std::string color_vision = "default"; // default, protanopia, deuteranopia or tritanopia
    std::string language = "en-US";       // a catalog in data/locales
    GraphicsSettings graphics;
};

// Compile-time registry of every system flag. sim.* entries first, then render.*.
// GENERATED from ConfigSchema.json: the members below expand from LUMIN_CONFIG_KEY_TABLE
// (SystemConfigRegistry.gen.h), so this enum, the kKeys registry (SystemConfig.cpp) and the
// config-hash residency share ONE authored home and cannot drift. To add/rename a flag, edit
// ConfigSchema.json then re-run `python tools/config_codegen.py --emit
// src/luminumbra_common/core/SystemConfigRegistry.gen.h`. Canonical order == schema order ==
// the hash's serialization order == the packed bit position; append-only, never reorder.
enum class SysKey : std::uint8_t {
#define LUMIN_CONFIG_EMIT_KEY(ENUM, SECTION, JSON_SECTION, JSON_NAME, RESIDENCY) ENUM,
    LUMIN_CONFIG_KEY_TABLE(LUMIN_CONFIG_EMIT_KEY)
#undef LUMIN_CONFIG_EMIT_KEY
    Count
};

// Compile-time registry of tunable params (globally-unique ids; each owned by a SysKey).
// GENERATED from ConfigSchema.json via LUMIN_CONFIG_PARAM_TABLE. Defaults are authored once
// in the schema (and cross-checked against the owning-system constants by --check); explicitly
// disabling sim tuning uses the compiled behaviour. Same edit path as SysKey.
enum class SysParam : std::uint8_t {
#define LUMIN_CONFIG_EMIT_PARAM(ENUM, OWNER, JSON_NAME, IS_VEC3, SCALAR, VX, VY, VZ) ENUM,
    LUMIN_CONFIG_PARAM_TABLE(LUMIN_CONFIG_EMIT_PARAM)
#undef LUMIN_CONFIG_EMIT_PARAM
    Count
};

// Values supplied to the canonical serializer. Session callers supply current effective
// values, including tuning changed through public setters. No owner-based fallback here.
struct SimulationIdentityValues {
    // Bump whenever compiled authority membership/advancement rules change.
    // Negotiated by every transport and recorded in replay admission identity.
    // Revision 19 covers storm drift far from the origin, one checked water cursor
    // per regional capture and checkpoint, pending event and retained energy hash
    // bindings, and idle region eviction without streamed residency.
    // Revision 20 adds indexed plant persistence, which also applies without regions.
    // Revision 21 adds regional creature tiers, coarse steps and controller continuation.
    // Revision 22 settles objects on edited terrain. Both profiles include source
    // injection in water activity, advancing the independent off profile from 18.
    // Revision 23 adds prop container state hashing and replication.
    // Revision 24 (20 without active regions) adds SDF cave floor, wall and
    // roof contacts. Both hosts simulate these contacts, including after edits.
    // Revision 25 binds destructible props, rubble and terrain carves to authority.
    // Revision 26 (21 without active regions) moves player characters from the
    // legacy physics players to the shared body controller, on client and server.
    // Revision 27 (22 without active regions) covers held and packed items, containers,
    // body needs, spreading fire, bodies of several kinds, solid scenery and lake levels.
    static constexpr std::uint32_t kAuthorityRulesRevision = 27;
    // Every revision 18, 19, 21 and 23 rule is gated on active regions; sessions without
    // them advance and hash exactly as under revision 17, except that revision 18
    // adds indexed plant persistence in both region modes. Revision 22 water
    // activity applies in both region modes and advances this profile to 19;
    // revision 24 cave contacts apply in both modes and advance it to 20;
    // flooring water source cells, a path only this profile runs, and the revision 26
    // player bodies, which apply in both modes, advance it to 21 together.
    // The revision 27 rules apply in both modes and advance it to 22.
    static constexpr std::uint32_t kNonRegionalAuthorityRulesRevision = 22;
    // Frozen first revision whose checked capture binds the water scheduling envelope.
    static constexpr std::uint32_t kWaterScheduleEnvelopeAuthorityRulesRevision = 13;
    // Historical issue #136/#138 activation revision; applies only with active regions.
    static constexpr std::uint32_t kRegionalActivationAuthorityRulesRevision = 9;
    static constexpr std::uint32_t kPreActivationAuthorityRulesRevision = 8;
    static constexpr std::uint32_t kLegacyAuthorityRulesRevision = 3;
    std::array<bool, static_cast<std::size_t>(SysKey::Count)> enabled{};
    std::array<double, static_cast<std::size_t>(SysParam::Count)> scalars{};
    std::array<glm::vec3, static_cast<std::size_t>(SysParam::Count)> vectors{};
    // Session options outside the SystemConfig registry, in canonical wire order.
    bool finite_hydrology_enabled = true;
    std::int32_t weather_rain_scale_mm = 25;
    std::uint64_t region_work_limit = std::numeric_limits<std::uint64_t>::max();
    std::uint32_t region_hold_ticks = 30;
    std::uint8_t region_reduced_shift = 1;
    // Resolved calendar, independent of whether simulation or rendering owns it.
    std::uint32_t day_length_ticks = 162000;
    std::uint32_t days_per_year = 8;
    std::uint32_t daylight_numerator = 2;
    std::uint32_t daylight_denominator = 3;
    std::uint32_t lunar_cycle_days = 8;

    // Only explicit body fixtures supply these pins. Historical and ordinary
    // identities have no additional bytes.
    struct BodyPins {
        std::uint32_t controller_version;
        std::uint32_t policy_epoch;
        std::string_view profile, rig, items, modules;
    };
    [[nodiscard]] std::string ComputeBodyIdentity(const BodyPins& pins) const;
    SimulationIdentityValues();
    [[nodiscard]] std::uint32_t EffectiveAuthorityRulesRevision() const;
    [[nodiscard]] std::string ComputeIdentity() const;
    // Frozen revision-3 encoder for explicit historical inspection, never live admission.
    [[nodiscard]] std::string ComputeLegacyRevision3Identity() const;

private:
    [[nodiscard]] std::string ComputeIdentityForRevision(std::uint32_t revision,
                                                         const BodyPins* pins = nullptr) const;
};

class SystemConfig {
public:
    SystemConfig();
    // Every sim.* registry flag, including tuning gates that select compiled defaults.
    [[nodiscard]] std::map<std::string, bool> SimulationGates() const;
    // All shipping flags on, including the far-world ladder; explicit enabled:false opts out.
    // Params unset (caller fallback). sim.* hashed; render.* excluded from the config sub-hash.
    [[nodiscard]] static SystemConfig Defaults();
    // Parse a systems.json document. Malformed/empty/blank text -> all-defaults (no throw).
    [[nodiscard]] static SystemConfig FromJsonString(const std::string& json_text);
    // Load from disk. Missing/unreadable file -> all-defaults (no throw).
    [[nodiscard]] static SystemConfig LoadFromFile(const std::filesystem::path& path);
    // Runtime defaults come only from this root, including missing/unreadable-file fallback.
    // An optional overlay changes user settings only, as in LoadLayered.
    [[nodiscard]] static SystemConfig
    LoadFromRuntimeRoot(const std::filesystem::path& root,
                        const std::filesystem::path& overlay_path = {});
    // Explicit CLI overrides must be readable JSON objects; failure leaves config unchanged.
    // Success replaces only system flags/tuning, retaining player settings and their load report.
    [[nodiscard]] static bool
    TryLoadFromFile(const std::filesystem::path& path, SystemConfig& config, std::string& error);

    // The game's own layer, between the engine defaults and the player's settings. The file
    // has the systems.json shape, limited to "sim" and "render", and changes only what it
    // names. Unknown names, wrong types and unreadable files are refused with this config
    // unchanged; names starting with "_" are comments. Changed sim values take part in the config
    // hash like any other value.
    [[nodiscard]] bool ApplyGamePackage(const std::filesystem::path& path, std::string& error);

    // Replace all sim/render flags and tuning, including resetting omitted params to fallback.
    // Keep this config's player settings and load report together, so systems overrides/reloads
    // cannot clear Recovery protection or first-launch detection state. Ignores source user.*.
    void ReplaceSystemsFrom(const SystemConfig& source);

    // O(1) hot-path query: single bit test on the resolved flag set.
    [[nodiscard]] bool enabled(SysKey key) const {
        return (m_enabled >> static_cast<unsigned>(key)) & 1u;
    }

    // Returns the explicitly-configured value if the JSON named it, else `fallback`.
    [[nodiscard]] float param(SysParam id, float fallback) const;
    [[nodiscard]] glm::vec3 param3(SysParam id, glm::vec3 fallback) const;

    // The generated game schema occupies its original slots, including excluded ones.
    // Callers can register additional resolved values on the returned snapshot.
    [[nodiscard]] Luminumbra::ConfigRegistry CreateConfigRegistry() const;

    // Additive sim-only sub-hash. Empty "" when all sim flags are disabled; deterministic and
    // order-independent (canonical SysKey/SysParam enum order) otherwise. render.*/user.* excluded.
    [[nodiscard]] std::string ComputeConfigSubHash() const;

    // ---- user.* player settings (client-only, never hashed) ----
    [[nodiscard]] const UserSettings& user() const {
        return m_user;
    }
    [[nodiscard]] UserSettings& user() {
        return m_user;
    }
    // Resolved keybind: the overlay's binding for `action`, else `fallback` (e.g. a client
    // compiled default). Keeps core engine-generic (no InputAction enum dependency here).
    [[nodiscard]] int keybind(const std::string& action, int fallback) const;

    // Parse ONLY the `user.*` section from `json_text` and overlay it onto this config
    // (sim.*/render.* ignored). Invalid input keeps values unchanged and reports
    // Recovery, blocking saves to protect the original overlay. Numeric overflow outside
    // developer layouts also throws, retaining the strict parser refusal.
    void OverlayUserFromJsonString(const std::string& json_text);

    [[nodiscard]] const SettingsLoadReport& settings_load_report() const {
        return m_settings_load_report;
    }

    // Load layering: FromJsonString(defaults file) then OverlayUserFromJsonString(overlay file).
    [[nodiscard]] static SystemConfig LoadLayered(const std::filesystem::path& defaults_path,
                                                  const std::filesystem::path& overlay_path);

    // Write ONLY the user.* section to `path` (atomic; creates parent dirs). Returns false on
    // I/O/validation failure, or while in Recovery (protects the original file).
    // Deterministic key order (keybinds and graphics overrides are ordered maps).
    bool SaveUserOverlay(const std::filesystem::path& path) const;

    // Per-user overlay location: %APPDATA%/Luminumbra/settings.json (Windows) or
    // $XDG_CONFIG_HOME/luminumbra/settings.json (POSIX), with HOME fallbacks.
    [[nodiscard]] static std::filesystem::path DefaultUserOverlayPath();

    // Parent of worlds/saves for packaged games. Empty if no absolute user root exists.
    [[nodiscard]] static std::filesystem::path DefaultUserSaveRoot();

private:
    void ApplySystems(const nlohmann::json& data);

    static constexpr std::size_t kParamCount = static_cast<std::size_t>(SysParam::Count);

    static_assert(static_cast<unsigned>(SysKey::Count) < 32);
    std::uint32_t m_enabled = (1u << static_cast<unsigned>(SysKey::Count)) - 1u;
    std::uint64_t m_param_set = 0;                 // which params were explicitly set (<=64 params)
    std::array<glm::vec3, kParamCount> m_params{}; // scalar params live in .x
    UserSettings m_user{};                         // client-only; never hashed
    SettingsLoadReport m_settings_load_report{};
};

} // namespace luminumbra::core
