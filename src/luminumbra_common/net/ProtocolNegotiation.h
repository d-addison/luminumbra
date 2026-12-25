#pragma once

#include "../mods/PackageIdentity.h"
#include "ReplicationProtocol.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Luminumbra::Net {

// Wire versions that become permanent for the whole 1.x line. They must equal the
// live versions from engine version 1.0.0 on; ProtocolNegotiation.cpp enforces that
// at compile time. Before 1.0 the live versions may still move.
inline constexpr std::uint16_t kFrozenLockstepProtocolVersion = 5;
inline constexpr std::uint16_t kFrozenReplicationProtocolVersion = 1;

// Mandatory block at the end of the session Hello, which already carries its lockstep
// version and resolved content hash. Modded hosts supply ModSolution::identity.
struct SessionProtocol {
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t patch = 0;
    std::uint16_t replication_protocol_version = kReplProtocolVersion;
    std::uint64_t mod_set_identity = 0;
    // World::RockShapesDigest of the installed kit rocks, which block bodies. 0 without any.
    std::uint64_t rock_kit = 0;
    // world::GameSession::PackageIdentities. Empty without any.
    std::vector<luminumbra::mods::PackageIdentity> packages = {};

    // The network freeze follows the engine version, as the save freeze does: it is off
    // for every 0.x build and on from 1.0.0.
    [[nodiscard]] constexpr bool frozen() const {
        return major != 0;
    }

    friend bool operator==(const SessionProtocol&, const SessionProtocol&) = default;
};

// The engine-version part of the rule, shared by admission and server discovery: any two
// 0.x builds may try, and from 1.0.0 the major and minor versions must be the same.
[[nodiscard]] constexpr bool EngineVersionsInteroperate(const SessionProtocol& a,
                                                        const SessionProtocol& b) {
    return (!a.frozen() && !b.frozen()) || (a.major == b.major && a.minor == b.minor);
}

// This build's version, live replication version, the empty mod set, no rock kit and no
// packages.
[[nodiscard]] SessionProtocol CurrentSessionProtocol();

struct ProtocolVerdict {
    bool accepted = false;
    std::string reason; // Player-facing refusal text; empty when accepted.
};

// Replication version, packages, mod set and rock kit must always match. Once either side is frozen
// the engine major and minor must match too, while patch versions interoperate.
[[nodiscard]] ProtocolVerdict NegotiateSessionProtocol(const SessionProtocol& local,
                                                       const SessionProtocol& peer);

} // namespace Luminumbra::Net
