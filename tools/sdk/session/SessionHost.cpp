#include <luminumbra/session/SessionHost.h>

#include "core/FilesystemPath.h"
#include "core/JobSystem.h"
#include "persistence/WorldSaveService.h"
#include "world/GameSession.h"
#include "world/RockSites.h"

#include <stdexcept>

namespace luminumbra::session {

struct SessionHost::Impl {
    // Reverse destruction keeps the pool alive through world teardown, even on failed opens.
    Luminumbra::JobSystem jobs;
    Luminumbra::world::GameSession game;

    explicit Impl(const SessionPaths& paths) {
        if (paths.content_root.empty() || paths.save_root.empty()) {
            throw std::invalid_argument("Session content and save roots are required");
        }
        jobs.startup(1);
        game.SetJobSystem(&jobs);
        const auto root = Luminumbra::Filesystem::AbsolutePath(paths.content_root);
        game.SetRootPath((root / "").string());
        game.SetSaveRootPath(Luminumbra::Filesystem::AbsolutePath(paths.save_root));
        game.SetRockFieldSource(
            Luminumbra::World::WorldRockFields(Luminumbra::World::InstalledRockShapes(root)));
        game.SetSceneSolidSource(
            Luminumbra::World::WorldSceneSolids(Luminumbra::World::InstalledSolidShapes(root)));
        game.SetRockKitRequired(true);
        std::string error;
        if (!game.SetGamePackage({.config = paths.game_config,
                                  .content_roots = {.structures = paths.structures_folder,
                                                    .species = paths.species_folder}},
                                 error))
            throw std::invalid_argument(error);
    }
};

SessionHost::SessionHost(const SessionPaths& paths, const NewWorld& world)
    : impl_(std::make_unique<Impl>(paths)) {
    if (!impl_->game.CreateWorld(world.name, world.seed, world.preset) ||
        !impl_->game.LoadWorldState()) {
        throw std::runtime_error("Cannot create world: " + impl_->game.GetWorldOpenError());
    }
}

SessionHost::SessionHost(const SessionPaths& paths, const WorldId& saved)
    : impl_(std::make_unique<Impl>(paths)) {
    if (!impl_->game.LoadWorld(saved.value)) {
        throw std::runtime_error("Cannot load world: " + impl_->game.GetWorldOpenError());
    }
}

SessionHost::~SessionHost() = default;

WorldId SessionHost::world_id() const {
    return {impl_->game.GetMetadata().worldId};
}

std::uint64_t SessionHost::tick_count() const noexcept {
    return impl_->game.GetSimulationTickCount();
}

void SessionHost::tick() {
    auto& game = impl_->game;
    const auto advanced = game.TickSimulation(game.GetSimulationClock().fixed_dt());
    if (const auto& fault = game.GetRegionSchedulerFault(); fault.has_value()) {
        throw std::runtime_error("Simulation fault: " + fault->message);
    }
    if (advanced != 1) {
        throw std::runtime_error("Session could not advance one tick");
    }
}

std::string SessionHost::world_hash() const {
    using Luminumbra::Persistence::AuthorityCaptureParts;
    const auto result = impl_->game.CaptureAuthorityHashes({}, AuthorityCaptureParts::Composite);
    if (!result.capture.has_value()) {
        throw std::runtime_error("Cannot capture world hash");
    }
    return result.capture->composite;
}

void SessionHost::save() {
    if (!impl_->game.SaveWorld()) {
        throw std::runtime_error("Cannot save world");
    }
}

} // namespace luminumbra::session
