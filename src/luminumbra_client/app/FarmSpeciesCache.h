#pragma once

#include "ContainerDraws.h"
#include "ContainerUse.h"
#include "HearthCapture.h"
#include "HearthDraws.h"
#include "HearthLook.h"
#include "HearthSounds.h"
#include "HearthUse.h"
#include "NeedsUse.h"
#include "PlantUse.h"
#include "StandInShapes.h"
#include "WildfireLook.h"
#include "luminumbra_client/game/AntColony.h"
#include "luminumbra_client/game/OwnBody.h"
#include "luminumbra_client/game/PlayerRace.h"
#include "luminumbra_client/game/WildlifeCapture.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/game/HarvestItems.h"
#include "luminumbra_common/systems/FarmingSystem.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {

// Interactive metadata only. The caller supplies its existing monotonic frame
// time in seconds; waiting frames perform no filesystem work or diagnostic copies.
class FarmSpeciesCache {
public:
    enum class UpdateResult : std::uint8_t {
        Unchanged,
        Diagnostics,
        Recovered
    };

    [[nodiscard]] bool NeedsUpdate(double frame_seconds) const {
        return !loaded_ && (!failed_ || frame_seconds >= next_retry_seconds_);
    }

    UpdateResult Update(double frame_seconds, const std::filesystem::path& directory) {
        if (!NeedsUpdate(frame_seconds))
            return UpdateResult::Unchanged;

        std::vector<std::string> errors;
        bool io_failed = false;
        registry_.LoadFromDirectory(directory, errors, &io_failed);
        if (io_failed) {
            next_retry_seconds_ = frame_seconds + kRetrySeconds;
            const bool changed = !failed_ || errors != diagnostics_;
            failed_ = true;
            diagnostics_ = std::move(errors);
            return changed ? UpdateResult::Diagnostics : UpdateResult::Unchanged;
        }

        loaded_ = true;
        diagnostics_ = std::move(errors);
        return failed_ ? UpdateResult::Recovered : UpdateResult::Diagnostics;
    }

    [[nodiscard]] bool loaded() const {
        return loaded_;
    }
    [[nodiscard]] const std::vector<luminumbra::foliage::SpeciesTemplate>& all() const {
        return registry_.all();
    }
    // Diagnostics for the most recent attempt; log only on a reported transition.
    [[nodiscard]] const std::vector<std::string>& diagnostics() const {
        return diagnostics_;
    }

private:
    static constexpr double kRetrySeconds = 5.0;
    luminumbra::foliage::SpeciesRegistry registry_;
    std::vector<std::string> diagnostics_;
    double next_retry_seconds_ = 0.0;
    bool loaded_ = false;
    bool failed_ = false;
};

// The game's part of HudState: interactive-only presentation state, never hashed.
struct HudGameState {
    // Data-driven creature species metadata, loaded once from
    // data/common/creatures/species after the runtime root is known. Interactive
    // spawning and creature audio resolve species against it.
    luminumbra::ai::CreatureSpeciesRegistry creatureSpecies;
    std::string farmHudSig;
    // The controller holds the seed/harvest inventory; the species registry is
    // loaded once for player seeding.
    luminumbra::foliage::FarmingController farming;
    FarmSpeciesCache farmSpecies;
    // Player-selected species to plant (index into farmSpecies.all;
    // FarmCycleSpecies cycles it).
    int farmSelectedSpecies = 0;
    // How the hearths of the shown world look.
    HearthLooks hearthLooks;
    HearthDraws hearthDraws;
    ContainerDraws containerDraws;
    ContainerScreen containerScreen;
    WildfireLooks wildfireLooks; // its burning plants
    HearthCapture hearthCapture;
    Luminumbra::Client::PlayerRace playerRace; // the race this player plays and its body settings
    Luminumbra::Client::CharacterModels characters; // the models installed here, often none
    Luminumbra::Client::VisitorFigures visitors;    // which of them other players wear
    Luminumbra::Client::OwnBody ownBody; // the player's own body in the first person view
    // The use keys and prompt of the hearth in reach. The prompt is written once per frame
    // of play and shown once, so it clears itself.
    HearthUse hearthUse;
    // Settled only in a visited world, whose simulation has no ants.
    VisitedAnts visitedAnts;
    PlantUse plantUse;
    std::string usePrompt;
    std::string usePromptShown;
    // The body whose needs are shown: the player's own, alone or visiting. 0 for none.
    std::uint64_t needsBody = 0;
    NeedsDisplay needs;
    Luminumbra::Client::WildlifeCapture wildlifeCapture;
};

} // namespace Luminumbra::Client::App
