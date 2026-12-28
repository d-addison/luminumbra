#pragma once

#include "net/ServerBrowser.h"
#include "persistence/AsyncSavedWorldCatalog.h"
#include "ui/CharacterPicker.h"
#include "ui/core/UiActionRegistry.h"
#include "world/WorldgenOverride.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

// --- Callbacks for UI interaction ---
// WorldGenParam (the customize-form param transport) lives in the world layer, not here.
using WorldCreationCallback = std::function<void(const std::string& name,
                                                 const std::string& seed,
                                                 const std::string& worldType,
                                                 const std::vector<WorldGenParam>& params)>;
// Read a generation parameter's current value from a preset (for seeding the customize form
// when a preset chip is selected). Returns "" if the preset doesn't set that key.
using WorldParamGetter =
    std::function<std::string(const std::string& worldType, const std::string& path)>;
// Save the current customize-form config (base preset + overrides) as a reusable, named user
// preset. overwrite_confirmed applies only to the exact confirmed display name.
// Returns the new world-type id (e.g. "user_my_canyon") on success, "" on failure.
using WorldPresetSaver = std::function<std::string(const std::string& displayName,
                                                   const std::string& baseType,
                                                   const std::vector<WorldGenParam>& params,
                                                   bool overwrite_confirmed)>;
// List saved user presets as (display name, world-type id) so create-world can offer them as
// selectable starting points alongside the curated presets.
using WorldPresetList = std::function<std::vector<std::pair<std::string, std::string>>()>;
// Returns true if saving under `displayName` would collide with an existing user preset
// (same derived slug). The UI requests explicit overwrite consent; the saver enforces
// no replacement when consent is absent. Optional — if unwired, only new names save.
using WorldPresetExists = std::function<bool(const std::string& displayName)>;
// Delete a saved user preset by its world-type id (e.g. "user_my_canyon"); true on success.
using WorldPresetDeleter = std::function<bool(const std::string& worldType)>;
// Rename a saved user preset (worldType) to `newDisplayName`; returns the (possibly new)
// world-type id on success, "" on failure. The id may change because it's slug-derived.
using WorldPresetRenamer =
    std::function<std::string(const std::string& worldType, const std::string& newDisplayName)>;
using LoadWorldCallback = std::function<void(const std::string&)>;
using SavedWorldList = Persistence::AsyncSavedWorldCatalog::Scan;
// Pause-menu actions ("resume" / "quit") routed back to main_client, which owns game state +
// cursor.
using PauseActionCallback = std::function<void(const std::string&)>;
// The client's server browser, polled once per frame. It opens no socket until a screen
// calls Start, and the screen calls Stop when it closes. UI thread only.
using ServerBrowserAccess = std::function<Net::ServerBrowser&()>;
// What this client would announce when it joins, for ServerBrowserConfig::local. It names no
// world, so a joinable server reads as ServerMismatch::World: load its seed and preset first.
using ServerBrowserIdentity = std::function<Net::DiscoveryIdentity()>;
// The character screen of a new world: the races a new player may begin as and the one chosen
// now, and the choice of one. The second says whether it was taken (a locked or unknown race, or
// a file that cannot be written, is not).
using CharacterOptionsGetter = std::function<UI::CharacterOptions()>;
using CharacterChooser = std::function<bool(const std::string&)>;

namespace GameUi {
inline constexpr UI::ActionKey<WorldCreationCallback> kCreateWorld{"world.create"};
inline constexpr UI::ActionKey<WorldParamGetter> kReadParam{"world.parameter"};
inline constexpr UI::ActionKey<WorldPresetSaver> kSavePreset{"preset.save"};
inline constexpr UI::ActionKey<WorldPresetList> kListPresets{"preset.list"};
inline constexpr UI::ActionKey<WorldPresetExists> kPresetExists{"preset.exists"};
inline constexpr UI::ActionKey<WorldPresetDeleter> kDeletePreset{"preset.delete"};
inline constexpr UI::ActionKey<WorldPresetRenamer> kRenamePreset{"preset.rename"};
inline constexpr UI::ActionKey<LoadWorldCallback> kLoadWorld{"world.load"};
inline constexpr UI::ActionKey<SavedWorldList> kListWorlds{"world.list"};
inline constexpr UI::ActionKey<PauseActionCallback> kPause{"pause"};
inline constexpr UI::ActionKey<ServerBrowserAccess> kServerBrowser{"servers.browser"};
inline constexpr UI::ActionKey<ServerBrowserIdentity> kServerIdentity{"servers.identity"};
inline constexpr UI::ActionKey<CharacterOptionsGetter> kCharacterOptions{"character.options"};
inline constexpr UI::ActionKey<CharacterChooser> kChooseCharacter{"character.choose"};
} // namespace GameUi
} // namespace Luminumbra::Client
