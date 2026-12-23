#pragma once
#include "../scripting/SimCommandBuffer.h"
#include "ModDependencySolver.h"

#include <map>

namespace luminumbra::mods {
enum class PropHook : std::uint8_t {
    Place,
    Use,
    Contact,
    Signal,
    Timer,
    Break,
    Remove
};
enum class PropOp : std::uint8_t {
    Read,
    Random,
    Set,
    Drive,
    Verb,
    Emit,
    Timer,
    Feedback
};
constexpr std::uint32_t Grant(PropOp op) {
    return op <= PropOp::Feedback ? 1u << static_cast<unsigned>(op) : 0u;
}
struct PropBinding {
    std::string owner, kit, part, slot;
    PropHook hook{};
    auto operator<=>(const PropBinding&) const = default;
};
struct PropSlot {
    // Bit i grants local ID i for this operation. Slots are defined by a data kit.
    std::array<std::uint32_t, 8> ids{};
    bool required{};
};
struct PropSource {
    PropBinding binding;
    std::uint32_t version{1}, capabilities{};
    std::string source, digest;
};
// Output of the verified content compiler, never raw paths or executable objects.
struct PropPayload {
    enum class Kind : std::uint8_t {
        Glb,
        Json,
        Texture
    };
    Kind kind{};
    std::string digest;
    std::uint64_t bytes{};
};
struct PropPackage {
    ModManifest manifest;
    std::map<std::string, PropPayload> assets;
    // Normalized gameplay projection supplied independently by the kit compiler.
    std::string gameplay;
    std::map<PropBinding, PropSlot> slots;
    std::vector<PropSource> scripts;
};
struct PropApproval {
    std::string delivery; // independently reviewed package SHA-256
    std::map<PropBinding, std::uint32_t> grants;
};
using PropPolicy = std::map<std::string, PropApproval>;
struct PropCall {
    std::uint64_t self{};
    std::array<std::int32_t, 32> state{};
    // Precomputed from the frozen event and stream, indexed by draw number.
    std::array<std::array<std::int32_t, 8>, 32> random{};
};
struct PropMeter {
    std::uint32_t calls{}, instructions{}, queries{}, draws{}, commands{};
};
enum class PropDispatch {
    Proposed,
    Deferred,
    Denied,
    Limit
};
struct PropResult {
    PropDispatch status{};
    std::uint32_t consumed_draws{};
};

class PropMods {
public:
    // Offline candidate digest. Server admission always takes a separate approval set.
    static std::string Fingerprint(const PropPackage&);
    bool Resolve(std::span<const PropPackage>, const PropPolicy&, std::string& error);
    const auto& order() const {
        return m_order;
    }
    const auto& authority() const {
        return m_authority;
    }
    const auto& delivery() const {
        return m_delivery;
    }
    const auto& scripts() const {
        return m_scripts;
    }
    std::uint32_t capabilities() const {
        return m_capabilities;
    }
    // Only the owner supplies self, the frozen view and the shared tick meter.
    // Results are proposed events for next-tick validation. No direct state writes.
    PropResult Dispatch(const PropBinding&,
                        const PropCall&,
                        PropMeter&,
                        Luminumbra::scripting::SimCommandBuffer&) const noexcept;

private:
    struct Instruction {
        PropOp op;
        std::uint32_t id;
        std::int32_t value;
        bool use_query;
    };
    using Program = std::vector<Instruction>;
    static Program Compile(const PropSource&, const PropSlot&);
    std::map<PropBinding, Program> m_programs;
    std::vector<std::string> m_order;
    std::string m_delivery, m_authority, m_scripts;
    std::uint32_t m_capabilities{};
};
} // namespace luminumbra::mods
