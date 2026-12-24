#pragma once

#include <luminumbra/abi/luminumbra_abi.h>

#include "ModSignature.h"
#include "body/BodyProfile.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace luminumbra::body {
class Feature;
}

namespace Luminumbra::Mods {

class TemporaryFolder; // ModArchive.h

enum class NativePluginResult {
    Loaded,
    Untrusted,
    AlreadyLoaded,
    InvalidHost,
    InvalidPin,
    FileRefused,
    HashMismatch,
    LoadFailed,
    MissingSymbol,
    QueryFailed,
    IncompatibleAbi,
    IncompatibleRules,
    IncompatibleResidency,
    InitFailed,
    FeatureRefused,
    InvalidPolicy,
    SignatureRefused
};

// What the session admits. The rules revision and residency must exactly match
// LumPluginInfo before init. The feature caps bound every registration during
// init; they are the same session caps the profile compile reads, so both peers
// admit the same features. Caps outside 1..ceiling refuse the load
// (InvalidPolicy) before the file is opened.
struct NativePluginPolicy {
    std::uint32_t rules_revision = 0;
    std::uint8_t residency = 0; // 0: client; 1: authoritative
    luminumbra::body::FeatureCaps caps;
};

// Explicitly opt-in, session-scoped owner; there are no default engine callers.
// Trust must authorize this exact binary pin. Native mods remain platform locked.
// Loading is one-shot: shutdown stops the context, destruction releases the module.
// Use on the owning thread, after quiescing all callbacks before shutdown/destruction.
//
// Body features: during init the plugin may register LumBodyFeatureTable entries
// through LUM_BODY_FEATURE_REGISTER_PROC, which the session's get_proc_address
// resolves by forwarding to host_proc. A short table, a missing callback, an
// unsupported feature API, a duplicate, an authority feature from a client
// plugin, or a feature beyond the session caps (count, ID length, state bytes)
// refuses the whole load (FeatureRefused, after shutdown). Admitted
// features are exposed as body::Feature adapters that pass sized POD buffers
// only; shutdown revokes them before the plugin's shutdown runs, so no table
// callback runs afterwards.
class NativePluginLoader {
public:
    NativePluginLoader();
    ~NativePluginLoader();
    NativePluginLoader(const NativePluginLoader&) = delete;
    NativePluginLoader& operator=(const NativePluginLoader&) = delete;
    NativePluginLoader(NativePluginLoader&&) = delete;
    NativePluginLoader& operator=(NativePluginLoader&&) = delete;

    NativePluginResult load(const std::filesystem::path& path,
                            std::string_view expected_sha256,
                            bool trust_granted,
                            const LumHostApi& host,
                            const NativePluginPolicy& policy = {});
    // Loads `library` (a '/' separated path inside the package) only if the whole package
    // is intact and signed by a trusted key. The binary pin comes from the signed file
    // list. An archive's library is loaded from a private temporary copy, which goes when
    // this loader does. A trusted signature does not replace the user's trust in this mod: both are
    // needed. Anything else is SignatureRefused, or FileRefused for an unlisted library.
    NativePluginResult load_signed_package(const std::filesystem::path& package_root,
                                           std::string_view library,
                                           std::span<const SignerPublicKey> trusted_keys,
                                           bool trust_granted,
                                           const LumHostApi& host,
                                           const NativePluginPolicy& policy = {});
    void shutdown() noexcept;
    [[nodiscard]] bool active() const noexcept;
    // Admitted body features in registration order; empty unless loaded.
    [[nodiscard]] std::vector<std::shared_ptr<const luminumbra::body::Feature>>
    body_features() const;

    // Host procedures owned by the loader; nullptr for any other name.
    [[nodiscard]] static LumProc host_proc(const char* name) noexcept;

private:
    struct State;
    NativePluginResult load_image(const std::filesystem::path& path,
                                  std::string_view expected_sha256,
                                  std::unique_ptr<TemporaryFolder> copy,
                                  const LumHostApi& host,
                                  const NativePluginPolicy& policy);
    std::unique_ptr<State> m_state;
};

} // namespace Luminumbra::Mods
