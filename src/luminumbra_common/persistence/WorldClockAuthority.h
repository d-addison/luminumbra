#pragma once

#include "../core/ModuleRegistry.h"
#include "../world/WorldClock.h"
#include "AuthorityContributor.h"

#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

namespace Luminumbra::Persistence {

// Defined by the game layer. Borrows the clock for one owner-thread call;
// registration order and legacy bytes remain unchanged.
[[nodiscard]] std::unique_ptr<IAuthorityMetadataContributor>
MakeWorldClockContributor(world::WorldClock& clock);

// Legacy world metadata supplies this built-in module identity. Keep clock bytes
// in the established ecology/checkpoint slot without an extension or save record.
struct WorldClockAuthority {
    static constexpr std::string_view kModuleId = "luminumbra.world_clock.v1";
    static constexpr std::string_view kContributorId = "luminumbra:world_clock";
    static constexpr std::array<std::string_view, 1> kRequiredModules{kModuleId};

    // The owning legacy format supplies the required identity. Each operation
    // registers exactly one module and contributor; no simulation-tick work.
    static bool
    ReadMetadata(const nlohmann::json& metadata, world::WorldClock& clock, std::string& error) {
        auto adapter = MakeWorldClockContributor(clock);
        ModuleRegistry modules;
        AuthorityContributorRegistry contributors;
        Register(*adapter, modules, contributors);
        return contributors.RestoreMetadata(modules, kRequiredModules, metadata, error);
    }
    static void WriteMetadata(const world::WorldClock& clock, nlohmann::json& metadata) {
        auto snapshot = clock;
        auto adapter = MakeWorldClockContributor(snapshot);
        ModuleRegistry modules;
        AuthorityContributorRegistry contributors;
        Register(*adapter, modules, contributors);
        if (!contributors.WriteMetadata(modules, kRequiredModules, metadata)) {
            throw std::invalid_argument("required world clock module unavailable");
        }
    }
    [[nodiscard]] static std::string CanonicalBytes(const world::WorldClock& clock) {
        auto snapshot = clock;
        auto adapter = MakeWorldClockContributor(snapshot);
        ModuleRegistry modules;
        AuthorityContributorRegistry contributors;
        Register(*adapter, modules, contributors);
        return std::string(
            contributors.LegacyCanonicalState(modules, kRequiredModules, kContributorId));
    }

private:
    static void Register(IAuthorityMetadataContributor& adapter,
                         ModuleRegistry& modules,
                         AuthorityContributorRegistry& contributors) {
        if (modules.register_module({.id = std::string(kModuleId),
                                     .provides = {},
                                     .requires_services = {},
                                     .startup = nullptr,
                                     .shutdown = nullptr,
                                     .context = nullptr}) != ModuleResult::Ok ||
            !contributors.RegisterMetadata(adapter, kModuleId) ||
            modules.startup() != ModuleResult::Ok) {
            throw std::invalid_argument("world clock authority registration failed");
        }
    }
};

} // namespace Luminumbra::Persistence
