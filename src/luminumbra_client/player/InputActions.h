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
    ToggleFreeCamera, // detach the view from the player and hide the HUD (client-only)
    Screenshot,       // free camera: save the current frame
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
    // Things in the world within reach. Interact is the main action, and InteractOther the
    // second one the prompt offers. `Use` below is the body's verb for a held item.
    Interact,
    InteractOther,
    // Body controls (body-controller plan, input parity). Saved bindings use names, not indices.
    // BodyBindings.h maps each one to a body axis, held bit or manual verb; the legacy controller
    // ignores them.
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
    PutAway,        // the held item into the container in reach; no key until the player picks one
    Pack,           // shows what the player carries
    NextTool,       // the controller's next tool: hands, seeds, spade
    Pause,          // open or close the pause menu
    Count
};

inline constexpr std::size_t kInputActionCount = static_cast<std::size_t>(InputAction::Count);

// Modes in which a binding can claim a press. A shared plant key yields to an
// interaction prompt. Jump and stance keys double as vertical motion controls.
namespace KeyMode {
inline constexpr unsigned Ground = 1u << 0;
inline constexpr unsigned GroundPrompt = 1u << 1;
inline constexpr unsigned Vertical = 1u << 2; // climbing or flying
inline constexpr unsigned VerticalPrompt = 1u << 3;
inline constexpr unsigned Camera = 1u << 4;
inline constexpr unsigned PauseMenu = 1u << 5;
inline constexpr unsigned PackMenu = 1u << 6;
inline constexpr unsigned Swim = 1u << 7;
inline constexpr unsigned SwimPrompt = 1u << 8;

inline constexpr unsigned OnFoot = Ground | GroundPrompt;
inline constexpr unsigned ClimbOrFly = Vertical | VerticalPrompt;
inline constexpr unsigned Swimming = Swim | SwimPrompt;
inline constexpr unsigned Play = OnFoot | ClimbOrFly | Swimming;
inline constexpr unsigned PlayAndCamera = Play | Camera;
inline constexpr unsigned NoPrompt = Ground | Vertical | Swim;
inline constexpr unsigned Prompt = GroundPrompt | VerticalPrompt | SwimPrompt;
} // namespace KeyMode

struct InputActionDef {
    InputAction action;
    const char* name; // canonical key in user.controls.* (stable; do not rename casually)
    int default_key;  // GLFW key code used when the overlay does not bind this action
    unsigned key_modes;
    // Mouse buttons reach gameplay only. Prompt priority is specific to keyboard keys.
    unsigned mouse_modes = key_modes & KeyMode::Play;
};

// The default bindings (today's hardcoded layout). The settings UI + SystemConfig overlay
// override these per-action by name.
inline constexpr std::array<InputActionDef, kInputActionCount> kInputActionDefs = {{
    {InputAction::MoveForward, "MoveForward", GLFW_KEY_W, KeyMode::PlayAndCamera},
    {InputAction::MoveBack, "MoveBack", GLFW_KEY_S, KeyMode::PlayAndCamera},
    {InputAction::MoveLeft, "MoveLeft", GLFW_KEY_A, KeyMode::PlayAndCamera},
    {InputAction::MoveRight, "MoveRight", GLFW_KEY_D, KeyMode::PlayAndCamera},
    {InputAction::Jump, "Jump", GLFW_KEY_SPACE, KeyMode::OnFoot},
    // Swimmers can step stance and swim up. Negative vertical input has no swim action.
    {InputAction::Crouch, "Crouch", GLFW_KEY_LEFT_CONTROL, KeyMode::OnFoot | KeyMode::Swimming},
    {InputAction::Sprint, "Sprint", GLFW_KEY_LEFT_SHIFT, KeyMode::PlayAndCamera},
    {InputAction::NoclipUp,
     "NoclipUp",
     GLFW_KEY_SPACE,
     KeyMode::ClimbOrFly | KeyMode::Swimming | KeyMode::Camera},
    {InputAction::NoclipDown,
     "NoclipDown",
     GLFW_KEY_LEFT_CONTROL,
     KeyMode::ClimbOrFly | KeyMode::Camera},
    // No default key: the developer console's "player noclip" command toggles noclip.
    {InputAction::ToggleNoclip, "ToggleNoclip", GLFW_KEY_UNKNOWN, 0},
    {InputAction::ToggleFreeCamera, "ToggleFreeCamera", GLFW_KEY_P, KeyMode::PlayAndCamera, 0},
    {InputAction::Screenshot, "Screenshot", GLFW_KEY_ENTER, KeyMode::Camera},
    {InputAction::FarmPlant, "FarmPlant", GLFW_KEY_K, KeyMode::NoPrompt, KeyMode::Play},
    {InputAction::FarmWater, "FarmWater", GLFW_KEY_G, KeyMode::Play},
    {InputAction::FarmFertilize, "FarmFertilize", GLFW_KEY_H, KeyMode::Play},
    {InputAction::FarmHarvest, "FarmHarvest", GLFW_KEY_J, KeyMode::Play},
    {InputAction::TerrainDig, "TerrainDig", GLFW_KEY_R, KeyMode::Play},
    {InputAction::TerrainFill, "TerrainFill", GLFW_KEY_T, KeyMode::Play},
    {InputAction::FarmCycleSpecies, "FarmCycleSpecies", GLFW_KEY_V, KeyMode::Play},
    {InputAction::Interact, "Interact", GLFW_KEY_F, KeyMode::Prompt, KeyMode::Play},
    {InputAction::InteractOther, "InteractOther", GLFW_KEY_L, KeyMode::Play},
    // Body control defaults avoid the world interaction keys (R, T, V) and the reserved
    // window/navigation keys (Tab, Backspace, Delete, arrows, Home/End, PgUp/PgDn, F11).
    {InputAction::LeanLeft, "LeanLeft", GLFW_KEY_Q, KeyMode::Play},
    {InputAction::LeanRight, "LeanRight", GLFW_KEY_E, KeyMode::Play},
    {InputAction::BankLeft, "BankLeft", GLFW_KEY_Z, KeyMode::Play},
    {InputAction::BankRight, "BankRight", GLFW_KEY_X, KeyMode::Play},
    {InputAction::StanceTrimUp, "StanceTrimUp", GLFW_KEY_Y, KeyMode::Play},
    {InputAction::StanceTrimDown, "StanceTrimDown", GLFW_KEY_N, KeyMode::Play},
    {InputAction::PaceDown, "PaceDown", GLFW_KEY_1, KeyMode::Play},
    {InputAction::PaceUp, "PaceUp", GLFW_KEY_2, KeyMode::Play},
    {InputAction::FreeLook, "FreeLook", GLFW_KEY_LEFT_ALT, KeyMode::Play},
    {InputAction::Aim, "Aim", GLFW_KEY_I, KeyMode::Play},
    {InputAction::Use, "Use", GLFW_KEY_U, KeyMode::Play},
    {InputAction::Melee, "Melee", GLFW_KEY_O, KeyMode::Play},
    {InputAction::Guard, "Guard", GLFW_KEY_B, KeyMode::Play},
    {InputAction::Throw, "Throw", GLFW_KEY_3, KeyMode::Play},
    {InputAction::Reload, "Reload", GLFW_KEY_4, KeyMode::Play},
    {InputAction::Grab, "Grab", GLFW_KEY_5, KeyMode::Play},
    {InputAction::Traverse, "Traverse", GLFW_KEY_6, KeyMode::Play},
    {InputAction::Mount, "Mount", GLFW_KEY_M, KeyMode::Play},
    {InputAction::Dismount, "Dismount", GLFW_KEY_7, KeyMode::Play},
    {InputAction::Cancel, "Cancel", GLFW_KEY_8, KeyMode::Play},
    {InputAction::PutAway, "PutAway", GLFW_KEY_UNKNOWN, KeyMode::Play},
    {InputAction::Pack, "Pack", GLFW_KEY_C, KeyMode::Play | KeyMode::PackMenu},
    {InputAction::NextTool, "NextTool", GLFW_KEY_UNKNOWN, KeyMode::Play},
    {InputAction::Pause, "Pause", GLFW_KEY_UNKNOWN, KeyMode::Play | KeyMode::PauseMenu, 0},
}};

} // namespace Luminumbra::Client
