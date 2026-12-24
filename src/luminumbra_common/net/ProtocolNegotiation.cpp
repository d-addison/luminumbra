#include "ProtocolNegotiation.h"

#include "LockstepSession.h"
#include "mods/ModDependencySolver.h"

namespace Luminumbra::Net {
namespace {

// A 1.x build cannot change either wire version. A 0.x build can.
static_assert(LUMINUMBRA_NET_MAJOR == 0 ||
              (kLockstepProtocolVersion == kFrozenLockstepProtocolVersion &&
               kReplProtocolVersion == kFrozenReplicationProtocolVersion));

std::string VersionText(const SessionProtocol& protocol) {
    return std::to_string(protocol.major) + "." + std::to_string(protocol.minor) + "." +
           std::to_string(protocol.patch);
}

} // namespace

SessionProtocol CurrentSessionProtocol() {
    return {LUMINUMBRA_NET_MAJOR,
            LUMINUMBRA_NET_MINOR,
            LUMINUMBRA_NET_PATCH,
            kReplProtocolVersion,
            luminumbra::mods::ModSolution{}.identity};
}

ProtocolVerdict NegotiateSessionProtocol(const SessionProtocol& local,
                                         const SessionProtocol& peer) {
    if ((local.frozen() || peer.frozen()) &&
        (local.major != peer.major || local.minor != peer.minor)) {
        return {false,
                "Engine version mismatch (local " + VersionText(local) + ", peer " +
                    VersionText(peer) + "). Matching major and minor versions required."};
    }
    if (local.replication_protocol_version != kReplProtocolVersion ||
        peer.replication_protocol_version != kReplProtocolVersion) {
        return {false,
                "Unsupported replication protocol (local " +
                    std::to_string(local.replication_protocol_version) + ", peer " +
                    std::to_string(peer.replication_protocol_version) + ")."};
    }
    if (local.mod_set_identity != peer.mod_set_identity) {
        return {false, "Mod-set identity mismatch."};
    }
    return {true, {}};
}

} // namespace Luminumbra::Net
