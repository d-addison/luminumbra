#pragma once

#include "BodyShot.h"
#include "CommandResultFeed.h"
#include "ContainerDraws.h"
#include "ContainerUse.h"
#include "FarmSpeciesCache.h"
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
#include "luminumbra_client/game/CharacterPreview.h"
#include "luminumbra_client/game/GearDraws.h"
#include "luminumbra_client/game/OwnBody.h"
#include "luminumbra_client/game/PlayerRace.h"
#include "luminumbra_client/game/WildlifeCapture.h"
#include "luminumbra_client/input/GamepadInput.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/game/HarvestItems.h"
#include "luminumbra_common/systems/FarmingSystem.h"

#include <cstdint>
#include <string>

namespace Luminumbra::Client::App {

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
    CommandResultFeed commandResults; // the frame's command results, drained once, read by all
    PackSounds packSounds;            // pack moves of the own world that wait for their tick
    WildfireLooks wildfireLooks;      // its burning plants
    HearthCapture hearthCapture;
    BodyShot bodyShot;                         // a scripted body for photographs, off in play
    Luminumbra::Client::PlayerRace playerRace; // the race this player plays and its body settings
    Luminumbra::Client::CharacterModels characters;        // the models installed here, often none
    Luminumbra::Client::CharacterPreview characterPreview; // the character page's live figure
    Luminumbra::Client::VisitorFigures visitors;           // which of them other players wear
    Luminumbra::Client::OwnBody ownBody; // the player's own body in the first person view
    GearDraws gearDraws;                 // worn equipment shown on local and visiting bodies
    // The use keys and prompt of the hearth in reach. The prompt is written once per frame
    // of play and shown once, so it clears itself.
    HearthUse hearthUse;
    // Settled only in a visited world, whose simulation has no ants.
    VisitedAnts visitedAnts;
    PlantUse plantUse;
    std::string usePrompt;
    std::string usePromptShown;
    Input::PadTool padToolShown = Input::PadTool::Hands;
    double padToolShownUntil = 0.0; // glfwGetTime
    // The body whose needs are shown: the player's own, alone or visiting. 0 for none.
    std::uint64_t needsBody = 0;
    NeedsDisplay needs;
    DeathCostChoice deathCost;
    WatchingNotice watching;
    std::string downNotice;
    Luminumbra::Client::WildlifeCapture wildlifeCapture;
};

} // namespace Luminumbra::Client::App
