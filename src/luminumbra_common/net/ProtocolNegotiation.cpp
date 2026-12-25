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
            luminumbra::mods::ModSolution{}.identity,
            0,
            {}};
}

ProtocolVerdict NegotiateSessionProtocol(const SessionProtocol& local,
                                         const SessionProtocol& peer) {
    if (!EngineVersionsInteroperate(local, peer)) {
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
    if (const auto mismatch =
            luminumbra::mods::DescribePackageMismatch(local.packages, peer.packages);
        !mismatch.empty()) {
        return {false,
                "Package mismatch. " + mismatch + " Host and players need the same packages."};
    }
    if (local.mod_set_identity != peer.mod_set_identity) {
        return {false, "Mod-set identity mismatch."};
    }
    if (local.rock_kit != peer.rock_kit) {
        const char* cause = local.rock_kit == 0  ? "The other side has kit rocks, this side none."
                            : peer.rock_kit == 0 ? "This side has kit rocks, the other side none."
                                                 : "The two sides have different kit rocks.";
        return {false,
                std::string("Rock content pack mismatch. ") + cause +
                    " Host and players need the same installed content packs."};
    }
    return {true, {}};
}

} // namespace Luminumbra::Net
