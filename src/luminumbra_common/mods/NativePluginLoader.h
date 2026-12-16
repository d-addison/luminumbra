#pragma once

#include <luminumbra/abi/luminumbra_abi.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace luminumbra::body {
class Feature;
}

namespace Luminumbra::Mods {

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
    FeatureRefused
};

// What the session admits, checked against LumPluginInfo before init.
struct NativePluginPolicy {
    std::uint32_t rules_revision = 0;
    std::uint8_t residency = 0; // 0: client; 1: authoritative
};

// Explicitly opt-in, session-scoped owner; there are no default engine callers.
// Trust must authorize this exact binary pin. Native mods remain platform locked.
// Loading is one-shot: shutdown stops the context, destruction releases the module.
// Use on the owning thread, after quiescing all callbacks before shutdown/destruction.
//
// Body features: during init the plugin may register LumBodyFeatureTable entries
// through LUM_BODY_FEATURE_REGISTER_PROC, which the session's get_proc_address
// resolves by forwarding to host_proc. A short table, a missing callback, an
// unsupported feature API, a duplicate or an authority feature from a client
// plugin refuses the whole load (FeatureRefused, after shutdown). Admitted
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
    void shutdown() noexcept;
    [[nodiscard]] bool active() const noexcept;
    // Admitted body features in registration order; empty unless loaded.
    [[nodiscard]] std::vector<std::shared_ptr<const luminumbra::body::Feature>>
    body_features() const;

    // Host procedures owned by the loader; nullptr for any other name.
    [[nodiscard]] static LumProc host_proc(const char* name) noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace Luminumbra::Mods
