#include "app/PlayerVerbs.h"

#include "app/ClientAppContext.h"
#include "app/ContainerUse.h"
#include "app/HudGameState.h"
#include "app/InputCallbacks.h"
#include "app/NeedsUse.h"
#include "app/PlantUse.h"
#include "app/PlayerChoices.h"
#include "app/ProcgenPalettes.h"
#include "app/UiInputRouter.h"
#include "audio/IAudioManager.h"
#include "audio/WorldSounds.h"
#include "core/Log.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/game/HarvestItems.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"

#include <GLFW/glfw3.h>
#include <glm/geometric.hpp>

namespace Luminumbra::Client::App {
namespace VerbEvent = Audio::VerbEvent;

glm::vec3 PlayerVerbs::Eye() const {
    return ray ? *ray : glm::vec3(camera.Position);
}

bool PlayerVerbs::Down(int key) const {
    return router.GameplayKeyAllowed(key) && glfwGetKey(window, key) == GLFW_PRESS;
}

bool PlayerVerbs::Down(InputAction action) const {
    return player.HeldBy(action, InputDevice::Mouse) || player.HeldBy(action, InputDevice::Pad) ||
           (player.HeldBy(action, InputDevice::Keyboard) &&
            router.GameplayKeyAllowed(player.key(action)));
}

bool PlayerVerbs::Pressed(InputAction action, bool& previous) const {
    const bool now = Down(action);
    const bool fired = now && !previous;
    previous = now;
    return fired;
}

bool PlayerVerbs::PlantPressed() const {
    const int key = player.key(InputAction::FarmPlant);
    const bool busy = !app.hud.game->usePrompt.empty() && key == player.key(InputAction::Interact);
    return app.interactions.PlantPressed(
        Down(key), busy, player.DeviceHeld(InputAction::FarmPlant));
}

std::string PlayerVerbs::Label(InputAction action) const {
    return ActionPrompt(app.hud, player, action);
}

bool PlayerVerbs::Send(Audio::WorldSound sound, const glm::vec3& at) const {
    sound.state.position = at;
    return Audio::SendWorldSound(
        audio->Sounds(), audio->PhysicalMaterials(), sound, app.audio.world.gaps);
}

void PlayerVerbs::Play(const char* event, const glm::vec3& at) const {
    if (audio && !Send({.event = event, .material = {}}, at)) {
        audio->PlayOneShot(event, at);
    }
}

void PlayerVerbs::Strike(std::string_view material,
                         const char* recording,
                         const glm::vec3& at) const {
    if (audio && !Send({.event = {},
                        .material = std::string(material),
                        .contact = Audio::SurfaceContact::Impact},
                       at)) {
        audio->PlayOneShot(recording, at);
    }
}

// FarmCycleSpecies (V) cycles the selected species to plant.
void CycleFarmSpecies(const PlayerVerbs& verbs) {
    auto& hud = verbs.app.hud;
    const auto& species = hud.game->farmSpecies.all();
    if (!verbs.Pressed(InputAction::FarmCycleSpecies, verbs.app.interactions.farmCycleSpecies) ||
        species.empty()) {
        return;
    }
    hud.game->farmSelectedSpecies =
        (hud.game->farmSelectedSpecies + 1) % static_cast<int>(species.size());
    if (verbs.audio) {
        verbs.audio->PlayOneShot2D("ui_button_click");
    }
    LUMINUMBRA_CORE_INFO("Farm: selected species '{}'",
                         species[static_cast<std::size_t>(hud.game->farmSelectedSpecies)].id);
}

static void PlantAtAim(const PlayerVerbs& verbs, const Vec3& aim) {
    auto& hud = verbs.app.hud;
    const auto& species = hud.game->farmSpecies.all();
    if (species.empty()) {
        return;
    }
    const std::uint64_t tick = verbs.session.GetSimulationTickCount();
    const luminumbra::foliage::SpeciesTemplate& tmpl =
        species[static_cast<std::size_t>(hud.game->farmSelectedSpecies) % species.size()];
    auto rng = luminumbra::core::DeterministicRng::seeded(
        luminumbra::foliage::kPlantSeedOffset,
        static_cast<std::uint64_t>(static_cast<std::int64_t>(aim.x * 8.0f)),
        static_cast<std::uint64_t>(static_cast<std::int64_t>(aim.z * 8.0f)) ^ tick);
    if (hud.game->farming.Seed(verbs.session.GetRegistry(), aim, tmpl, rng, tick) == entt::null) {
        return;
    }
    verbs.Play(VerbEvent::kPlant, glm::vec3(aim.x, aim.y, aim.z));
    LUMINUMBRA_CORE_INFO("Farm: planted {} ({} seeds left)", tmpl.id, hud.game->farming.seeds);
}

// The use key on the plant or wild tree at `aim`, or else on the food in the hand, with its
// prompt. Null `aim`: the player looks at no ground. `busy`: the key means something else.
std::optional<PlantVerb>
UsePlantOrFood(const PlayerVerbs& verbs, const Vec3* aim, bool busy, const FoodUse& food) {
    using IA = InputAction;
    auto& game = *verbs.app.hud.game;
    const std::string use_key = verbs.Label(IA::Interact);
    const bool use = verbs.Down(IA::Interact);
    const bool pressed = verbs.Pressed(IA::Interact, verbs.app.interactions.foodUse);
    const auto* world = verbs.session.GetWorldSystem();
    game.needsBody = food.body;
    const auto chosen = ChoosePlantOrFood(
        busy,
        world && aim && !busy ? game.plantUse.OfferAt(verbs.session.GetRegistry(), *world, *aim)
                              : std::nullopt,
        busy ? std::nullopt : FoodAtHand(verbs.session, food.body, food.hands));
    if (chosen.plant) {
        const auto verb = game.plantUse.Update(*chosen.plant, use, glfwGetTime());
        game.usePrompt = PlantPrompt(*chosen.plant, use_key, game.plantUse.Progress());
        return verb;
    }
    game.plantUse.Leave(use);
    if (chosen.food) {
        game.usePrompt = EatPrompt(*chosen.food, use_key);
        if (pressed) {
            food.eat();
        }
    }
    return std::nullopt;
}

// Plant / water / fertilize / harvest (K/G/H/J) the plant nearest the player's aim point,
// via the deterministic FarmingSystem verbs (FarmingController). These write the registry
// between ticks. Returns whether a plant verb ran, so that the caller can publish its trunks.
bool HandleFarmingVerbs(const PlayerVerbs& verbs,
                        ProcgenPlantState& plants,
                        bool busy,
                        const FoodUse& food) {
    using IA = InputAction;
    CycleFarmSpecies(verbs);
    const auto& camera = verbs.camera;
    const glm::vec3 ahead = glm::normalize(glm::vec3(camera.Front.x, 0.0f, camera.Front.z));
    const glm::vec3 aimXZ = glm::vec3(camera.Position) + ahead * 3.0f;
    const auto* world = verbs.session.GetWorldSystem();
    const float aimY = world ? world->GetTerrainHeightAt(aimXZ.x, aimXZ.z) : aimXZ.y;
    const Vec3 aim(aimXZ.x, aimY, aimXZ.z);
    const glm::vec3 aimSnd(aim.x, aim.y, aim.z);
    auto& registry = verbs.session.GetRegistry();
    auto& farming = verbs.app.hud.game->farming;
    auto& held = verbs.app.interactions;
    const auto used = UsePlantOrFood(verbs, &aim, busy, food);
    bool tended = false;
    if (verbs.PlantPressed()) {
        tended = true;
        PlantAtAim(verbs, aim);
    }
    // Tend the nearest plant; if there's no SIM plant in reach but a wild scatter tree is,
    // PROMOTE it to a sim plant first (unification: one continuum).
    bool promoted = false;
    const auto pick = [&]() -> entt::entity {
        entt::entity e = luminumbra::foliage::FarmingController::NearestPlant(registry, aim, 3.0f);
        if (e != entt::null) {
            return e;
        }
        e = PromoteNearestScatter(
            plants, registry, aim, 3.0f, verbs.session.GetSimulationTickCount());
        if (e != entt::null) {
            promoted = true;
            verbs.Play(VerbEvent::kPlant, aimSnd);
            LUMINUMBRA_CORE_INFO("Farm: promoted a wild plant to a tended crop");
            return e;
        }
        return world ? PlantToTend(registry, *world, aim, verbs.session.GetSimulationTickCount())
                     : e;
    };
    const auto asked = [&](IA key, bool& previous, PlantVerb verb) {
        return verbs.Pressed(key, previous) || used == verb;
    };
    if (asked(IA::FarmWater, held.farmWater, PlantVerb::Water)) {
        tended = true;
        if (farming.Water(registry, pick()))
            verbs.Play(VerbEvent::kWater, aimSnd);
    }
    if (asked(IA::FarmFertilize, held.farmFertilize, PlantVerb::Feed)) {
        tended = true;
        if (farming.Fertilize(registry, pick()))
            verbs.Play(VerbEvent::kFertilize, aimSnd);
    }
    if (asked(IA::FarmHarvest, held.farmHarvest, PlantVerb::Harvest)) {
        tended = true;
        const auto hr = luminumbra::game::HarvestIntoWorld(verbs.session, farming, pick());
        if (hr.harvestable) {
            verbs.Play(VerbEvent::kHarvest, aimSnd);
            LUMINUMBRA_CORE_INFO("Farm: harvested yield {:.2f} (+{} seeds, {} total)",
                                 hr.yield,
                                 hr.seeds,
                                 farming.harvests);
        }
    }
    // A promotion suppressed a scatter instance -> rebuild the scatter cache so
    // the next composite re-bake (RebakeAllPlants) drops the now-promoted dup.
    if (promoted) {
        BakeProcgenPlants(plants);
    }
    return tended;
}

// Open the container in front of the player with the use key, open the pack anywhere, and put the
// held item away. True while the use key means a container.
bool HandleContainerVerbs(const PlayerVerbs& verbs,
                          const ContainerHands& hands,
                          bool busy,
                          double now) {
    using IA = InputAction;
    auto& game = *verbs.app.hud.game;
    auto& edges = verbs.app.interactions;
    const bool use = verbs.Pressed(IA::Interact, edges.containerUse);
    if (verbs.Pressed(IA::PutAway, edges.putAway)) {
        game.containerScreen.PutAway(hands, now);
    }
    if (verbs.Pressed(IA::Pack, edges.pack) && game.containerScreen.OpenPack(hands)) {
        SetContainerOpen(verbs.window, ContainerScreen::kPackOnly);
        return true;
    }
    const auto* seen =
        busy ? nullptr
             : ContainerInSight(hands, glm::dvec3(verbs.Eye()), glm::dvec3(verbs.camera.Front));
    if (!seen) {
        return false;
    }
    game.usePrompt =
        ContainerPrompt(*seen, *verbs.session.PlacedContainers(), verbs.Label(IA::Interact));
    if (use) {
        game.containerScreen.Open(hands, seen->id, now);
        SetContainerOpen(verbs.window, seen->id);
    }
    return true;
}

void DispatchSeedDrops(LocalBodyHost& player,
                       world::GameSession& session,
                       const glm::vec3& forward) {
    const auto presses = player.Commands().TakeSeedDrops();
    if (!player.GameplayAllowed())
        return;
    for (std::size_t i = 0; i < presses; ++i)
        (void)session.DropFarmingSeed(player.GetPosition(), forward);
}

void CancelWorldUse(HudState& hud, WorldUseScope scope) {
    if (!hud.game)
        return;
    hud.game->plantUse.Leave(false);
    if (scope == WorldUseScope::Primary)
        hud.game->hearthUse.CancelPrimary();
    else
        hud.game->hearthUse.Leave(false, false);
    hud.game->usePrompt.clear();
}

void ResetPadToolDisplay(HudState& hud) {
    if (hud.game) {
        hud.game->padToolShown = Input::PadTool::Hands;
        hud.game->padToolShownUntil = 0.0;
    }
}

} // namespace Luminumbra::Client::App
