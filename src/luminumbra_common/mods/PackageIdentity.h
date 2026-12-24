#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace luminumbra::mods {

// One package whose content every peer of a session must share.
struct PackageIdentity {
    static constexpr std::size_t kMaxIdBytes = 80;
    // In one session, and so in one hello or join request.
    static constexpr std::size_t kMaxCount = 64;

    std::string id;
    // Covers everything in the package that can change the simulation. Never zero.
    std::uint64_t digest = 0;

    friend bool operator==(const PackageIdentity&, const PackageIdentity&) = default;
};

// [a-z0-9_.:-], 1 to kMaxIdBytes.
[[nodiscard]] bool ValidPackageId(std::string_view id);
// For a list that a peer sent: valid ids and digests, no repeats, at most kMaxCount.
[[nodiscard]] bool ValidPackageIdentities(std::span<const PackageIdentity> packages);

// Empty if both sides run the same packages in the same order. Otherwise a sentence, from
// the view of the local side, that names the first package that differs.
[[nodiscard]] std::string DescribePackageMismatch(std::span<const PackageIdentity> local,
                                                  std::span<const PackageIdentity> peer);

// The same comparison for the playback of a recording.
[[nodiscard]] std::string
DescribeRecordedPackageMismatch(std::span<const PackageIdentity> loaded,
                                std::span<const PackageIdentity> recorded);

} // namespace luminumbra::mods
