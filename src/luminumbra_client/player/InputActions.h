#pragma once

// Rebindable input action registry. Gameplay reads logical InputActions, not
// raw GLFW keys. Bindings resolve from SystemConfig user.controls.*
// (action name -> GLFW key code), so controls are rebindable + persisted with user settings.

#include <array>
#include <cstddef>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

namespace Luminumbra::Client {

enum class InputAction : int {
    MoveForward = 0,
    MoveBack,
    MoveLeft,
    MoveRight,
    Jump,
    Crouch,
    Sprint,
    NoclipUp,
    NoclipDown,
    ToggleNoclip,
    // photography photo-mode capture loop (feature). Read-only w.r.t. sim:
    // these drive a client-only PhotoModeState + capture/persist, never a tick.
    TogglePhotoMode,
    Shutter,
    LensApertureUp,    // stop DOWN (larger f-number, deeper DoF)
    LensApertureDown,  // open UP   (smaller f-number, shallower DoF / more bokeh)
    LensFocusUp,       // push focus distance farther
    LensFocusDown,     // pull focus distance nearer
    LensShutterUp,     // FASTER shutter (less light / higher EV) —  manual exposure
    LensShutterDown,   // SLOWER shutter (more light / lower EV)
    LensIsoUp,         // raise ISO (more sensitivity / lower required EV)
    LensIsoDown,       // lower ISO (less sensitivity / higher required EV)
    PhotoTodBack,      // photo mode: scrub time-of-day BACKWARD (toward dawn) —
    PhotoTodForward,   // photo mode: scrub time-of-day FORWARD (toward dusk/night)
    PhotoWeatherCycle, // photo mode: cycle weather/atmosphere preset (clear/fog/rain/snow/storm)
    ToggleCodex,       // open/close the creature codex browse screen (client-only)
    //   farming verbs: act on the plant nearest the player's aim. The sim verbs
    // are deterministic (FarmingSystem.h); only fire on a key press, so headless gates are
    // unaffected.
    FarmPlant,     // plant a seed at the aim point
    FarmWater,     // water the nearest plant (boost growth)
    FarmFertilize, // fertilize the nearest plant (stronger boost + stress recovery)
    FarmHarvest,   // harvest the nearest mature plant
    // World verbs: dig or fill the terrain at the aim point, and choose what to plant.
    TerrainDig,
    TerrainFill,
    FarmCycleSpecies,
    // Body controls (body-controller plan, input parity). They stay last: the settings screen
    // lists only the actions before them. Saved bindings use names, not indices. BodyBindings.h
    // maps each one to a body axis, held bit or manual verb; the legacy controller ignores them.
    LeanLeft,       // lean axis, negative
    LeanRight,      // lean axis, positive
    BankLeft,       // bank (roll) axis, negative
    BankRight,      // bank (roll) axis, positive
    StanceTrimUp,   // analog stance trim, raise
    StanceTrimDown, // analog stance trim, lower
    PaceDown,       // step the selected walk pace down
    PaceUp,         // step the selected walk pace up
    FreeLook,       // hold (or toggle) free look
    Aim,            // hold (or toggle) aim
    Use,            // handling:use (hold verb)
    Melee,          // handling:melee, sector from motion
    Guard,          // handling:guard (hold verb)
    Throw,          // handling:throw
    Reload,         // handling:reload
    Grab,           // handling:grab (hold verb, needs a target)
    Traverse,       // core:traverse
    Mount,          // handling:mount (needs a target and a seat)
    Dismount,       // core:dismount
    Cancel,         // core:cancel, addressed to the newest pending press
    Count
};

inline constexpr std::size_t kInputActionCount = static_cast<std::size_t>(InputAction::Count);

struct InputActionDef {
    InputAction action;
    const char* name; // canonical key in user.controls.* (stable; do not rename casually)
    int default_key;  // GLFW key code used when the overlay does not bind this action
};

// The default bindings (today's hardcoded layout). The settings UI + SystemConfig overlay
// override these per-action by name.
inline constexpr std::array<InputActionDef, kInputActionCount> kInputActionDefs = {{
    {InputAction::MoveForward, "MoveForward", GLFW_KEY_W},
    {InputAction::MoveBack, "MoveBack", GLFW_KEY_S},
    {InputAction::MoveLeft, "MoveLeft", GLFW_KEY_A},
    {InputAction::MoveRight, "MoveRight", GLFW_KEY_D},
    {InputAction::Jump, "Jump", GLFW_KEY_SPACE},
    {InputAction::Crouch, "Crouch", GLFW_KEY_LEFT_CONTROL},
    {InputAction::Sprint, "Sprint", GLFW_KEY_LEFT_SHIFT},
    {InputAction::NoclipUp, "NoclipUp", GLFW_KEY_SPACE},
    {InputAction::NoclipDown, "NoclipDown", GLFW_KEY_LEFT_CONTROL},
    // No default key: the developer console's "player noclip" command toggles noclip.
    {InputAction::ToggleNoclip, "ToggleNoclip", GLFW_KEY_UNKNOWN},
    {InputAction::TogglePhotoMode, "TogglePhotoMode", GLFW_KEY_P},
    {InputAction::Shutter, "Shutter", GLFW_KEY_ENTER},
    {InputAction::LensApertureUp, "LensApertureUp", GLFW_KEY_RIGHT_BRACKET},
    {InputAction::LensApertureDown, "LensApertureDown", GLFW_KEY_LEFT_BRACKET},
    {InputAction::LensFocusUp, "LensFocusUp", GLFW_KEY_EQUAL},
    {InputAction::LensFocusDown, "LensFocusDown", GLFW_KEY_MINUS},
    {InputAction::LensShutterUp, "LensShutterUp", GLFW_KEY_PERIOD},
    {InputAction::LensShutterDown, "LensShutterDown", GLFW_KEY_COMMA},
    {InputAction::LensIsoUp, "LensIsoUp", GLFW_KEY_APOSTROPHE},
    {InputAction::LensIsoDown, "LensIsoDown", GLFW_KEY_SEMICOLON},
    {InputAction::PhotoTodBack, "PhotoTodBack", GLFW_KEY_K},
    {InputAction::PhotoTodForward, "PhotoTodForward", GLFW_KEY_L},
    {InputAction::PhotoWeatherCycle, "PhotoWeatherCycle", GLFW_KEY_T},
    {InputAction::ToggleCodex, "ToggleCodex", GLFW_KEY_C},
    {InputAction::FarmPlant, "FarmPlant", GLFW_KEY_F},
    {InputAction::FarmWater, "FarmWater", GLFW_KEY_G},
    {InputAction::FarmFertilize, "FarmFertilize", GLFW_KEY_H},
    {InputAction::FarmHarvest, "FarmHarvest", GLFW_KEY_J},
    {InputAction::TerrainDig, "TerrainDig", GLFW_KEY_R},
    {InputAction::TerrainFill, "TerrainFill", GLFW_KEY_T},
    {InputAction::FarmCycleSpecies, "FarmCycleSpecies", GLFW_KEY_V},
    // Body control defaults avoid the world interaction keys (R, T, V) and the reserved
    // window/navigation keys (Tab, Backspace, Delete, arrows, Home/End, PgUp/PgDn, F11).
    {InputAction::LeanLeft, "LeanLeft", GLFW_KEY_Q},
    {InputAction::LeanRight, "LeanRight", GLFW_KEY_E},
    {InputAction::BankLeft, "BankLeft", GLFW_KEY_Z},
    {InputAction::BankRight, "BankRight", GLFW_KEY_X},
    {InputAction::StanceTrimUp, "StanceTrimUp", GLFW_KEY_Y},
    {InputAction::StanceTrimDown, "StanceTrimDown", GLFW_KEY_N},
    {InputAction::PaceDown, "PaceDown", GLFW_KEY_1},
    {InputAction::PaceUp, "PaceUp", GLFW_KEY_2},
    {InputAction::FreeLook, "FreeLook", GLFW_KEY_LEFT_ALT},
    {InputAction::Aim, "Aim", GLFW_KEY_I},
    {InputAction::Use, "Use", GLFW_KEY_U},
    {InputAction::Melee, "Melee", GLFW_KEY_O},
    {InputAction::Guard, "Guard", GLFW_KEY_B},
    {InputAction::Throw, "Throw", GLFW_KEY_3},
    {InputAction::Reload, "Reload", GLFW_KEY_4},
    {InputAction::Grab, "Grab", GLFW_KEY_5},
    {InputAction::Traverse, "Traverse", GLFW_KEY_6},
    {InputAction::Mount, "Mount", GLFW_KEY_M},
    {InputAction::Dismount, "Dismount", GLFW_KEY_7},
    {InputAction::Cancel, "Cancel", GLFW_KEY_8},
}};

} // namespace Luminumbra::Client
