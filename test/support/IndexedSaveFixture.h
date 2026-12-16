#pragma once

#include "persistence/SaveTransaction.h"
#include "persistence/WorldSaveService.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Test {

// Publish a valid replacement from an admitted baseline. Corruption is injected only after
// this function returns. Writers join one transaction; absent members remain explicit tombstones.
template<typename Write>
bool PublishIndexedSave(const std::filesystem::path& directory,
                        const Write& write,
                        std::vector<std::string>* errors = nullptr) {
    {
        const Persistence::WorldSaveService::SaveOwnership ownership;
        if (Persistence::recover_pending_journal(directory, errors) ==
            Persistence::RecoveryOutcome::Failed)
            return false;
        Persistence::WorldSaveService::SaveFactsScope facts(directory);
        if (!facts.validate(errors))
            return false;
        Persistence::SnapshotIndex previous;
        if (!Persistence::read_snapshot_index(directory, previous, errors))
            return false;
        Persistence::SaveTransaction transaction(directory,
                                                 previous.tick,
                                                 previous.anchors,
                                                 &Persistence::WorldSaveService::member_digest);
        // The plant writer protects its own member. Pre-protecting a missing
        // roster would mark it as staged and suppress first-save initialization.
        if (!transaction.begin(errors) ||
            !transaction.protect({"world_info.json",
                                  "aether_state.efs",
                                  "chunks/region/active-regions.arl",
                                  "chunks/region/world-manifest.json"},
                                 errors) ||
            !write() ||
            !Persistence::WorldSaveService::finalize_indexed_envelope(directory, errors) ||
            !transaction.commit(errors))
            return false;
        facts.run_deferred();
    }
    return Persistence::WorldSaveService::validate_save(directory, errors);
}

inline bool SaveIndexedWorld(const WorldStreamingState& state,
                             const std::filesystem::path& directory,
                             std::vector<std::string>* errors = nullptr) {
    return PublishIndexedSave(
        directory,
        [&] { return Persistence::WorldSaveService{}.save_world(state, directory, errors); },
        errors);
}

// Some reader tests need exact historical encodings or deliberately malformed
// payloads. Refresh only the targeted member so a stale checksum cannot mask
// the admission check. Region files use a separate lod-0 stream fingerprint.
inline bool SetFixtureDigest(const std::filesystem::path& directory,
                             const std::string& relative,
                             const std::string& bytes) {
    Persistence::SnapshotIndex index;
    if (!Persistence::read_snapshot_index(directory, index, nullptr) || !index.generation)
        return false;
    const Persistence::SnapshotMember replacement{
        .path = relative,
        .cls = Persistence::MemberClass::Authoritative,
        .present = true,
        .bytes = static_cast<std::uint64_t>(bytes.size()),
        .fnv64 = Persistence::fnv1a64_bytes(bytes.data(), bytes.size()),
        .generation = index.generation};
    auto& members = index.members;
    const auto member = std::lower_bound(
        members.begin(), members.end(), relative, [](const auto& m, const auto& path) {
            return m.path < path;
        });
    if (member == members.end() || member->path != relative)
        members.insert(member, replacement);
    else
        *member = replacement;
    std::ofstream output(Persistence::snapshot_index_path(directory), std::ios::binary);
    output << Persistence::encode_snapshot_index(index);
    output.close();
    return output.good();
}

inline bool WriteIndexedSingleton(const std::filesystem::path& directory,
                                  const std::string& relative,
                                  const std::string& bytes) {
    std::ofstream output(directory / relative, std::ios::binary);
    output << bytes;
    output.close();
    return output.good() && SetFixtureDigest(directory, relative, bytes);
}

// Only for testing pre-index readers and explicit legacy refusal. A missing
// index alongside a current manifest denotes a damaged indexed generation.
inline bool MakePreIndexFixture(const std::filesystem::path& directory) {
    using Service = Persistence::WorldSaveService;
    const auto metadata_path = directory / "world_info.json";
    auto metadata = nlohmann::json::parse(std::ifstream(metadata_path));
    metadata.erase("snapshotFormat");
    metadata["container_version"] = Service::kContainerVersion;
    const auto manifest_path = Service::world_manifest_path(directory);
    auto manifest = nlohmann::json::parse(std::ifstream(manifest_path));
    manifest["schema"] = "luminumbra.persistence.world_manifest.v1";
    return Service::write_file_durably(metadata_path, metadata.dump()) &&
           Service::write_file_durably(manifest_path, manifest.dump()) &&
           std::filesystem::remove(Persistence::snapshot_index_path(directory)) &&
           std::filesystem::remove(Service::plant_entities_path(directory));
}

// Expected bytes for a successful re-save. Only changed metadata can
// advance its own generation. Every other member must be byte-identical.
inline bool AdvanceSnapshotGeneration(std::map<std::string, std::string>& files) {
    auto& encoded = files.at(Persistence::kSnapshotIndexRelativePath);
    Persistence::SnapshotIndex index;
    std::string error;
    if (!Persistence::decode_snapshot_index(encoded, index, error))
        return false;
    ++index.generation;
    ++index.txn_id;
    for (auto& member : index.members) {
        if (member.path != "world_info.json" || !member.present)
            continue;
        const auto& bytes = files.at(member.path);
        const auto hash = Persistence::fnv1a64_bytes(bytes.data(), bytes.size());
        if (member.bytes != bytes.size() || member.fnv64 != hash) {
            member.bytes = bytes.size();
            member.fnv64 = hash;
            member.generation = index.generation;
        }
    }
    encoded = Persistence::encode_snapshot_index(index);
    return true;
}

inline std::string MaskMetadataCreationTime(std::string bytes) {
    const auto creation_time = nlohmann::json::parse(bytes).at("creationTime").dump();
    const auto key = bytes.find("\"creationTime\"");
    const auto value = bytes.find_first_not_of(" \t\r\n", bytes.find(':', key) + 1);
    bytes.replace(value, creation_time.size(), "0");
    return bytes;
}

// Independent sessions can cross a wall-clock second. Check the original
// fingerprint first, then mask only creationTime and its derived fingerprint
// in the comparison copy. Preserve all other bytes and member generations.
inline bool MaskIndexedCreationTime(std::map<std::string, std::string>& files) {
    auto& metadata = files.at("world_info.json");
    auto& encoded = files.at(Persistence::kSnapshotIndexRelativePath);
    Persistence::SnapshotIndex index;
    std::string error;
    if (!Persistence::decode_snapshot_index(encoded, index, error) ||
        Persistence::encode_snapshot_index(index) != encoded)
        return false;
    for (auto& member : index.members) {
        if (member.path != "world_info.json")
            continue;
        if (!member.present || member.bytes != metadata.size() ||
            member.fnv64 != Persistence::fnv1a64_bytes(metadata.data(), metadata.size()))
            return false;
        metadata = MaskMetadataCreationTime(std::move(metadata));
        member.bytes = metadata.size();
        member.fnv64 = Persistence::fnv1a64_bytes(metadata.data(), metadata.size());
        encoded = Persistence::encode_snapshot_index(index);
        return true;
    }
    return false;
}

} // namespace Luminumbra::Test
