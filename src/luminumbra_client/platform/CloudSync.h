#pragma once

#include "PlatformServices.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Platform {

using CloudBytes = std::vector<std::uint8_t>;

enum class CloudSyncAction {
    Unavailable, // no cloud, or a transfer failed: change nothing and try later
    UpToDate,
    Uploaded,
    Download, // the caller writes `cloud` over the local file
    Conflict  // both sides changed: the player picks, and neither copy is touched
};

struct CloudSyncResult {
    CloudSyncAction action = CloudSyncAction::Unavailable;
    CloudBytes cloud; // Download and Conflict only
};

// Compares one save file with its cloud copy. `last_synced` is the content both sides had
// after the last successful sync, or empty if they never matched on this machine. A file
// missing on one side is copied back, never deleted from the other.
inline CloudSyncResult SyncCloudFile(PlatformServices& services,
                                     std::string_view name,
                                     const std::optional<CloudBytes>& local,
                                     const std::optional<CloudBytes>& last_synced) {
    using Status = PlatformServices::CloudFile::Status;
    if (!services.available() || !services.cloud_enabled())
        return {};
    auto remote = services.read_cloud_file(name);
    if (remote.status == Status::Failed)
        return {};
    const bool in_cloud = remote.status == Status::Found;

    if (!local)
        return in_cloud ? CloudSyncResult{CloudSyncAction::Download, std::move(remote.bytes)}
                        : CloudSyncResult{CloudSyncAction::UpToDate, {}};
    if (in_cloud && remote.bytes == *local)
        return {CloudSyncAction::UpToDate, {}};
    if (in_cloud && remote.bytes != last_synced) {
        const bool local_unchanged = local == last_synced;
        return {local_unchanged ? CloudSyncAction::Download : CloudSyncAction::Conflict,
                std::move(remote.bytes)};
    }
    if (!services.write_cloud_file(name, *local))
        return {};
    return {CloudSyncAction::Uploaded, {}};
}

} // namespace Luminumbra::Client::Platform
