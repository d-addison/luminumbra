#pragma once

#include "../core/AuthorityContributor.h"

#include <map>
#include <nlohmann/json_fwd.hpp>

namespace Luminumbra::Persistence {

// Existing save adapters stage JSON. The SDK leaves the metadata format to the host.
using IAuthorityStateContributor = Luminumbra::IAuthorityStateContributor;
using IAuthorityMetadataContributor = Luminumbra::IAuthorityMetadataContributor<nlohmann::json>;
using AuthorityContributorRegistry = Luminumbra::AuthorityContributorRegistry<nlohmann::json>;
using ContributorHashes = std::map<std::string, std::string>;

// Explicit opt-in overload; existing seven-argument callers retain their bytes.
// Defined alongside the legacy hash composition in WorldPersistenceRoundtrip.cpp.
std::string ComposeWorldHash(const std::string& chunk_hash,
                             const std::string& wind_hash,
                             const std::string& weather_hash,
                             const std::string& aether_hash,
                             const std::string& scent_hash,
                             const std::string& ecology_hash,
                             const std::string& plant_hash,
                             const AuthorityContributorRegistry& contributors,
                             ContributorHashes* named = nullptr);

} // namespace Luminumbra::Persistence
